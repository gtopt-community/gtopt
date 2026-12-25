# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Daily (24 h) bus price profiles for the BESS siting screen.

Every price source is reduced to one :class:`DailyPrices` object: a
``(bus, day, hour)`` array of prices in $/MWh plus a table of days with
their weight.  A *day* is one 24-hour price profile; its weight is the
number of calendar days it stands for times the probability of its
scenario, so weighted means over days are expected values per calendar
day.

Sources:

* a solved gtopt output directory (``Bus/balance_dual``):

  - with a ``block_hour_map`` (PLP-style cases: every hour of the
    horizon is assigned to a block), each calendar date gets the 24
    prices of the blocks its hours map to; dates with the same
    hour → block pattern are merged into one day with a count;
  - without it, chronological blocks are expanded to hours by their
    (integer) durations and cut into 24-hour days per stage.

* an hourly long table (``bus, date, hour, price``), e.g. the CEN real
  marginal costs (:mod:`._bess_cen`).
"""

from __future__ import annotations

import logging
import re
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping, Optional

import numpy as np
import pandas as pd

from gtopt_check_output._reader import read_table
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.json_input import resolve_json_path

_LOG = logging.getLogger("gtopt_marginal_units.bess_screen")

HOURS = 24
_MONTHS = {
    m: i + 1
    for i, m in enumerate(
        (
            "january",
            "february",
            "march",
            "april",
            "may",
            "june",
            "july",
            "august",
            "september",
            "october",
            "november",
            "december",
        )
    )
}

#: default regex of bus names that are not grid connection points
#: (internal buses gtopt creates for storage / source generators)
DEFAULT_EXCLUDE = r"_int_bus$"


@dataclass(slots=True)
class DailyPrices:
    """24-hour price profiles of a set of buses.

    ``buses``: one row per bus, columns ``bus`` (key, str), ``name``,
    ``uid`` (gtopt uid or ``<NA>``), ``kv`` (float or NaN).
    ``days``: one row per profile, columns ``scenario``, ``day`` (label),
    ``month`` (1–12 or 0 when unknown), ``count`` (calendar days),
    ``prob`` (scenario probability) and ``weight`` = count × prob.
    ``prices``: float array ``(n_bus, n_day, 24)`` in $/MWh.
    """

    source: str
    buses: pd.DataFrame
    days: pd.DataFrame
    prices: np.ndarray

    def __post_init__(self) -> None:
        n_bus, n_day = len(self.buses), len(self.days)
        if self.prices.shape != (n_bus, n_day, HOURS):
            raise ValueError(
                f"{self.source}: prices shape {self.prices.shape} != "
                f"({n_bus}, {n_day}, {HOURS})"
            )

    @property
    def weights(self) -> np.ndarray:
        """Day weights as a float array."""
        return self.days["weight"].to_numpy(dtype=float)

    def select(self, mask: np.ndarray) -> "DailyPrices":
        """Keep the buses where ``mask`` is true."""
        return DailyPrices(
            self.source,
            self.buses[mask].reset_index(drop=True),
            self.days,
            self.prices[mask],
        )


# ---------------------------------------------------------------------------
# Generic hourly long table (historical prices)
# ---------------------------------------------------------------------------


def from_hourly_long(
    df: pd.DataFrame,
    source: str,
    *,
    max_missing_hours: int = 4,
) -> DailyPrices:
    """Build :class:`DailyPrices` from an hourly long table.

    Columns: ``bus``, ``date`` (anything ``pd.to_datetime`` reads, or an
    int ``YYYYMMDD``), ``hour`` (0–23), ``price``; optional ``name`` and
    ``kv``.  Each date is one day with weight 1.  Missing hours are filled
    by linear interpolation inside the day (then nearest); a bus-day with
    more than ``max_missing_hours`` gaps is NaN and ignored downstream.
    """
    need = {"bus", "date", "hour", "price"}
    if not need <= set(df.columns):
        raise ValueError(f"{source}: hourly table needs columns {sorted(need)}")
    work = df[(df["hour"] >= 0) & (df["hour"] < HOURS)].copy()
    work["date"] = _to_date(work["date"])
    meta_cols = [c for c in ("name", "kv") if c in work.columns]
    buses = (
        work[["bus", *meta_cols]]
        .drop_duplicates("bus")
        .sort_values("bus")
        .reset_index(drop=True)
    )
    if "name" not in buses:
        buses["name"] = buses["bus"]
    if "kv" not in buses:
        buses["kv"] = np.nan
    buses["uid"] = pd.array([pd.NA] * len(buses), dtype="Int64")
    dates = np.sort(work["date"].unique())
    bus_idx = pd.Index(buses["bus"])
    date_idx = pd.Index(dates)
    prices = np.full((len(buses), len(dates), HOURS), np.nan)
    agg = work.groupby(["bus", "date", "hour"], as_index=False)["price"].mean()
    bi = bus_idx.get_indexer(agg["bus"])
    di = date_idx.get_indexer(agg["date"])
    prices[bi, di, agg["hour"].to_numpy(dtype=int)] = agg["price"].to_numpy(float)
    prices = _fill_gaps(prices, max_missing_hours)
    ts = pd.to_datetime(pd.Series(dates))
    days = pd.DataFrame(
        {
            "scenario": "hist",
            "day": ts.dt.strftime("%Y-%m-%d"),
            "stage": 0,
            "month": ts.dt.month.astype(int),
            "count": 1.0,
            "prob": 1.0,
        }
    )
    days["weight"] = days["count"] * days["prob"]
    return DailyPrices(
        source, buses[["bus", "name", "uid", "kv"]], days.reset_index(drop=True), prices
    )


def _to_date(col: pd.Series) -> pd.Series:
    if pd.api.types.is_integer_dtype(col):
        return pd.to_datetime(col.astype(str), format="%Y%m%d")
    return pd.to_datetime(col).dt.normalize()


def _fill_gaps(prices: np.ndarray, max_missing: int) -> np.ndarray:
    """Interpolate missing hours per (bus, day); NaN-out badly gapped days."""
    nan = np.isnan(prices)
    n_missing = nan.sum(axis=2)
    todo = (n_missing > 0) & (n_missing <= max_missing) & (n_missing < HOURS)
    hours = np.arange(HOURS)
    for b, d in zip(*np.nonzero(todo)):
        row = prices[b, d]
        ok = ~np.isnan(row)
        prices[b, d] = np.interp(hours, hours[ok], row[ok])
    prices[n_missing > max_missing] = np.nan
    return prices


# ---------------------------------------------------------------------------
# gtopt output directory
# ---------------------------------------------------------------------------


def load_planning(output_dir: Path, planning: Optional[Path] = None) -> dict[str, Any]:
    """The planning JSON of a run (``planning.json`` in the output dir)."""
    path = resolve_json_path(planning or output_dir / "planning.json")
    if not path.is_file():
        raise FileNotFoundError(
            f"{path} not found (pass --planning with the case JSON)"
        )
    return dict(load_case_planning(path))


def scenario_probabilities(planning: Mapping[str, Any]) -> dict[int, float]:
    """Scenario uid → normalised probability (equal when all are zero)."""
    scen = planning.get("simulation", {}).get("scenario_array", []) or []
    raw = {
        int(s.get("uid", i + 1)): float(s.get("probability_factor", 1.0) or 0.0)
        for i, s in enumerate(scen)
    }
    total = sum(raw.values())
    if not raw:
        return {1: 1.0}
    if total <= 0:
        return {u: 1.0 / len(raw) for u in raw}
    return {u: p / total for u, p in raw.items()}


def bus_table(
    planning: Mapping[str, Any], exclude: Optional[str] = DEFAULT_EXCLUDE
) -> pd.DataFrame:
    """Buses of a planning: ``bus`` (= name), ``name``, ``uid``, ``kv``."""
    rows = []
    pat = re.compile(exclude) if exclude else None
    for i, b in enumerate(planning.get("system", {}).get("bus_array", []) or []):
        name = str(b.get("name", b.get("uid", i + 1)))
        if pat is not None and pat.search(name):
            continue
        kv = b.get("voltage")
        rows.append(
            {
                "bus": name,
                "name": name,
                "uid": int(b.get("uid", i + 1)),
                "kv": float(kv) if isinstance(kv, (int, float)) else np.nan,
            }
        )
    out = pd.DataFrame(rows, columns=["bus", "name", "uid", "kv"])
    out["uid"] = out["uid"].astype("Int64")
    return out


def read_bus_prices(output_dir: Path) -> pd.DataFrame:
    """``Bus/balance_dual`` as long ``scenario, stage, block, uid, value``."""
    df = read_table(output_dir, "Bus/balance_dual")
    if df is None or df.empty:
        raise FileNotFoundError(
            f"{output_dir}: Bus/balance_dual not found (run gtopt with "
            "--write-out sol,dual)"
        )
    keys = [c for c in ("scenario", "stage", "block") if c in df.columns]
    if not ("uid" in df.columns and "value" in df.columns):
        uid_cols = [c for c in df.columns if str(c).startswith("uid:")]
        df = df.melt(id_vars=keys, value_vars=uid_cols, var_name="uid")
        df["uid"] = df["uid"].str.split(":").str[1]
    df = df[[*keys, "uid", "value"]].copy()
    for col in ("scenario", "stage", "block"):
        if col not in df.columns:
            df[col] = 1
    for col in ("scenario", "stage", "block", "uid"):
        df[col] = df[col].astype(int)
    df["value"] = df["value"].astype(float)
    return df


def _resolve_table(planning_ref: str, search: list[Path]) -> Optional[Path]:
    for base in search:
        for ext in ("", ".parquet", ".csv"):
            path = base / f"{planning_ref}{ext}"
            if path.is_file():
                return path
    return None


def block_hour_map(
    planning: Mapping[str, Any],
    output_dir: Path,
    override: Optional[Path] = None,
    input_dir: Optional[Path] = None,
) -> Optional[pd.DataFrame]:
    """The case's hour → block table (``year, month, day, hour, block``)."""
    ref: Any = None
    if override is not None:
        ref = str(override)
        path: Optional[Path] = override
    else:
        ref = planning.get("simulation", {}).get("block_hour_map")
        path = None
    if isinstance(ref, list):
        df = pd.DataFrame(ref)
    elif isinstance(ref, str):
        if path is None:
            opts_in = planning.get("options", {}).get("input_directory")
            search = [p for p in (input_dir,) if p is not None]
            if isinstance(opts_in, str):
                search += [
                    Path(opts_in),
                    output_dir / opts_in,
                    output_dir.parent / opts_in,
                ]
            search += [output_dir, output_dir.parent]
            path = _resolve_table(ref, search)
        if path is None or not path.is_file():
            _LOG.warning("block_hour_map %r not found; using chronological blocks", ref)
            return None
        df = pd.read_parquet(path) if path.suffix == ".parquet" else pd.read_csv(path)
    else:
        return None
    if not {"month", "day", "hour", "block"} <= set(df.columns):
        _LOG.warning("block_hour_map lacks month/day/hour/block; ignored")
        return None
    if "year" not in df.columns:
        df["year"] = 2001
    return df[["year", "month", "day", "hour", "block"]].astype(int)


