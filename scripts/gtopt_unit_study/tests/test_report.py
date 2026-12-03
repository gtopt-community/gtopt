# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Rendering tests of ``gtopt_unit_study.report`` on hand-built tables.

The report is checked by content: the markdown sections, the table rows
and formatted values, the workbook sheets and the chart files.
"""

from __future__ import annotations

from pathlib import Path

import pandas as pd
import pytest

from gtopt_unit_study.convergence import RunSummary
from gtopt_unit_study.impact import SystemImpact
from gtopt_unit_study.report import (
    StudyResult,
    write_charts,
    write_excel,
    write_markdown,
    write_report,
)
from gtopt_unit_study.stats import UnitStats, UnitView

_HYDS = (1, 2)


def _row(stat: str, hyd: int | str, rev: float, **extra: float) -> dict:
    return {
        "statistic": stat,
        "scenario": hyd if stat == "scenario" else stat,
        "hydrology": hyd,
        "generation_gwh": 12.5,
        "capacity_factor": 0.25,
        "bus_avg_lmp": 41.0,
        "capture_price": 47.5,
        "capture_ratio": 1.159,
        "revenue": rev,
        "revenue_disc": rev * 0.9,
        "margin": rev * 0.5,
        "curtailment_gwh": 0.75,
        "curtailment_share": 0.0571,
        "charge_gwh": 3.25,
        "charge_price": 20.0,
        "spread": 27.5,
        "cycles": 180.0,
        **extra,
    }


def _stats(storage: bool, with_data: bool = True) -> UnitStats:
    unit = UnitView(
        name="NEW_BESS" if storage else "NEW_PV",
        kind="battery" if storage else "solar",
        bus_uid=7,
        capacity=50.0,
        gen_uid=101,
        dem_uid=201 if storage else None,
        energy=200.0 if storage else None,
    )
    total = pd.DataFrame([_row("mean", "mean", 1_234_567.0), _row("P10", "P10", 900.0)])
    if with_data:
        by_year = pd.DataFrame(
            [
                _row(s, h, 1000.0 * y + h, year=y)
                for y in (2027, 2028)
                for s, h in [("scenario", 1), ("scenario", 2), ("mean", 0)]
            ]
        )
        by_year_month = pd.DataFrame(
            [
                _row(s, s, 10.0 * m, year=2027, month=m)
                for m in (1, 2, 3)
                for s in ("mean", "P10", "P90")
            ]
        )
    else:
        by_year = pd.DataFrame([_row("mean", "mean", 5.0, year=2027)])
        by_year_month = pd.DataFrame(columns=["statistic", "year", "month"])
    return UnitStats(
        unit=unit,
        blocks=pd.DataFrame(),
        total=total,
        by_year=by_year,
        by_month=pd.DataFrame({"month": [1], "generation_gwh": [1.0]}),
        by_year_month=by_year_month,
        by_block=pd.DataFrame({"block": [1], "generation_gwh": [1.0]}),
        duals={"reserve_up": 3.5, "emission": 2.5e-5} if storage else {},
    )


def _economics() -> pd.DataFrame:
    return pd.DataFrame(
        [
            {
                "scenario": "mean",
                "hydrology": "mean",
                "capex": 60_000_000.0,
                "annual_cost": 6_500_000.0,
                "annual_margin": 7_000_000.0,
                "cost_recovery": 1.077,
                "npv": 2_500_000.0,
                "irr": 0.0815,
                "lcoe": 55.25,
                "payback_years": 9.0,
                "ignored_column": "not shown",
            }
        ]
    )


def _runs() -> list[RunSummary]:
    hist = [
        {"lower_bound": 90.0, "upper_bound": 110.0, "gap": 0.2, "iteration_s": 1.0},
        {"lower_bound": 99.0, "upper_bound": 101.0, "gap": 0.02, "iteration_s": 1.0},
    ]
    return [
        RunSummary(
            label="cold",
            iterations=2,
            lower_bound=99.0,
            upper_bound=101.0,
            gap=0.02,
            converged=True,
            elapsed_s=2.0,
            history=hist,
        ),
        RunSummary(label="hot", iterations=1, history=hist[1:]),
    ]


def _impact(empty_dispatch: bool = False) -> SystemImpact:
    lmp = pd.DataFrame(
        [
            {"scenario": "mean", "bus": "b7", "lmp_base": 50.0, "lmp_new": 45.0,
             "delta": -5.0, "delta_pct": -0.1},
            {"scenario": 1, "bus": "b7", "lmp_base": 51.0, "lmp_new": 44.0,
             "delta": -7.0, "delta_pct": -0.137},
        ]
    )  # fmt: skip
    dispatch = pd.DataFrame({"technology": ["gas", "coal"], "delta_gwh": [-8.5, -2.25]})
    if empty_dispatch:
        dispatch = dispatch.iloc[0:0]
    cost = pd.DataFrame({"run": ["cold"], "delta_cost": [-1.5e6]})
    return SystemImpact(cost=cost, lmp=lmp, dispatch=dispatch)


def _full(storage: bool = True) -> StudyResult:
    return StudyResult(
        stats=_stats(storage),
        economics=_economics(),
        runs=_runs(),
        impact=_impact(),
        spec={"profile_source": "explorador", "bus_name": "Quillota 220"},
        notes=["first note", "second note"],
        compare=pd.DataFrame({"run": ["hot", "cold"], "revenue_ratio": [1.0, 0.95]}),
    )


def _section(md: str, title: str) -> str:
    """The body of one ``## title`` section (up to the next ``## ``)."""
    start = md.index(title)
    nxt = md.find("\n## ", start + len(title))
    return md[start : nxt if nxt >= 0 else len(md)]


