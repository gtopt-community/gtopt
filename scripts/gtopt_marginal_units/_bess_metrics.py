# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-bus BESS screening metrics from daily price profiles.

Arbitrage value
---------------
Perfect-foresight value of a price-taker battery of power ``P`` [MW] and
energy ``E = P · duration`` [MWh], one 24-hour day at a time, starting
empty, with at most ``cycles`` full cycles a day (stored energy
``Σ η_c c_t ≤ cycles · E``) and round-trip efficiency ``rte`` split
evenly (``η_c = η_d = √rte``)::

    max  Σ_t p_t (d_t − c_t)
    s.t. s_t = s_{t−1} + η_c c_t − d_t / η_d,   s_{−1} = 0
         0 ≤ c_t, d_t ≤ P,   0 ≤ s_t ≤ E,   η_c Σ_t c_t ≤ cycles · E

The LPs of many (bus, day) profiles are stacked block-diagonally and
solved with HiGHS (``scipy.optimize.linprog``); identical profiles are
solved once.

Other metrics (weighted by the day weights of :class:`DailyPrices`):
mean / std of hourly prices, daily max − min spread, top-k minus
bottom-k hours (k = 2, 4), the solar-hours depression, the share of
zero / negative hours, monthly seasonality, the dry vs wet hydrology
split (scenarios ranked by system mean price) and the congestion share
(value at the bus vs value at the system median price).
"""

from __future__ import annotations

import logging
import math
import multiprocessing
import warnings
from concurrent.futures import ProcessPoolExecutor
from dataclasses import dataclass, field
from typing import Mapping, Optional, Sequence

import numpy as np
import pandas as pd
import scipy.sparse as sp
from scipy.optimize import linprog

from gtopt_marginal_units._bess_prices import HOURS, DailyPrices

_LOG = logging.getLogger("gtopt_marginal_units.bess_screen")

DAYS_PER_YEAR = 365.0


@dataclass(frozen=True, slots=True)
class BessSpec:
    """Price-taker battery used for the arbitrage value."""

    power_mw: float = 1.0
    durations_h: tuple[float, ...] = (2.0, 4.0)
    rte: float = 0.88
    cycles: float = 1.0

    def __post_init__(self) -> None:
        if not 0.0 < self.rte <= 1.0:
            raise ValueError(f"rte must be in (0, 1], got {self.rte}")
        if self.power_mw <= 0 or self.cycles <= 0:
            raise ValueError("power_mw and cycles must be positive")
        if not self.durations_h or min(self.durations_h) <= 0:
            raise ValueError("durations_h must be positive")


@dataclass(frozen=True, slots=True)
class HourSets:
    """Hours (0–23, hour starting at h:00) used by the shape metrics."""

    solar: tuple[int, ...] = tuple(range(10, 17))
    night: tuple[int, ...] = (20, 21, 22, 23, 0, 1, 2, 3, 4, 5)
    zero_price: float = 1.0  # $/MWh: hours at or below are "zero" hours


def parse_hours(text: str) -> tuple[int, ...]:
    """``"10-16"`` → 10..16; ``"20-5"`` wraps midnight; ``"1,2,5"`` a list."""
    out: list[int] = []
    for part in text.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            a, b = (int(x) for x in part.split("-", 1))
            out += (
                list(range(a, b + 1)) if a <= b else [*range(a, 24), *range(0, b + 1)]
            )
        else:
            out.append(int(part))
    if not out or min(out) < 0 or max(out) > 23:
        raise ValueError(f"invalid hour set {text!r}")
    return tuple(dict.fromkeys(out))


# ---------------------------------------------------------------------------
# Arbitrage LP
# ---------------------------------------------------------------------------


def _template(power: float, energy: float, rte: float, cycles: float):
    """One day's LP rows (equality A, inequality G) and bounds (72 columns)."""
    eta = math.sqrt(rte)
    n = HOURS
    eye = sp.identity(n, format="csr")
    shift = sp.eye(n, k=-1, format="csr")
    # columns: c (0..23), d (24..47), s (48..71)
    a_eq = sp.hstack([-eta * eye, eye / eta, eye - shift], format="csr")
    g = sp.csr_matrix(np.concatenate([np.full(n, eta), np.zeros(2 * n)])[None, :])
    hcap = cycles * energy
    bounds = [(0.0, power)] * (2 * n) + [(0.0, energy)] * n
    return a_eq, g, hcap, bounds