def _days_from_hour_map(
    bhm: pd.DataFrame, block_stage: Mapping[int, int]
) -> tuple[pd.DataFrame, np.ndarray]:
    """Unique 24-h block patterns: (days table, pattern array (n, 24))."""
    hour0 = bhm["hour"] - bhm["hour"].min()  # 1..24 or 0..23 → 0..23
    work = bhm.assign(h=hour0)
    work = work[(work["h"] >= 0) & (work["h"] < HOURS)]
    wide = work.pivot_table(
        index=["year", "month", "day"], columns="h", values="block", aggfunc="first"
    )
    wide = wide.dropna()  # incomplete dates (DST, partial horizon)
    wide = wide.reindex(columns=range(HOURS)).dropna().astype(int)
    pats = wide.to_numpy()
    uniq, inv, counts = np.unique(pats, axis=0, return_inverse=True, return_counts=True)
    first_month = (
        pd.Series(wide.index.get_level_values("month"))
        .groupby(np.asarray(inv).ravel())
        .first()
    )
    days = pd.DataFrame(
        {
            "stage": [int(block_stage.get(int(p[0]), 0)) for p in uniq],
            "month": first_month.sort_index().to_numpy(dtype=int),
            "count": counts.astype(float),
        }
    )
    return days, uniq


