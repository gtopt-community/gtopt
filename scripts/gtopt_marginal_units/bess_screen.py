# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-marginal-units bess-screen`` — pre-screen buses for batteries.

Ranks the buses of a system by how attractive they are for a stand-alone
battery (BESS), from one or more price sources:

* ``--gtopt-output LABEL=DIR`` — a solved gtopt run (``Bus/balance_dual``,
  scenario-weighted; PLP-style cases are put back on the clock with their
  ``block_hour_map``);
* ``--hourly-prices LABEL=FILE`` — any hourly long table
  (``bus, date, hour, price[, kv, name]``, parquet or csv);
* ``--cen-cmg DIR`` — CEN real marginal costs fetched with
  ``gtopt-marginal-units bess-screen fetch-cen`` (Chile).

Per bus it reports the daily spreads, the perfect-foresight arbitrage
value of a 1 MW price-taker battery (2 h / 4 h by default, one cycle a
day; see :mod:`._bess_metrics`), the solar-hours depression, zero-price
hours, seasonality, the dry / wet hydrology split, the congestion share
and, for gtopt sources, adjacent-line binding and the batteries already
connected nearby.  A transparent composite score (weights printed and
overridable, with a sensitivity check) ranks the buses of the first
gtopt source; the other sources are matched onto those buses and enter
the combined score with ``--source-weight``.