def _solve_batch(
    prices: np.ndarray, power: float, energy: float, rte: float, cycles: float
) -> np.ndarray:
    """Arbitrage value [$ per day] of each row of ``prices`` (k, 24)."""
    k = prices.shape[0]
    a1, g1, hcap, b1 = _template(power, energy, rte, cycles)
    a_eq = sp.kron(sp.identity(k, format="csr"), a1, format="csr")
    a_ub = sp.kron(sp.identity(k, format="csr"), g1, format="csr")
    cost = np.concatenate([prices, -prices, np.zeros_like(prices)], axis=1).ravel()
    res = linprog(
        cost,
        A_ub=a_ub,
        b_ub=np.full(k, hcap),
        A_eq=a_eq,
        b_eq=np.zeros(k * HOURS),
        bounds=b1 * k,
        method="highs",
    )
    if res.status != 0:  # x = 0 is feasible: only a solver failure lands here
        raise RuntimeError(f"arbitrage LP failed: {res.message}")
    x = res.x.reshape(k, 3 * HOURS)
    charge, discharge = x[:, :HOURS], x[:, HOURS : 2 * HOURS]
    return np.einsum("kh,kh->k", prices, discharge - charge)


def arbitrage_values(
    prices: np.ndarray,
    power_mw: float,
    duration_h: float,
    rte: float,
    cycles: float = 1.0,
    *,
    batch: int = 2000,
    jobs: int = 1,
    decimals: int = 4,
) -> np.ndarray:
    """Daily perfect-foresight arbitrage value for every 24-h profile.

    ``prices`` is ``(..., 24)``; rows with a NaN give NaN.  Returns $ per
    day with the leading shape of ``prices``.
    """
    shape = prices.shape[:-1]
    flat = prices.reshape(-1, HOURS)
    out = np.full(flat.shape[0], np.nan)
    ok = ~np.isnan(flat).any(axis=1)
    if not ok.any():
        return out.reshape(shape)
    uniq, inv = np.unique(np.round(flat[ok], decimals), axis=0, return_inverse=True)
    chunks = [uniq[i : i + batch] for i in range(0, len(uniq), batch)]
    energy = power_mw * duration_h
    args = [(c, power_mw, energy, rte, cycles) for c in chunks]
    if jobs > 1 and len(chunks) > 1:
        ctx = multiprocessing.get_context("spawn")
        with ProcessPoolExecutor(max_workers=jobs, mp_context=ctx) as ex:
            parts = list(ex.map(_solve_star, args))
    else:
        parts = [_solve_star(a) for a in args]
    vals = np.concatenate(parts)
    out[ok] = vals[np.asarray(inv).ravel()]
    return out.reshape(shape)


def _solve_star(args: tuple) -> np.ndarray:
    return _solve_batch(*args)


# ---------------------------------------------------------------------------
# Weighted statistics
# ---------------------------------------------------------------------------


def weighted_quantile(values: np.ndarray, weights: np.ndarray, q: float) -> float:
    """Weighted quantile (NaN values ignored; NaN when nothing is left)."""
    ok = ~np.isnan(values) & (weights > 0)
    if not ok.any():
        return float("nan")
    v, w = values[ok], weights[ok]
    order = np.argsort(v)
    v, w = v[order], w[order]
    cum = np.cumsum(w) - 0.5 * w
    return float(np.interp(q * w.sum(), cum, v))


def _wmean(values: np.ndarray, weights: np.ndarray) -> float:
    ok = ~np.isnan(values) & (weights > 0)
    if not ok.any():
        return float("nan")
    return float(np.average(values[ok], weights=weights[ok]))


def _rows_wmean(values: np.ndarray, weights: np.ndarray) -> np.ndarray:
    """Weighted mean along axis 1 of a (bus, day) array, NaN-aware."""
    w = np.where(np.isnan(values), 0.0, weights[None, :])
    tot = w.sum(axis=1)
    num = np.nansum(values * w, axis=1)
    with np.errstate(invalid="ignore", divide="ignore"):
        return np.where(tot > 0, num / tot, np.nan)