def _chronological_days(
    planning: Mapping[str, Any],
) -> tuple[pd.DataFrame, np.ndarray]:
    """24-h block patterns from chronological blocks of each stage."""
    sim = planning.get("simulation", {})
    blocks = sim.get("block_array", []) or []
    dur = [float(b.get("duration", 1.0)) for b in blocks]
    uids = [int(b.get("uid", i + 1)) for i, b in enumerate(blocks)]
    rows, pats = [], []
    for s_idx, st in enumerate(sim.get("stage_array", []) or []):
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", len(blocks) - first))
        hours: list[int] = []
        for k in range(first, first + count):
            reps = int(round(dur[k]))
            if abs(dur[k] - reps) > 1e-6 or reps < 1:
                _LOG.warning(
                    "stage %s block %s duration %.3f h is not a whole number "
                    "of hours; rounded to %d",
                    st.get("uid", s_idx + 1),
                    uids[k],
                    dur[k],
                    max(reps, 1),
                )
                reps = max(reps, 1)
            hours += [uids[k]] * reps
        n_days = len(hours) // HOURS
        if n_days == 0:
            _LOG.warning(
                "stage %s spans %d h < 24 h; skipped",
                st.get("uid", s_idx + 1),
                len(hours),
            )
            continue
        month = st.get("month")
        m = (
            _MONTHS.get(month.lower(), 0)
            if isinstance(month, str)
            else (int(month) if isinstance(month, int) else 0)
        )
        for d in range(n_days):
            pats.append(hours[d * HOURS : (d + 1) * HOURS])
            rows.append(
                {"stage": int(st.get("uid", s_idx + 1)), "month": m, "count": 1.0}
            )
    if not pats:
        raise ValueError("no stage spans a full 24-hour day")
    return pd.DataFrame(rows), np.asarray(pats, dtype=int)