def test_markdown_full_storage(tmp_path: Path) -> None:
    md_path = write_markdown(
        _full(storage=True), tmp_path / "r.md", {"monthly": "monthly.png"}
    )
    md = md_path.read_text(encoding="utf-8")
    lines = md.splitlines()

    assert lines[0] == "# New unit study: NEW_BESS"
    assert "- Unit: **NEW_BESS** (battery), 50 MW, 200 MWh, bus uid 7" in lines
    assert "- profile source: explorador" in lines
    assert "- bus name: Quillota 220" in lines

    # whole-horizon table: storage columns, not the renewable ones
    total = _section(md, "## Unit statistics (whole horizon)")
    header = total.splitlines()[2]
    assert header.endswith("| margin | charge_gwh | charge_price | spread | cycles |")
    assert "curtailment" not in total
    assert "| mean | mean | mean | 12.500 | 0.250 | 41 | 47.500 | 1.159 |" in total
    assert "1.235e+06" in total  # revenue >= 1e6 in scientific notation
    assert "| 180 |" in total  # integral float printed as an int

    # by-year keeps mean (and P10/P90) rows only, never the scenario rows
    by_year = _section(md, "## By year")
    rows = [r for r in by_year.splitlines() if r.startswith("| 202")]
    assert len(rows) == 2 and all("| mean |" in r for r in rows)

    econ = _section(md, "## Economics")
    assert "| scenario | hydrology | capex | annual_cost |" in econ
    assert "ignored_column" not in econ and "not shown" not in econ
    assert "6.000e+07" in econ and "0.082" in econ and "55.250" in econ

    conv = _section(md, "## SDDP convergence")
    assert "| label | iterations | first_within_tol |" in conv
    assert "| cold | 2 |" in conv and "| hot | 1 |" in conv
    assert "### The unit under each run's policy" in conv
    assert "| hot | 1 |" in conv and "| cold | 0.950 |" in conv

    impact = _section(md, "## System impact")
    assert "-1.500e+06" in impact
    assert "| b7 | 50 | 45 | -5 | -0.100 |" in impact
    assert "-0.137" not in impact  # only the scenario == "mean" LMP rows
    assert "| gas | -8.500 |" in impact and "| coal | -2.250 |" in impact

    assert "- reserve_up: 3.500" in _section(md, "## Other duals")
    assert "- emission: 2.500e-05" in md
    assert "![monthly](monthly.png)" in _section(md, "## Charts")
    assert _section(md, "## Notes").splitlines()[2:4] == [
        "- first note",
        "- second note",
    ]