def topk_spread(prices: np.ndarray, k: int) -> np.ndarray:
    """Mean of the k highest minus mean of the k lowest hours (per day)."""
    srt = np.sort(prices, axis=-1)
    return srt[..., -k:].mean(axis=-1) - srt[..., :k].mean(axis=-1)


# ---------------------------------------------------------------------------
# Per-bus metrics
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class ScreenResult:
    """Metrics of one price source."""

    source: str
    metrics: pd.DataFrame  # one row per bus
    monthly: pd.DataFrame  # bus, month, arbitrage value per month
    profiles: pd.DataFrame  # bus, hour, mean price (incl. "__system__")
    daily: dict[str, np.ndarray] = field(default_factory=dict)  # arb_<d>h
    weights: np.ndarray = field(default_factory=lambda: np.zeros(0))


def _dur_tag(d: float) -> str:
    return f"{d:g}h"


def compute_metrics(
    dp: DailyPrices,
    spec: BessSpec = BessSpec(),
    hours: HourSets = HourSets(),
    *,
    jobs: int = 1,
) -> ScreenResult:
    """All per-bus metrics of one :class:`DailyPrices`."""
    p = dp.prices
    w = dp.weights
    n_bus = p.shape[0]
    flat_w = np.repeat(w, HOURS)
    hourly = p.reshape(n_bus, -1)

    m = dp.buses[["bus", "name", "uid", "kv"]].copy()
    m.insert(0, "source", dp.source)
    m["mean_price"] = _rows_wmean(hourly, flat_w)
    var = _rows_wmean((hourly - m["mean_price"].to_numpy()[:, None]) ** 2, flat_w)
    m["std_price"] = np.sqrt(var)
    with warnings.catch_warnings():  # all-NaN bus-days (data gaps) stay NaN
        warnings.simplefilter("ignore", RuntimeWarning)
        m["spread_maxmin"] = _rows_wmean(np.nanmax(p, axis=2) - np.nanmin(p, axis=2), w)
    m["spread_k2"] = _rows_wmean(topk_spread(p, 2), w)
    m["spread_k4"] = _rows_wmean(topk_spread(p, 4), w)
    solar = _rows_wmean(p[:, :, list(hours.solar)].mean(axis=2), w)
    night = _rows_wmean(p[:, :, list(hours.night)].mean(axis=2), w)
    m["solar_mean"] = solar
    m["night_mean"] = night
    with np.errstate(invalid="ignore", divide="ignore"):
        m["night_day_ratio"] = np.where(solar > 0, night / solar, np.nan)
        m["solar_depression"] = np.where(
            m["mean_price"] > 0, 1.0 - solar / m["mean_price"], np.nan
        )
    m["zero_price_share"] = _rows_wmean(
        np.where(np.isnan(hourly), np.nan, (hourly <= hours.zero_price).astype(float)),
        flat_w,
    )
    m["negative_price_share"] = _rows_wmean(
        np.where(np.isnan(hourly), np.nan, (hourly < 0).astype(float)), flat_w
    )

    system = np.nanmedian(p, axis=0)  # (day, 24) reference price
    daily: dict[str, np.ndarray] = {}
    monthly_rows = []
    months = dp.days["month"].to_numpy(dtype=int)
    scen = dp.days["scenario"].astype(str).to_numpy()
    dry, wet = _hydrology_split(system, w, scen)
    for dur in spec.durations_h:
        tag = _dur_tag(dur)
        vals = arbitrage_values(p, spec.power_mw, dur, spec.rte, spec.cycles, jobs=jobs)
        sys_vals = arbitrage_values(
            system[None], spec.power_mw, dur, spec.rte, spec.cycles
        )[0]
        daily[f"arb_{tag}"] = vals
        per_mw = vals / spec.power_mw
        mean_day = _rows_wmean(per_mw, w)
        m[f"arb_{tag}_usd_mw_yr"] = mean_day * DAYS_PER_YEAR
        for q in (0.1, 0.5, 0.9):
            m[f"arb_{tag}_p{int(q * 100)}_usd_mw_day"] = [
                weighted_quantile(per_mw[b], w, q) for b in range(n_bus)
            ]
        sys_yr = _wmean(sys_vals / spec.power_mw, w) * DAYS_PER_YEAR
        m[f"arb_{tag}_system_usd_mw_yr"] = sys_yr
        with np.errstate(invalid="ignore", divide="ignore"):
            m[f"congestion_share_{tag}"] = np.where(
                m[f"arb_{tag}_usd_mw_yr"] > 0,
                1.0 - sys_yr / m[f"arb_{tag}_usd_mw_yr"],
                np.nan,
            )
        if dry is not None and wet is not None:
            m[f"arb_{tag}_dry_usd_mw_yr"] = (
                _rows_wmean(per_mw[:, dry], w[dry]) * DAYS_PER_YEAR
            )
            m[f"arb_{tag}_wet_usd_mw_yr"] = (
                _rows_wmean(per_mw[:, wet], w[wet]) * DAYS_PER_YEAR
            )
        mon = _monthly(per_mw, w, months)
        mon_df = pd.DataFrame(mon, columns=sorted(set(months)))
        mon_df.insert(0, "bus", dp.buses["bus"].to_numpy())
        mon_long = mon_df.melt(id_vars="bus", var_name="month", value_name="usd_mw_day")
        mon_long["duration_h"] = dur
        monthly_rows.append(mon_long)
        if mon.shape[1] > 1:
            with np.errstate(invalid="ignore", divide="ignore"):
                m[f"seasonality_{tag}"] = np.nanmin(mon, axis=1) / np.nanmax(
                    mon, axis=1
                )
    if len(spec.durations_h) >= 2:
        a, b = sorted(spec.durations_h)[:2]
        with np.errstate(invalid="ignore", divide="ignore"):
            m["duration_gain"] = (
                m[f"arb_{_dur_tag(b)}_usd_mw_yr"] / m[f"arb_{_dur_tag(a)}_usd_mw_yr"]
            )

    prof = np.stack([_rows_wmean(p[:, :, h], w) for h in range(HOURS)], axis=1)
    prof_df = pd.DataFrame(prof, columns=range(HOURS))
    prof_df.insert(0, "bus", dp.buses["bus"].to_numpy())
    sys_prof = [_wmean(system[:, h], w) for h in range(HOURS)]
    prof_df.loc[len(prof_df)] = ["__system__", *sys_prof]
    profiles = prof_df.melt(id_vars="bus", var_name="hour", value_name="price")
    profiles["hour"] = profiles["hour"].astype(int)
    return ScreenResult(
        dp.source,
        m.reset_index(drop=True),
        pd.concat(monthly_rows, ignore_index=True),
        profiles,
        daily,
        w,
    )


