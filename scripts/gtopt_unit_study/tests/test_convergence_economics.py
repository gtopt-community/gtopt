# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Convergence summary, economics and system-impact tables."""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pytest

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.derive_case import UnitSpec, derive_case
from gtopt_unit_study.convergence import (
    comparison_frame,
    history_frame,
    read_run,
    summarize_status,
)
from gtopt_unit_study.economics import Economics, annual_margins, economics_table
from gtopt_unit_study.impact import gen_types, neighbours, system_impact
from gtopt_unit_study.stats import compute_unit_stats

from .conftest import planning, status, write_run


def test_summarize_status() -> None:
    run = summarize_status(status([90.0, 99.95], [110.0, 100.0]), "x", tol=1e-3)
    assert run.iterations == 2 and run.first_within_tol == 2
    assert run.lower_bound == pytest.approx(99.95) and not run.negative_gap
    assert run.iteration_s == pytest.approx(1.0)
    neg = summarize_status(status([90.0, 120.0], [110.0, 100.0], boundary=True), "h")
    assert neg.negative_gap and neg.min_gap == pytest.approx(-0.2)
    assert neg.corrected_gap == pytest.approx(0.001)
    empty = summarize_status({"status": "x", "lower_bound": 1, "gap": "?"}, "e")
    assert empty.iterations == 0 and empty.lower_bound == 1 and np.isnan(empty.gap)
    row = run.row()
    assert "history" not in row and row["label"] == "x"


def test_summarize_status_lower_bound_raw() -> None:
    """``lower_bound_raw`` (#947) is read; older status files give NaN."""
    st = status([90.0, 99.95], [110.0, 100.0])
    assert np.isnan(summarize_status(st, "old").lower_bound_raw)
    st["history"][-1]["lower_bound_raw"] = -5.0
    st["lower_bound_raw"] = -5.0
    run = summarize_status(st, "new")
    assert run.lower_bound_raw == pytest.approx(-5.0)
    frame = history_frame([run])
    assert "lower_bound_raw" in frame.columns
    assert frame["lower_bound_raw"].iloc[-1] == pytest.approx(-5.0)


def test_read_run_and_frames(tmp_path: Path) -> None:
    missing = read_run(tmp_path, "m")
    assert missing.status == "missing"
    (tmp_path / "solver_status.json").write_text(
        json.dumps(status([1.0, 2.0], [3.0, 2.0]))
    )
    run = read_run(tmp_path, "r")
    hist = history_frame([run, missing])
    assert len(hist) == 2 and hist["run"].unique().tolist() == ["r"]
    assert comparison_frame([run])["iterations"].tolist() == [2]


def test_read_run_unreadable_status(tmp_path: Path) -> None:
    (tmp_path / "solver_status.json").write_text("{ half-written")
    assert read_run(tmp_path, "u").status == "unreadable"


@pytest.fixture
def solved(base_case: Path, tmp_path: Path):
    info = derive_case(
        base_case,
        UnitSpec(kind="solar", bus="b2", capacity=100, capex=1000.0, fixed_om=10.0),
        tmp_path / "d",
    )
    plan = json.loads(info.json_path.read_text(encoding="utf-8"))
    base = write_run(tmp_path / "base", planning(), {1: [50.0] * 4})
    new = write_run(
        tmp_path / "new",
        plan,
        {1: [50.0, 10.0, 30.0, 0.0], 3: [0.0, 40.0, 20.0, 80.0]},
        lmp_shift=-5.0,
    )
    case = GtoptCase.load(info.json_path)
    return case, base, new


def test_economics(solved) -> None:
    case, _, new = solved
    st = compute_unit_stats(case, new, "NEW_SOLAR_b2_100MW")
    am = annual_margins(st)
    assert set(am["year"]) == {1, 2}
    econ = Economics(capex=1000.0, fixed_om=10.0, life=2, wacc=0.0)
    assert econ.annual_cost(100, None) == pytest.approx(100 * 1000 / 2 + 1000)
    tab = economics_table(st, econ)
    assert tab["scenario"].tolist()[-1] == "mean"
    mean = tab.iloc[-1]
    assert mean["capex"] == pytest.approx(100000.0)
    assert mean["cost_recovery"] == pytest.approx(mean["annual_margin"] / 51000.0)
    assert mean["lcoe"] == pytest.approx(51000.0 / mean["annual_energy_mwh"])
    assert np.isfinite(mean["npv"])
    free = economics_table(st, Economics())
    assert np.isnan(free["cost_recovery"]).all()
    bess = Economics(capex=10, energy_capex=2, fixed_om=1, life=10, wacc=0.05)
    assert bess.total_capex(5, 20) == pytest.approx(90.0)


def test_system_impact(solved) -> None:
    case, base, new = solved
    b = read_run(base, "base")
    n = read_run(new, "hot")
    imp = system_impact(case, base, new, 2, b, [n])
    assert imp.cost["run"].tolist() == ["hot", "hot"]
    mean = imp.lmp[imp.lmp["scenario"] == "mean"].set_index("bus")
    assert mean.loc["b2", "delta"] == pytest.approx(-5.0)
    assert set(mean.index) == {"b1", "b2"}
    disp = imp.dispatch.set_index("technology")
    # coal: 50 MW all blocks -> new profile, both scenarios equal
    assert disp.loc["thermal", "delta_gwh"] == pytest.approx(
        (50 * 10 + 10 * 14 + 30 * 10 + 0 * 14 - 50 * 48) / 1e3
    )
    assert disp.loc["solar", "gwh_new"] == pytest.approx(1.88)


def test_neighbours_and_types() -> None:
    plan = planning()
    plan["system"]["line_array"] += [
        {"uid": 2, "bus_a": 2, "bus_b": 2},
        {"uid": 3, "bus_a": 2, "bus_b": "nowhere"},
    ]
    assert neighbours(plan, 2) == [1]
    assert neighbours(plan, 1) == [2]
    plan["system"]["generator_array"].append({"uid": 9, "name": "bat_gen"})
    types = gen_types(plan, {"bat"})
    assert types[9] == "storage" and types[1] == "thermal"