def test_markdown_minimal_renewable(tmp_path: Path) -> None:
    res = StudyResult(stats=_stats(storage=False), economics=_economics())
    md = write_markdown(res, tmp_path / "r.md").read_text(encoding="utf-8")

    assert "- Unit: **NEW_PV** (solar), 50 MW, bus uid 7" in md
    assert "MWh" not in md.splitlines()[2]
    assert "profile source" not in md and "bus name" not in md
    header = _section(md, "## Unit statistics").splitlines()[2]
    assert header.endswith("| margin | curtailment_gwh | curtailment_share |")
    assert "| 0.057 |" in md  # curtailment share
    for absent in (
        "## SDDP convergence",
        "### The unit under each run's policy",
        "## System impact",
        "## Other duals",
        "## Charts",
        "## Notes",
    ):
        assert absent not in md


def test_excel_sheets(tmp_path: Path) -> None:
    full = write_excel(_full(), tmp_path / "sub" / "full.xlsx")
    sheets = pd.read_excel(full, sheet_name=None)
    assert list(sheets) == [
        "total",
        "by_year",
        "by_month",
        "by_year_month",
        "by_block",
        "economics",
        "convergence",
        "convergence_history",
        "policy_comparison",
        "impact_cost",
        "impact_lmp",
        "impact_dispatch",
        "duals",
        "unit",
    ]
    assert sheets["duals"].set_index("stream")["value"].to_dict() == {
        "reserve_up": 3.5,
        "emission": 2.5e-5,
    }
    unit = sheets["unit"].set_index("field")["value"].to_dict()
    assert unit == {"profile_source": "explorador", "bus_name": "Quillota 220"}
    hist = sheets["convergence_history"]
    assert hist["run"].tolist() == ["cold", "cold", "hot"]
    assert hist["iteration"].tolist() == [1, 2, 1]

    mini = StudyResult(stats=_stats(storage=False), economics=_economics())
    names = list(pd.read_excel(write_excel(mini, tmp_path / "m.xlsx"), None))
    assert names == [
        "total",
        "by_year",
        "by_month",
        "by_year_month",
        "by_block",
        "economics",
    ]


def test_charts_all_and_none(tmp_path: Path) -> None:
    pytest.importorskip("matplotlib")
    charts = write_charts(_full(), tmp_path / "all")
    assert charts == {
        "monthly": "monthly.png",
        "revenue_by_year": "revenue_by_year.png",
        "displaced": "displaced.png",
        "convergence": "convergence.png",
    }
    for name in charts.values():
        png = (tmp_path / "all" / name).read_bytes()
        assert png[:8] == b"\x89PNG\r\n\x1a\n" and len(png) > 1000

    bare = StudyResult(
        stats=_stats(storage=False, with_data=False),
        economics=_economics(),
        impact=_impact(empty_dispatch=True),
    )
    assert not write_charts(bare, tmp_path / "none")
    assert not list((tmp_path / "none").iterdir())


def test_write_report_links_charts(tmp_path: Path) -> None:
    pytest.importorskip("matplotlib")
    out = write_report(_full(), tmp_path / "rep")
    assert out == {
        "xlsx": tmp_path / "rep" / "unit_study.xlsx",
        "markdown": tmp_path / "rep" / "unit_study.md",
    }
    md = out["markdown"].read_text(encoding="utf-8")
    for name in ("monthly", "revenue_by_year", "displaced", "convergence"):
        assert f"![{name}]({name}.png)" in md
        assert (tmp_path / "rep" / f"{name}.png").is_file()