def _monthly(values: np.ndarray, w: np.ndarray, months: np.ndarray) -> np.ndarray:
    cols = []
    for mo in sorted(set(months)):
        sel = months == mo
        cols.append(_rows_wmean(values[:, sel], w[sel]))
    return np.stack(cols, axis=1)


def _hydrology_split(
    system: np.ndarray, w: np.ndarray, scen: np.ndarray
) -> tuple[Optional[np.ndarray], Optional[np.ndarray]]:
    """Day masks of the dry (expensive) and wet (cheap) scenario terciles."""
    names = list(dict.fromkeys(scen))
    if len(names) < 3:
        return None, None
    means = {}
    day_mean = np.nanmean(system, axis=1)
    for s in names:
        sel = scen == s
        means[s] = _wmean(day_mean[sel], w[sel])
    order = sorted(names, key=lambda s: means[s])
    third = max(1, len(order) // 3)
    wet = np.isin(scen, order[:third])
    dry = np.isin(scen, order[-third:])
    return dry, wet


def hydrology_ranking(dp: DailyPrices) -> pd.DataFrame:
    """Scenario → system mean price, ordered wet (cheap) to dry."""
    system = np.nanmedian(dp.prices, axis=0)
    day_mean = np.nanmean(system, axis=1)
    scen = dp.days["scenario"].astype(str).to_numpy()
    w = dp.weights
    rows = [
        {"scenario": s, "system_mean_price": _wmean(day_mean[scen == s], w[scen == s])}
        for s in dict.fromkeys(scen)
    ]
    return pd.DataFrame(rows).sort_values("system_mean_price").reset_index(drop=True)


# ---------------------------------------------------------------------------
# Composite score
# ---------------------------------------------------------------------------

#: default composite weights: metric → weight; a negative weight means
#: "lower is better".  Weights are normalised by Σ|w|.
DEFAULT_WEIGHTS: dict[str, float] = {
    "arb_4h_usd_mw_yr": 0.30,
    "arb_2h_usd_mw_yr": 0.10,
    "arb_4h_p10_usd_mw_day": 0.10,
    "spread_k4": 0.10,
    "solar_depression": 0.10,
    "zero_price_share": 0.05,
    "bess_mw_nearby": -0.10,
    "congestion_share_4h": -0.05,
    "kv": 0.05,
}

#: alternative weight sets for the sensitivity check
SENSITIVITY_SETS: dict[str, dict[str, float]] = {
    "arbitrage_only": {"arb_4h_usd_mw_yr": 1.0},
    "equal": {k: math.copysign(1.0, v) for k, v in DEFAULT_WEIGHTS.items()},
    "risk_averse": {
        "arb_4h_usd_mw_yr": 0.20,
        "arb_4h_p10_usd_mw_day": 0.25,
        "spread_k4": 0.10,
        "bess_mw_nearby": -0.25,
        "congestion_share_4h": -0.15,
        "kv": 0.05,
    },
    "no_penalties": {k: v for k, v in DEFAULT_WEIGHTS.items() if v > 0},
}


def composite_score(table: pd.DataFrame, weights: Mapping[str, float]) -> pd.Series:
    """Σ |w| · percentile rank (1 − rank for w < 0), / Σ |w|, in [0, 1].

    Missing metrics or NaN values count as the neutral 0.5.
    """
    total = sum(abs(v) for v in weights.values())
    if total <= 0:
        raise ValueError("weights must not all be zero")
    score = pd.Series(0.0, index=table.index)
    for metric, wt in weights.items():
        if metric in table.columns and table[metric].notna().any():
            pct = table[metric].astype(float).rank(pct=True, method="average")
            pct = pct if wt > 0 else 1.0 - pct
            pct = pct.fillna(0.5)
        else:
            pct = pd.Series(0.5, index=table.index)
        score += abs(wt) * pct
    return score / total


def sensitivity(
    table: pd.DataFrame,
    base: Mapping[str, float],
    sets: Mapping[str, Mapping[str, float]],
    top: int = 10,
    key: str = "bus",
) -> pd.DataFrame:
    """Rank of every bus under each weight set + times in the top-N."""
    out = table[[key]].copy()
    all_sets = {"default": dict(base), **{k: dict(v) for k, v in sets.items()}}
    for name, wts in all_sets.items():
        sc = composite_score(table, wts)
        out[f"rank_{name}"] = sc.rank(ascending=False, method="min").astype(int)
    rank_cols = [c for c in out.columns if c.startswith("rank_")]
    out["times_in_top"] = (out[rank_cols] <= top).sum(axis=1)
    out["best_rank"] = out[rank_cols].min(axis=1)
    out["worst_rank"] = out[rank_cols].max(axis=1)
    return out.sort_values("rank_default").reset_index(drop=True)


def top_per_metric(
    table: pd.DataFrame, metrics: Sequence[str], top: int = 10, key: str = "bus"
) -> pd.DataFrame:
    """Top-N buses for each individual metric (long table)."""
    rows = []
    for metric in metrics:
        if metric not in table.columns:
            continue
        ascending = DEFAULT_WEIGHTS.get(metric, 1.0) < 0
        sub = table[[key, metric]].dropna().sort_values(metric, ascending=ascending)
        for rank, row in enumerate(sub.head(top).itertuples(index=False), start=1):
            rows.append({"metric": metric, "rank": rank, key: row[0], "value": row[1]})
    return pd.DataFrame(rows, columns=["metric", "rank", key, "value"])