Outputs (``-o DIR``): ``ranking.csv``, ``metrics_<source>.csv``,
``monthly_<source>.csv``, ``profiles_<source>.csv``,
``sensitivity.csv``, ``top_per_metric.csv``, ``agreement.csv``,
``candidates.csv`` (hand-off: bus, power and energy suggestion,
rationale), ``bess_screen.xlsx`` (all tables + charts) and
``bess_screen.md``.
"""

from __future__ import annotations

import argparse
import json
import logging
import math
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Mapping, Optional, Sequence

import numpy as np
import pandas as pd

from gtopt_marginal_units import _bess_cen
from gtopt_marginal_units._bess_metrics import (
    DEFAULT_WEIGHTS,
    SENSITIVITY_SETS,
    BessSpec,
    HourSets,
    ScreenResult,
    composite_score,
    compute_metrics,
    hydrology_ranking,
    parse_hours,
    top_per_metric,
)
from gtopt_marginal_units._bess_network import match_buses, network_context
from gtopt_marginal_units._bess_prices import (
    DEFAULT_EXCLUDE,
    DailyPrices,
    from_gtopt_output,
    from_hourly_long,
    load_planning,
)
from gtopt_shared.check_options import parse_args_checked

_LOG = logging.getLogger("gtopt_marginal_units.bess_screen")

#: metrics copied from the secondary sources onto the reference buses
SHARED_METRICS = (
    "mean_price",
    "spread_k4",
    "solar_depression",
    "zero_price_share",
    "arb_2h_usd_mw_yr",
    "arb_4h_usd_mw_yr",
    "arb_4h_p10_usd_mw_day",
)

#: metrics listed in the per-metric top-N table
RANKED_METRICS = (
    "arb_4h_usd_mw_yr",
    "arb_2h_usd_mw_yr",
    "arb_4h_p10_usd_mw_day",
    "spread_maxmin",
    "spread_k2",
    "spread_k4",
    "solar_depression",
    "zero_price_share",
    "night_day_ratio",
    "std_price",
    "arb_4h_dry_usd_mw_yr",
    "arb_4h_wet_usd_mw_yr",
    "seasonality_4h",
    "bess_mw_nearby",
    "congestion_share_4h",
)


@dataclass(slots=True)
class Source:
    """One price source on the command line."""

    label: str
    kind: str  # "gtopt" | "hourly" | "cen"
    path: Path
    weight: float = 1.0
    planning: Optional[Path] = None
    hour_map: Optional[Path] = None


@dataclass(slots=True)
class ScreenConfig:
    """Options of one screening run."""

    spec: BessSpec = field(default_factory=BessSpec)
    hours: HourSets = field(default_factory=HourSets)
    weights: dict[str, float] = field(default_factory=lambda: dict(DEFAULT_WEIGHTS))
    min_kv: float = 0.0
    top: int = 10
    annex: int = 30
    exclude: Optional[str] = DEFAULT_EXCLUDE
    extra_batteries: list[dict[str, Any]] = field(default_factory=list)
    jobs: int = 1
    binding_frac: float = 0.98
    #: candidates: skip a bus whose intra-day price shape correlates above
    #: this with an already picked one (``None``: plain top N)
    diversify: Optional[float] = None


@dataclass(slots=True)
class ScreenOutput:
    """Everything one run produces (also written by :func:`write_outputs`)."""

    ranking: pd.DataFrame
    results: dict[str, ScreenResult]
    sensitivity: pd.DataFrame
    top_metric: pd.DataFrame
    agreement: pd.DataFrame
    candidates: pd.DataFrame
    hydrology: dict[str, pd.DataFrame]
    mapping: dict[str, pd.DataFrame]
    config: ScreenConfig
    sources: list[Source]


# ---------------------------------------------------------------------------
# Loading
# ---------------------------------------------------------------------------


def load_source(src: Source, cfg: ScreenConfig) -> DailyPrices:
    """Daily prices of one source, filtered by ``min_kv``."""
    if src.kind == "gtopt":
        dp = from_gtopt_output(
            src.path,
            src.label,
            planning=src.planning,
            hour_map=src.hour_map,
            exclude=cfg.exclude,
        )
    elif src.kind == "cen":
        dp = from_hourly_long(_bess_cen.load_hourly(src.path), src.label)
    else:
        table = (
            pd.read_parquet(src.path)
            if src.path.suffix == ".parquet" or src.path.is_dir()
            else pd.read_csv(src.path)
        )
        dp = from_hourly_long(table, src.label)
    if cfg.min_kv > 0:
        kv = dp.buses["kv"].astype(float).to_numpy()
        dp = dp.select(~(kv < cfg.min_kv))  # unknown kV is kept
    return dp


# ---------------------------------------------------------------------------
# Screening
# ---------------------------------------------------------------------------


def screen(sources: Sequence[Source], cfg: ScreenConfig) -> ScreenOutput:
    """Compute the metrics of every source and the combined ranking."""
    if not sources:
        raise ValueError("no price source given")
    results: dict[str, ScreenResult] = {}
    hydro: dict[str, pd.DataFrame] = {}
    daily: dict[str, DailyPrices] = {}
    for src in sources:
        dp = load_source(src, cfg)
        daily[src.label] = dp
        _LOG.info(
            "%s: %d buses x %d day profiles", src.label, len(dp.buses), len(dp.days)
        )
        res = compute_metrics(dp, cfg.spec, cfg.hours, jobs=cfg.jobs)
        if src.kind == "gtopt":
            plan = load_planning(src.path, src.planning)
            net = network_context(
                plan,
                src.path,
                extra_batteries=cfg.extra_batteries,
                binding_frac=cfg.binding_frac,
            )
            res.metrics = res.metrics.merge(net, on="uid", how="left")
            if dp.days["scenario"].nunique() > 1:
                hydro[src.label] = hydrology_ranking(dp)
        res.metrics["score"] = composite_score(res.metrics, cfg.weights)
        results[src.label] = res

    ref_src = next((s for s in sources if s.kind == "gtopt"), sources[0])
    ref = results[ref_src.label].metrics.copy()
    weights = {ref_src.label: ref_src.weight}
    scores = {ref_src.label: ref["score"]}
    mapping: dict[str, pd.DataFrame] = {}
    agree_rows = []
    for src in sources:
        if src.label == ref_src.label:
            continue
        other = results[src.label].metrics
        mp = match_buses(other[["bus", "name", "kv"]], ref[["bus", "name", "kv"]])
        mapping[src.label] = mp
        cols = ["bus", "score", *[c for c in SHARED_METRICS if c in other.columns]]
        sub = other[cols].rename(columns={c: f"{src.label}:{c}" for c in cols})
        merged = mp.merge(
            sub, left_on="source_bus", right_on=f"{src.label}:bus", how="left"
        )
        merged = merged.rename(
            columns={
                "method": f"{src.label}:match",
                "source_bus": f"{src.label}:bus_matched",
            }
        ).drop(columns=[f"{src.label}:bus", "score"])
        ref = ref.merge(merged, left_on="bus", right_on="target_bus", how="left").drop(
            columns="target_bus"
        )
        weights[src.label] = src.weight
        scores[src.label] = ref[f"{src.label}:score"]
        agree_rows.append(_agreement(ref, ref_src.label, src.label, cfg.top))

    ref["score_combined"] = _combine(scores, weights)
    ref = ref.sort_values("score_combined", ascending=False).reset_index(drop=True)
    ref.insert(0, "rank", np.arange(1, len(ref) + 1))
    sens = _sensitivity(results, sources, ref_src, mapping, cfg)
    top_metric = pd.concat(
        [
            top_per_metric(r.metrics, RANKED_METRICS, cfg.top).assign(source=label)
            for label, r in results.items()
        ],
        ignore_index=True,
    )
    agreement = pd.DataFrame(
        agree_rows,
        columns=[
            "reference",
            "source",
            "matched_buses",
            "spearman_arb_4h",
            "spearman_score",
            f"top{cfg.top}_overlap_arb_4h",
            f"top{cfg.top}_overlap_score",
        ],
    )
    corr = (
        shape_correlation(daily[ref_src.label]) if cfg.diversify is not None else None
    )
    candidates = make_candidates(
        ref, cfg, [s.label for s in sources if s.label != ref_src.label], corr
    )
    return ScreenOutput(
        ref,
        results,
        sens,
        top_metric,
        agreement,
        candidates,
        hydro,
        mapping,
        cfg,
        list(sources),
    )


def _combine(
    scores: Mapping[str, pd.Series], weights: Mapping[str, float]
) -> pd.Series:
    num = sum(weights[k] * s.fillna(0.0) for k, s in scores.items())
    den: Any = sum(weights[k] * s.notna().astype(float) for k, s in scores.items())
    return num / den.replace(0.0, np.nan)


def _agreement(table: pd.DataFrame, ref: str, other: str, top: int) -> dict[str, Any]:
    col = f"{other}:arb_4h_usd_mw_yr"
    sub = table[["bus", "arb_4h_usd_mw_yr", "score", col, f"{other}:score"]].dropna()
    n = len(sub)

    def overlap(a: str, b: str) -> int:
        ta = set(sub.nlargest(top, a)["bus"])
        tb = set(sub.nlargest(top, b)["bus"])
        return len(ta & tb)

    return {
        "reference": ref,
        "source": other,
        "matched_buses": n,
        "spearman_arb_4h": (
            float(sub["arb_4h_usd_mw_yr"].corr(sub[col], method="spearman"))
            if n > 2
            else np.nan
        ),
        "spearman_score": (
            float(sub["score"].corr(sub[f"{other}:score"], method="spearman"))
            if n > 2
            else np.nan
        ),
        f"top{top}_overlap_arb_4h": overlap("arb_4h_usd_mw_yr", col) if n else 0,
        f"top{top}_overlap_score": overlap("score", f"{other}:score") if n else 0,
    }


def _sensitivity(
    results: Mapping[str, ScreenResult],
    sources: Sequence[Source],
    ref_src: Source,
    mapping: Mapping[str, pd.DataFrame],
    cfg: ScreenConfig,
) -> pd.DataFrame:
    """Combined rank of every reference bus under each weight set."""
    ref = results[ref_src.label].metrics
    out = ref[["bus"]].copy()
    sets = {"default": cfg.weights, **SENSITIVITY_SETS}
    for name, wts in sets.items():
        scores = {ref_src.label: composite_score(ref, wts)}
        weights = {ref_src.label: ref_src.weight}
        for src in sources:
            if src.label == ref_src.label:
                continue
            other = results[src.label].metrics
            sc = pd.Series(composite_score(other, wts).to_numpy(), index=other["bus"])
            mp = mapping[src.label].set_index("target_bus")["source_bus"]
            scores[src.label] = pd.Series(
                out["bus"].map(mp).map(sc).to_numpy(dtype=float), index=out.index
            )
            weights[src.label] = src.weight
        comb = _combine(scores, weights)
        out[f"rank_{name}"] = comb.rank(ascending=False, method="min")
    rank_cols = [c for c in out.columns if c.startswith("rank_")]
    out["times_in_top"] = (out[rank_cols] <= cfg.top).sum(axis=1)
    out["best_rank"] = out[rank_cols].min(axis=1)
    out["worst_rank"] = out[rank_cols].max(axis=1)
    return out.sort_values("rank_default").reset_index(drop=True)


# ---------------------------------------------------------------------------
# Candidates (hand-off)
# ---------------------------------------------------------------------------


def suggested_power_mw(kv: float) -> float:
    """A connection-sized power suggestion [MW] from the bus voltage."""
    if not isinstance(kv, (int, float)) or math.isnan(kv):
        return 50.0
    for limit, mw in ((66, 20.0), (110, 50.0), (154, 75.0), (220, 100.0)):
        if kv <= limit:
            return mw
    return 200.0


def _fmt(v: Any, spec: str = ",.0f") -> str:
    try:
        f = float(v)
    except (TypeError, ValueError):
        return "n/a"
    return "n/a" if math.isnan(f) else format(f, spec)


def _pct(v: Any) -> str:
    out = _fmt(100 * float(v) if isinstance(v, (int, float)) else v, ".0f")
    return out if out == "n/a" else f"{out}%"


def rationale(row: Mapping[str, Any], others: Sequence[str]) -> str:
    """One-line reason for a candidate."""
    parts = [
        f"arb4h {_fmt(row.get('arb_4h_usd_mw_yr'))} USD/MW-yr",
        f"P10 {_fmt(row.get('arb_4h_p10_usd_mw_day'), ',.1f')} USD/MW-day",
        f"top4-bottom4 {_fmt(row.get('spread_k4'), ',.1f')} USD/MWh",
        f"solar dip {_pct(row.get('solar_depression'))}",
        f"zero-price h {_pct(row.get('zero_price_share'))}",
        f"congestion share {_pct(row.get('congestion_share_4h'))}",
        f"BESS nearby {_fmt(row.get('bess_mw_nearby'))} MW",
    ]
    for o in others:
        parts.append(f"{o} arb4h {_fmt(row.get(f'{o}:arb_4h_usd_mw_yr'))}")
    return "; ".join(parts)


def shape_correlation(dp: DailyPrices) -> pd.DataFrame:
    """Bus x bus correlation of the intra-day price shape.

    The shape is the hourly price minus its daily mean, so buses that
    only differ by level (losses) or by season correlate ~1 while buses
    in different congestion zones do not.
    """
    p = dp.prices - np.nanmean(dp.prices, axis=2, keepdims=True)
    flat = p.reshape(p.shape[0], -1)
    flat = np.where(np.isnan(flat), 0.0, flat)
    with np.errstate(invalid="ignore", divide="ignore"):
        corr = np.corrcoef(flat)
    names = dp.buses["bus"].to_numpy()
    return pd.DataFrame(np.nan_to_num(corr, nan=0.0), index=names, columns=names)


def _pick(table: pd.DataFrame, n: int, corr: Optional[pd.DataFrame], limit: float):
    if corr is None:
        return table.head(n)
    picked: list[int] = []
    for i, bus in zip(table.index, table["bus"]):
        if len(picked) == n:
            break
        if bus in corr.index and any(
            corr.at[bus, table.at[j, "bus"]] > limit
            for j in picked
            if table.at[j, "bus"] in corr.columns
        ):
            continue
        picked.append(i)
    return table.loc[picked]


def make_candidates(
    table: pd.DataFrame,
    cfg: ScreenConfig,
    others: Sequence[str] = (),
    corr: Optional[pd.DataFrame] = None,
) -> pd.DataFrame:
    """Top-N candidates in the hot-start hand-off format.

    Columns: ``bus, bus_uid, bus_name, power_mw, energy_mwh, duration_h,
    type, name, capex, energy_capex, fixed_om, efficiency, life, wacc,
    rank, score, rationale`` (cost fields left empty: the consumer
    applies its own defaults).
    """
    rows = []
    long_d = max(cfg.spec.durations_h)
    short_d = min(cfg.spec.durations_h)
    chosen = _pick(table, cfg.top, corr, cfg.diversify or 1.0)
    for r in chosen.to_dict("records"):
        gain = r.get("duration_gain", np.nan)
        dur = (
            long_d
            if (isinstance(gain, float) and gain >= 1.5) or pd.isna(gain)
            else short_d
        )
        power = suggested_power_mw(float(r.get("kv", np.nan)))
        uid = r.get("uid")
        rows.append(
            {
                "bus": r["bus"],
                "bus_uid": int(uid) if pd.notna(uid) else pd.NA,
                "bus_name": r.get("name", r["bus"]),
                "power_mw": power,
                "energy_mwh": power * dur,
                "duration_h": dur,
                "type": "bess",
                "name": f"BESS_{r['bus']}",
                "capex": pd.NA,
                "energy_capex": pd.NA,
                "fixed_om": pd.NA,
                "efficiency": cfg.spec.rte,
                "life": pd.NA,
                "wacc": pd.NA,
                "rank": int(r["rank"]),
                "score": float(r["score_combined"]),
                "rationale": rationale(r, others),
            }
        )
    out = pd.DataFrame(rows)
    if not out.empty:
        out["bus_uid"] = out["bus_uid"].astype("Int64")
    return out


# ---------------------------------------------------------------------------
# Writers
# ---------------------------------------------------------------------------


def _md_table(df: pd.DataFrame, floatfmt: str = ",.1f") -> str:
    cols = list(df.columns)
    lines = ["| " + " | ".join(str(c) for c in cols) + " |", "|" + "---|" * len(cols)]
    for row in df.itertuples(index=False):
        cells = []
        for v in row:
            if isinstance(v, (float, np.floating)):
                cells.append("" if math.isnan(v) else format(float(v), floatfmt))
            else:
                cells.append(str(v))
        lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines)


def ranking_view(out: ScreenOutput, n: int) -> pd.DataFrame:
    """Compact ranking columns (the report table)."""
    cols = [
        "rank",
        "bus",
        "kv",
        "score_combined",
        "arb_4h_usd_mw_yr",
        "arb_2h_usd_mw_yr",
        "arb_4h_p10_usd_mw_day",
        "spread_k4",
        "solar_depression",
        "zero_price_share",
        "congestion_share_4h",
        "bess_mw_nearby",
    ]
    for s in out.sources:
        cols += [f"{s.label}:arb_4h_usd_mw_yr", f"{s.label}:bus_matched"]
    return out.ranking[[c for c in cols if c in out.ranking.columns]].head(n)


def markdown_report(out: ScreenOutput) -> str:
    """Summary in Markdown (method, weights, top-N, agreement, sensitivity)."""
    cfg = out.config
    lines = [
        "# BESS siting screen",
        "",
        "Sources: "
        + ", ".join(
            f"`{s.label}` ({s.kind}, weight {s.weight:g})" for s in out.sources
        ),
        "",
        f"Battery: {cfg.spec.power_mw:g} MW, durations "
        f"{', '.join(f'{d:g} h' for d in cfg.spec.durations_h)}, round-trip "
        f"efficiency {cfg.spec.rte:g}, {cfg.spec.cycles:g} cycle(s)/day, perfect "
        "foresight, price taker.",
        "",
        "Composite score weights (negative = lower is better; percentile ranks):",
        "",
        _md_table(
            pd.DataFrame([{"metric": k, "weight": v} for k, v in cfg.weights.items()]),
            ".2f",
        ),
        "",
        f"## Top {cfg.top}",
        "",
        _md_table(ranking_view(out, cfg.top)),
        "",
    ]
    if not out.agreement.empty:
        lines += ["## Source agreement", "", _md_table(out.agreement, ".2f"), ""]
    sens = out.sensitivity.head(cfg.annex)
    lines += [
        "## Weight sensitivity",
        "",
        _md_table(sens, ".0f"),
        "",
        f"## Annex: top {cfg.annex}",
        "",
        _md_table(ranking_view(out, cfg.annex)),
        "",
    ]
    return "\n".join(lines)


def _profiles_wide(out: ScreenOutput, label: str, buses: Sequence[str]) -> pd.DataFrame:
    prof = out.results[label].profiles
    wide = prof.pivot(index="hour", columns="bus", values="price")
    keep = ["__system__", *[b for b in buses if b in wide.columns]]
    return wide[keep].rename(columns={"__system__": "system"}).reset_index()


def write_excel(out: ScreenOutput, path: Path) -> None:
    """Workbook with every table plus line / bars charts."""
    # pylint: disable=import-outside-toplevel
    from openpyxl.chart import BarChart, LineChart, Reference

    top_buses = list(out.ranking["bus"].head(out.config.top))
    ref_label = next(
        (s.label for s in out.sources if s.kind == "gtopt"), out.sources[0].label
    )
    with pd.ExcelWriter(path, engine="openpyxl") as xw:
        ranking_view(out, out.config.annex).to_excel(xw, sheet_name="top", index=False)
        out.ranking.to_excel(xw, sheet_name="ranking_full", index=False)
        out.candidates.to_excel(xw, sheet_name="candidates", index=False)
        out.sensitivity.to_excel(xw, sheet_name="sensitivity", index=False)
        out.top_metric.to_excel(xw, sheet_name="top_per_metric", index=False)
        if not out.agreement.empty:
            out.agreement.to_excel(xw, sheet_name="agreement", index=False)
        pd.DataFrame(
            [{"metric": k, "weight": v} for k, v in out.config.weights.items()]
        ).to_excel(xw, sheet_name="weights", index=False)
        for label, res in out.results.items():
            tag = label[:20]
            res.metrics.to_excel(xw, sheet_name=f"m_{tag}", index=False)
            res.monthly.to_excel(xw, sheet_name=f"monthly_{tag}", index=False)
            buses = top_buses if label == ref_label else _mapped(out, label, top_buses)
            _profiles_wide(out, label, buses).to_excel(
                xw, sheet_name=f"prof_{tag}", index=False
            )
        for label, mp in out.mapping.items():
            mp.to_excel(xw, sheet_name=f"map_{label[:20]}", index=False)
        for label, hy in out.hydrology.items():
            hy.to_excel(xw, sheet_name=f"hydro_{label[:20]}", index=False)
        dist = _distribution(out, ref_label, top_buses)
        dist.to_excel(xw, sheet_name="distribution", index=False)

        wb = xw.book
        for label in out.results:
            ws = wb[f"prof_{label[:20]}"]
            chart = LineChart()
            chart.title = f"Average daily price profile ({label})"
            chart.y_axis.title = "USD/MWh"
            chart.x_axis.title = "hour"
            data = Reference(
                ws, min_col=2, min_row=1, max_col=ws.max_column, max_row=25
            )
            chart.add_data(data, titles_from_data=True)
            chart.set_categories(Reference(ws, min_col=1, min_row=2, max_row=25))
            chart.width, chart.height = 24, 12
            ws.add_chart(chart, "A28")
        ws = wb["distribution"]
        bars = BarChart()
        bars.title = "Daily 4 h arbitrage value: P10 / P50 / P90 (USD/MW-day)"
        data = Reference(ws, min_col=2, min_row=1, max_col=4, max_row=ws.max_row)
        bars.add_data(data, titles_from_data=True)
        bars.set_categories(Reference(ws, min_col=1, min_row=2, max_row=ws.max_row))
        bars.width, bars.height = 24, 12
        ws.add_chart(bars, "G2")


def _mapped(out: ScreenOutput, label: str, buses: Sequence[str]) -> list[str]:
    mp = out.mapping.get(label)
    if mp is None:
        return list(buses)
    m = mp.set_index("target_bus")["source_bus"]
    return [str(m[b]) for b in buses if b in m.index and pd.notna(m[b])]


def _distribution(out: ScreenOutput, label: str, buses: Sequence[str]) -> pd.DataFrame:
    met = out.results[label].metrics.set_index("bus")
    cols = [f"arb_4h_p{q}_usd_mw_day" for q in (10, 50, 90)]
    have = [b for b in buses if b in met.index]
    df = met.loc[have, [c for c in cols if c in met.columns]].reset_index()
    return df.rename(columns={c: c.split("_")[2].upper() for c in cols})


def write_outputs(out: ScreenOutput, out_dir: Path, excel: bool = True) -> list[Path]:
    """Write every table, the workbook and the Markdown report."""
    out_dir.mkdir(parents=True, exist_ok=True)
    written = []

    def put(df: pd.DataFrame, name: str) -> None:
        p = out_dir / name
        df.to_csv(p, index=False)
        written.append(p)

    put(out.ranking, "ranking.csv")
    put(out.sensitivity, "sensitivity.csv")
    put(out.top_metric, "top_per_metric.csv")
    put(out.agreement, "agreement.csv")
    put(out.candidates, "candidates.csv")
    for label, res in out.results.items():
        put(res.metrics, f"metrics_{label}.csv")
        put(res.monthly, f"monthly_{label}.csv")
        put(res.profiles, f"profiles_{label}.csv")
    for label, mp in out.mapping.items():
        put(mp, f"bus_map_{label}.csv")
    md = out_dir / "bess_screen.md"
    md.write_text(markdown_report(out), encoding="utf-8")
    written.append(md)
    if excel:
        xl = out_dir / "bess_screen.xlsx"
        write_excel(out, xl)
        written.append(xl)
    return written


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def _labelled(text: str, kind: str) -> Source:
    if "=" in text:
        label, path = text.split("=", 1)
    else:
        path = text
        label = Path(text.rstrip("/")).name or kind
    return Source(label=label, kind=kind, path=Path(path))


def build_parser() -> argparse.ArgumentParser:
    """Argument parser of ``bess-screen``."""
    p = argparse.ArgumentParser(
        prog="gtopt-marginal-units bess-screen",
        description=__doc__.split("\n\n", 1)[0] if __doc__ else None,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument(
        "--gtopt-output",
        action="append",
        default=[],
        metavar="[LABEL=]DIR",
        help="a solved gtopt run (Bus/balance_dual, planning.json); repeatable",
    )
    p.add_argument(
        "--hourly-prices",
        action="append",
        default=[],
        metavar="[LABEL=]FILE",
        help="hourly long table, parquet or csv: bus, date, hour (0-23), "
        "price[, kv, name]; repeatable",
    )
    p.add_argument(
        "--cen-cmg",
        action="append",
        default=[],
        metavar="[LABEL=]DIR",
        help="CEN real marginal costs fetched with bess-screen fetch-cen; repeatable",
    )
    p.add_argument(
        "--planning",
        action="append",
        default=[],
        metavar="[LABEL=]FILE",
        help="case JSON of a --gtopt-output (no LABEL: the first one; "
        "default: its planning.json)",
    )
    p.add_argument(
        "--block-hour-map",
        action="append",
        default=[],
        metavar="[LABEL=]FILE",
        help="hour -> block table of a --gtopt-output (no LABEL: the first "
        "one; default: the case's simulation.block_hour_map)",
    )
    p.add_argument(
        "--source-weight",
        action="append",
        default=[],
        metavar="LABEL=W",
        help="weight of a source in the combined score (default 1)",
    )
    p.add_argument(
        "--power-mw",
        type=float,
        default=1.0,
        help="battery power of the arbitrage LP [MW] (default: %(default)s)",
    )
    p.add_argument("--durations", default="2,4", help="hours, comma separated")
    p.add_argument("--rte", type=float, default=0.88, help="round-trip efficiency")
    p.add_argument("--cycles", type=float, default=1.0, help="full cycles per day")
    p.add_argument(
        "--solar-hours",
        default="10-16",
        help="solar hours A-B of solar_mean / solar_depression (default: %(default)s)",
    )
    p.add_argument(
        "--night-hours",
        default="20-5",
        help="night hours A-B of night_mean (default: %(default)s)",
    )
    p.add_argument("--zero-price", type=float, default=1.0, help="USD/MWh")
    p.add_argument(
        "--min-kv",
        type=float,
        default=0.0,
        help="drop buses below this voltage [kV] (default: %(default)s)",
    )
    p.add_argument("--exclude-bus", default=DEFAULT_EXCLUDE, help="regex ('' = none)")
    p.add_argument("--weights", help="JSON object metric -> weight, or a file")
    p.add_argument(
        "--extra-batteries",
        type=Path,
        help="JSON battery_array (committed projects) counted as nearby BESS",
    )
    p.add_argument(
        "--top",
        type=int,
        default=10,
        help="candidates written to candidates.csv (default: %(default)s)",
    )
    p.add_argument(
        "--diversify",
        type=float,
        metavar="CORR",
        help="candidates: skip buses whose intra-day price shape correlates "
        "above CORR with an already picked one (e.g. 0.98)",
    )
    p.add_argument(
        "--annex",
        type=int,
        default=30,
        help="rows of the annex tables (top N ranking, sensitivity) "
        "(default: %(default)s)",
    )
    p.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=1,
        help="parallel arbitrage-LP batches (default: %(default)s)",
    )
    p.add_argument(
        "--no-excel", action="store_true", help="do not write bess_screen.xlsx"
    )
    p.add_argument("-o", "--output", type=Path, required=True, help="output directory")
    p.add_argument(
        "-v", "--verbose", action="count", default=0, help="more logging (repeatable)"
    )
    return p


def build_fetch_parser() -> argparse.ArgumentParser:
    """Argument parser of ``bess-screen fetch-cen``."""
    p = argparse.ArgumentParser(
        prog="gtopt-marginal-units bess-screen fetch-cen",
        description="Download the CEN real 15-min marginal costs per bars "
        "(Plabacom balances) and store hourly parquet files.",
    )
    p.add_argument("--months", required=True, help="YYMM list, e.g. 2509,2510")
    p.add_argument("-o", "--output", type=Path, required=True)
    return p


def _weights(text: Optional[str]) -> dict[str, float]:
    if not text:
        return dict(DEFAULT_WEIGHTS)
    path = Path(text)
    raw = json.loads(path.read_text(encoding="utf-8") if path.is_file() else text)
    if not isinstance(raw, dict) or not raw:
        raise ValueError("--weights must be a non-empty JSON object")
    return {str(k): float(v) for k, v in raw.items()}


def config_from_args(args: argparse.Namespace) -> tuple[list[Source], ScreenConfig]:
    """Sources and configuration from parsed arguments."""
    sources = [_labelled(t, "gtopt") for t in args.gtopt_output]
    sources += [_labelled(t, "hourly") for t in args.hourly_prices]
    sources += [_labelled(t, "cen") for t in args.cen_cmg]
    if not sources:
        raise ValueError(
            "give at least one --gtopt-output, --hourly-prices or --cen-cmg"
        )
    labels = [s.label for s in sources]
    if len(set(labels)) != len(labels):
        raise ValueError(f"duplicate source labels: {labels}")
    gtopt_sources = {s.label: s for s in sources if s.kind == "gtopt"}
    for attr, items in (("planning", args.planning), ("hour_map", args.block_hour_map)):
        for item in items:
            label, _, path = item.rpartition("=")
            target = (
                gtopt_sources.get(label)
                if label
                else next(iter(gtopt_sources.values()), None)
            )
            if target is None:
                raise ValueError(f"{item!r}: no matching --gtopt-output")
            setattr(target, attr, Path(path))
    for item in args.source_weight:
        label, w = item.split("=", 1)
        match = [s for s in sources if s.label == label]
        if not match:
            raise ValueError(f"--source-weight: unknown source {label!r}")
        match[0].weight = float(w)
    extra: list[dict[str, Any]] = []
    if args.extra_batteries:
        raw = json.loads(args.extra_batteries.read_text(encoding="utf-8"))
        if isinstance(raw, dict):
            raw = raw.get("system", raw).get("battery_array", [])
        extra = list(raw)
    spec = BessSpec(
        power_mw=args.power_mw,
        durations_h=tuple(float(x) for x in args.durations.split(",") if x.strip()),
        rte=args.rte,
        cycles=args.cycles,
    )
    hours = HourSets(
        solar=parse_hours(args.solar_hours),
        night=parse_hours(args.night_hours),
        zero_price=args.zero_price,
    )
    cfg = ScreenConfig(
        spec=spec,
        hours=hours,
        weights=_weights(args.weights),
        min_kv=args.min_kv,
        top=args.top,
        annex=args.annex,
        exclude=args.exclude_bus or None,
        extra_batteries=list(extra),
        jobs=args.jobs,
        diversify=args.diversify,
    )
    return sources, cfg


def main(argv: Optional[list[str]] = None) -> int:
    """Entry point of ``gtopt-marginal-units bess-screen``."""
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "fetch-cen":
        fargs = parse_args_checked(build_fetch_parser(), argv[1:])
        logging.basicConfig(level=logging.INFO, format="%(message)s")
        months = [m.strip() for m in fargs.months.split(",") if m.strip()]
        for msg in _bess_cen.fetch_months(months, fargs.output):
            print(msg)
        return 0
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.DEBUG
        if args.verbose > 1
        else logging.INFO
        if args.verbose
        else logging.WARNING,
        format="%(levelname)s %(message)s",
    )
    try:
        sources, cfg = config_from_args(args)
        out = screen(sources, cfg)
    except (ValueError, FileNotFoundError) as exc:
        _LOG.error("%s", exc)
        return 2
    for path in write_outputs(out, args.output, excel=not args.no_excel):
        _LOG.info("wrote %s", path)
    print(_md_table(ranking_view(out, cfg.top)))
    return 0