def from_gtopt_output(
    output_dir: Path,
    source: Optional[str] = None,
    *,
    planning: Optional[Path] = None,
    hour_map: Optional[Path] = None,
    input_dir: Optional[Path] = None,
    exclude: Optional[str] = DEFAULT_EXCLUDE,
) -> DailyPrices:
    """Daily bus price profiles of a solved gtopt run."""
    output_dir = Path(output_dir)
    plan = load_planning(output_dir, planning)
    label = source or output_dir.name
    buses = bus_table(plan, exclude)
    probs = scenario_probabilities(plan)
    sim = plan.get("simulation", {})
    block_stage: dict[int, int] = {}
    blocks = sim.get("block_array", []) or []
    for s_idx, st in enumerate(sim.get("stage_array", []) or []):
        first = int(st.get("first_block", 0))
        for k in range(first, first + int(st.get("count_block", 0))):
            if k < len(blocks):
                block_stage[int(blocks[k].get("uid", k + 1))] = int(
                    st.get("uid", s_idx + 1)
                )
    bhm = block_hour_map(plan, output_dir, hour_map, input_dir)
    if bhm is not None:
        day_rows, patterns = _days_from_hour_map(bhm, block_stage)
    else:
        day_rows, patterns = _chronological_days(plan)

    long = read_bus_prices(output_dir)
    long = long[long["uid"].isin(buses["uid"].astype(int))]
    scen_uids = sorted(int(s) for s in long["scenario"].unique())
    block_uids = np.unique(patterns)
    bus_uids = buses["uid"].astype(int).to_numpy()
    # dense (scenario, bus, block) cube; blocks absent from the output → NaN
    s_idx = pd.Index(scen_uids)
    b_idx = pd.Index(bus_uids)
    k_idx = pd.Index(block_uids)
    cube = np.full((len(scen_uids), len(bus_uids), len(block_uids)), np.nan)
    kk = k_idx.get_indexer(long["block"])
    ok = kk >= 0
    cube[
        s_idx.get_indexer(long["scenario"][ok]),
        b_idx.get_indexer(long["uid"][ok]),
        kk[ok],
    ] = long["value"].to_numpy(float)[ok]
    # gtopt elides zero entries: a block written for some bus of a
    # scenario but missing for another bus is a zero price there
    seen = np.zeros((len(scen_uids), len(block_uids)), dtype=bool)
    seen[s_idx.get_indexer(long["scenario"][ok]), kk[ok]] = True
    bus_seen = np.zeros(len(bus_uids), dtype=bool)
    bus_seen[b_idx.get_indexer(long["uid"][ok])] = True
    fill = seen[:, None, :] & bus_seen[None, :, None]
    cube = np.where(np.isnan(cube) & fill, 0.0, cube)
    pat_idx = k_idx.get_indexer(patterns.ravel()).reshape(patterns.shape)

    all_days, all_prices = [], []
    for si, scen in enumerate(scen_uids):
        prob = probs.get(scen, 1.0 / len(scen_uids))
        d = day_rows.copy()
        d["scenario"] = str(scen)
        d["prob"] = prob
        d["day"] = [f"st{r.stage}-p{i}" for i, r in enumerate(d.itertuples())]
        all_days.append(d)
        # (bus, day, 24)
        all_prices.append(cube[si][:, pat_idx])
    days = pd.concat(all_days, ignore_index=True)
    days["weight"] = days["count"] * days["prob"]
    prices = np.concatenate(all_prices, axis=1)
    keep = ~np.all(np.isnan(prices), axis=(1, 2))
    if not keep.all():
        _LOG.info("%s: %d buses without prices dropped", label, int((~keep).sum()))
    return DailyPrices(
        label,
        buses[keep].reset_index(drop=True),
        days[["scenario", "day", "stage", "month", "count", "prob", "weight"]],
        prices[keep],
    )
