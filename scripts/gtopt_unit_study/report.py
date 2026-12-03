# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Excel workbook, markdown report and charts of a unit study."""

from __future__ import annotations

import logging
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pandas as pd

from .convergence import RunSummary, comparison_frame, history_frame
from .impact import SystemImpact
from .stats import UnitStats

logger = logging.getLogger(__name__)


@dataclass
class StudyResult:
    """Everything a report needs."""

    stats: UnitStats
    economics: pd.DataFrame
    runs: list[RunSummary] = field(default_factory=list)
    impact: SystemImpact | None = None
    spec: dict[str, Any] = field(default_factory=dict)
    notes: list[str] = field(default_factory=list)
    compare: pd.DataFrame | None = None


# ── Excel ──────────────────────────────────────────────────────────────


def write_excel(result: StudyResult, path: str | Path) -> Path:
    """One sheet per table."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    st = result.stats
    sheets: dict[str, pd.DataFrame] = {
        "total": st.total,
        "by_year": st.by_year,
        "by_month": st.by_month,
        "by_year_month": st.by_year_month,
        "by_block": st.by_block,
        "economics": result.economics,
    }
    if result.runs:
        sheets["convergence"] = comparison_frame(result.runs)
        sheets["convergence_history"] = history_frame(result.runs)
    if result.compare is not None:
        sheets["policy_comparison"] = result.compare
    if result.impact is not None:
        sheets["impact_cost"] = result.impact.cost
        sheets["impact_lmp"] = result.impact.lmp
        sheets["impact_dispatch"] = result.impact.dispatch
    if st.duals:
        sheets["duals"] = pd.DataFrame(
            {"stream": list(st.duals), "value": list(st.duals.values())}
        )
    if result.spec:
        sheets["unit"] = pd.DataFrame(
            {
                "field": list(result.spec),
                "value": [str(v) for v in result.spec.values()],
            }
        )
    with pd.ExcelWriter(path, engine="openpyxl") as xw:
        for name, df in sheets.items():
            df.to_excel(xw, sheet_name=name[:31], index=False)
    return path


# ── markdown ───────────────────────────────────────────────────────────


def _fmt(v: Any) -> str:
    if v is None:
        return ""
    if isinstance(v, bool):
        return str(v)
    if isinstance(v, (int,)) and not isinstance(v, bool):
        return str(v)
    if isinstance(v, float):
        if math.isnan(v):
            return ""
        a = abs(v)
        if v.is_integer() and a < 1e6:
            return str(int(v))
        if a != 0 and (a >= 1e6 or a < 1e-3):
            return f"{v:.3e}"
        return f"{v:,.3f}" if a < 100 else f"{v:,.0f}"
    return str(v)


def md_table(df: pd.DataFrame, cols: list[str] | None = None) -> str:
    """A GitHub-flavoured markdown table (no external dependency)."""
    cols = [c for c in (cols or list(df.columns)) if c in df.columns]
    lines = ["| " + " | ".join(cols) + " |", "|" + "---|" * len(cols)]
    for _, row in df[cols].iterrows():
        lines.append("| " + " | ".join(_fmt(row[c]) for c in cols) + " |")
    return "\n".join(lines)


_SUMMARY_COLS = [
    "statistic",
    "scenario",
    "hydrology",
    "generation_gwh",
    "capacity_factor",
    "bus_avg_lmp",
    "capture_price",
    "capture_ratio",
    "revenue",
    "revenue_disc",
    "margin",
]
_STORAGE_COLS = ["charge_gwh", "charge_price", "spread", "cycles"]
_RENEW_COLS = ["curtailment_gwh", "curtailment_share"]


def _summary_cols(stats: UnitStats) -> list[str]:
    extra = _STORAGE_COLS if stats.unit.is_storage else _RENEW_COLS
    return _SUMMARY_COLS + extra


def write_markdown(
    result: StudyResult, path: str | Path, charts: dict[str, str] | None = None
) -> Path:
    """Short markdown report (tables + chart links)."""
    path = Path(path)
    st = result.stats
    u = st.unit
    out: list[str] = [f"# New unit study: {u.name}", ""]
    energy = f", {u.energy:g} MWh" if u.energy else ""
    out += [
        f"- Unit: **{u.name}** ({u.kind}), {u.capacity:g} MW{energy}, bus uid "
        f"{u.bus_uid}",
    ]
    for key in ("profile_source", "bus_name"):
        if key in result.spec:
            out.append(f"- {key.replace('_', ' ')}: {result.spec[key]}")
    out += ["", "## Unit statistics (whole horizon)", ""]
    out += [md_table(st.total, _summary_cols(st)), ""]
    means = st.by_year[st.by_year["statistic"].isin(["mean", "P10", "P90"])]
    out += ["## By year (mean, P10, P90 across hydrologies)", ""]
    out += [md_table(means, ["year", *_summary_cols(st)]), ""]
    out += ["## Economics", ""]
    out += [
        md_table(
            result.economics,
            [
                "scenario",
                "hydrology",
                "capex",
                "annual_cost",
                "annual_margin",
                "cost_recovery",
                "npv",
                "irr",
                "lcoe",
                "payback_years",
            ],
        ),
        "",
    ]
    if result.runs:
        out += ["## SDDP convergence", ""]
        out += [
            md_table(
                comparison_frame(result.runs),
                [
                    "label",
                    "iterations",
                    "first_within_tol",
                    "lower_bound",
                    "upper_bound",
                    "gap",
                    "min_gap",
                    "corrected_gap",
                    "negative_gap",
                    "elapsed_s",
                    "wall_s",
                ],
            ),
            "",
        ]
    if result.compare is not None:
        out += ["### The unit under each run's policy (whole-horizon mean)", ""]
        out += [md_table(result.compare), ""]
    if result.impact is not None:
        imp = result.impact
        out += ["## System impact", "", md_table(imp.cost), ""]
        lm = imp.lmp[imp.lmp["scenario"] == "mean"]
        out += ["### Average LMP at the bus and its neighbours", ""]
        out += [md_table(lm, ["bus", "lmp_base", "lmp_new", "delta", "delta_pct"]), ""]
        out += ["### Displaced dispatch by technology (expected GWh)", ""]
        out += [md_table(imp.dispatch), ""]
    if st.duals:
        out += ["## Other duals", ""]
        out += [f"- {k}: {_fmt(v)}" for k, v in st.duals.items()] + [""]
    if charts:
        out += ["## Charts", ""]
        out += [f"![{k}]({v})" for k, v in charts.items()] + [""]
    if result.notes:
        out += ["## Notes", ""] + [f"- {n}" for n in result.notes] + [""]
    path.write_text("\n".join(out), encoding="utf-8")
    return path


# ── charts ─────────────────────────────────────────────────────────────


def write_charts(result: StudyResult, out_dir: str | Path) -> dict[str, str]:
    """PNG charts (needs matplotlib; returns ``{}`` without it)."""
    try:
        import matplotlib  # pylint: disable=import-outside-toplevel

        matplotlib.use("Agg")
        import matplotlib.pyplot as plt  # pylint: disable=import-outside-toplevel
    except ImportError:
        logger.warning("matplotlib not installed: no charts")
        return {}
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    charts: dict[str, str] = {}
    st = result.stats

    ym = st.by_year_month
    mean = ym[ym["statistic"] == "mean"].sort_values(["year", "month"])
    p10 = ym[ym["statistic"] == "P10"].sort_values(["year", "month"])
    p90 = ym[ym["statistic"] == "P90"].sort_values(["year", "month"])
    if not mean.empty:
        x = range(len(mean))
        labels = [f"{int(y)}-{int(m):02d}" for y, m in zip(mean["year"], mean["month"])]
        fig, ax = plt.subplots(2, 1, figsize=(10, 6), sharex=True)
        ax[0].plot(x, mean["generation_gwh"], label="mean")
        ax[0].fill_between(
            x, p10["generation_gwh"], p90["generation_gwh"], alpha=0.25, label="P10-P90"
        )
        ax[0].set_ylabel("generation [GWh]")
        ax[0].legend()
        ax[1].plot(x, mean["capture_price"], label="capture price")
        ax[1].plot(x, mean["bus_avg_lmp"], label="bus average LMP", linestyle="--")
        ax[1].set_ylabel("price [$/MWh]")
        ax[1].legend()
        step = max(1, len(labels) // 12)
        ax[1].set_xticks(list(x)[::step], labels[::step], rotation=45)
        fig.suptitle(f"{st.unit.name}: monthly generation and prices")
        fig.tight_layout()
        fig.savefig(out_dir / "monthly.png", dpi=110)
        plt.close(fig)
        charts["monthly"] = "monthly.png"

    by = st.by_year[st.by_year["statistic"] == "scenario"]
    if not by.empty:
        piv = by.pivot_table(index="year", columns="hydrology", values="revenue")
        fig, ax = plt.subplots(figsize=(8, 4))
        piv.plot.bar(ax=ax)
        ax.set_ylabel("revenue (undiscounted)")
        ax.set_title(f"{st.unit.name}: revenue by year and hydrology")
        fig.tight_layout()
        fig.savefig(out_dir / "revenue_by_year.png", dpi=110)
        plt.close(fig)
        charts["revenue_by_year"] = "revenue_by_year.png"

    if result.impact is not None and not result.impact.dispatch.empty:
        d = result.impact.dispatch
        fig, ax = plt.subplots(figsize=(8, 4))
        ax.barh(d["technology"], d["delta_gwh"])
        ax.set_xlabel("expected generation change [GWh]")
        ax.set_title("Displaced dispatch by technology")
        fig.tight_layout()
        fig.savefig(out_dir / "displaced.png", dpi=110)
        plt.close(fig)
        charts["displaced"] = "displaced.png"

    hist = history_frame(result.runs) if result.runs else pd.DataFrame()
    if not hist.empty:
        fig, ax = plt.subplots(figsize=(8, 4))
        for label, sub in hist.groupby("run"):
            ax.plot(sub["iteration"], sub["lower_bound"], label=f"{label} LB")
            ax.plot(sub["iteration"], sub["upper_bound"], "--", label=f"{label} UB")
        ax.set_xlabel("iteration")
        ax.set_ylabel("expected cost")
        ax.legend(fontsize=8)
        ax.set_title("SDDP bounds")
        fig.tight_layout()
        fig.savefig(out_dir / "convergence.png", dpi=110)
        plt.close(fig)
        charts["convergence"] = "convergence.png"
    return charts


def write_report(result: StudyResult, out_dir: str | Path) -> dict[str, Path]:
    """Workbook + charts + markdown into ``out_dir``."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    xlsx = write_excel(result, out_dir / "unit_study.xlsx")
    charts = write_charts(result, out_dir)
    md = write_markdown(result, out_dir / "unit_study.md", charts)
    return {"xlsx": xlsx, "markdown": md}
