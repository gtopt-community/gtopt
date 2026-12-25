# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Expected nodal marginal cost: hand-made outputs and a solved oracle case."""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from gtopt_node_price.expected_cmg import CaseTime, expected_nodal_cmg, load_case
from gtopt_node_price.main import main
from gtopt_node_price.tests.oracle import write_oracle_case, write_long

#: 2 stages x 2 blocks, 2 scenarios (p = 0.25 / 0.75), 2 buses.
PLANNING: dict[str, Any] = {
    "options": {"output_directory": "out"},
    "simulation": {
        "block_array": [
            {"uid": 1, "duration": 10.0},
            {"uid": 2, "duration": 30.0},
            {"uid": 3, "duration": 20.0},
            {"uid": 4, "duration": 20.0},
        ],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 2, "month": "november"},
            {"uid": 2, "first_block": 2, "count_block": 2},
        ],
        "scenario_array": [
            {"uid": 1, "probability_factor": 1.0},
            {"uid": 2, "probability_factor": 3.0},
        ],
    },
    "system": {
        "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
        "demand_array": [
            {"uid": 1, "name": "d1", "bus": "b1"},
            {"uid": 2, "name": "d2", "bus": 2},
            {"uid": 3, "name": "d3", "bus": "b1"},
            {"uid": 4, "name": "ghost", "bus": "nowhere"},
        ],
    },
}


def _lambda(scenario: int, block: int, bus: int) -> float:
    return 10.0 * scenario + block + 100.0 * (bus - 1)


@pytest.fixture()
def handmade(tmp_path: Path) -> Path:
    case = tmp_path / "case"
    out = case / "out"
    duals, loads, fails = [], [], []
    for s in (1, 2):
        for st, blocks in ((1, (1, 2)), (2, (3, 4))):
            for b in blocks:
                for bus in (1, 2):
                    duals.append((s, st, b, bus, _lambda(s, b, bus)))
                for dem in (1, 2, 3, 4):
                    loads.append((s, st, b, dem, float(dem * s)))
                fails.append((s, st, b, 2, 1.0))
    write_long(out / "Bus" / "balance_dual.parquet", duals)
    write_long(out / "Demand" / "load_sol.parquet", loads)
    write_long(out / "Demand" / "fail_sol.parquet", fails)
    (case / "planning.json").write_text(json.dumps(PLANNING))
    return case


def test_case_time() -> None:
    time = CaseTime.from_planning(PLANNING)
    assert time.block_stage == {1: 1, 2: 1, 3: 2, 4: 2}
    assert time.probability == {1: 0.25, 2: 0.75}
    assert time.stage_month == {1: 11, 2: None}
    assert time.calendar(None) == {1: (None, 11), 2: (None, None)}
    assert time.calendar((2026, 12)) == {1: (2026, 12), 2: (2027, 1)}
    default = CaseTime.from_planning({"simulation": {"block_array": [{"duration": 5}]}})
    assert default.block_stage == {1: 1} and default.probability == {1: 1.0}
    numeric = CaseTime.from_planning(
        {
            "simulation": {
                "block_array": [{"uid": 1}],
                "stage_array": [{"uid": 1, "month": 3}],
            }
        }
    )
    assert numeric.stage_month == {1: 3}
    with pytest.raises(ValueError):
        CaseTime.from_planning(
            {"simulation": {"scenario_array": [{"probability_factor": 0}]}}
        )


def test_block_level(handmade: Path) -> None:
    planning, results = load_case(handmade / "planning.json")
    assert results == handmade / "out"
    rows = expected_nodal_cmg(planning, results).to_pylist()
    assert len(rows) == 8
    row = next(
        r for r in rows if r["stage"] == 1 and r["block"] == 2 and r["bus"] == "b1"
    )
    # lambda = 12 (s1) / 22 (s2) with p = 0.25 / 0.75
    assert row["cmg_mean"] == pytest.approx(0.25 * 12 + 0.75 * 22)
    assert row["cmg_std"] == pytest.approx(math.sqrt(0.25 * 7.5**2 + 0.75 * 2.5**2))
    # b1 serves demands 1 and 3: (1 + 3) * s MW over 30 h
    assert row["energy_mwh"] == pytest.approx((0.25 * 4 + 0.75 * 8) * 30)
    assert row["fail_mwh"] == 0.0
    assert row["block_hours"] == 30.0 and row["month"] == 11 and row["year"] is None
    b2 = next(
        r for r in rows if r["stage"] == 2 and r["block"] == 3 and r["bus"] == "b2"
    )
    assert b2["fail_mwh"] == pytest.approx(20.0)
    assert b2["energy_mwh"] == pytest.approx((0.25 * 2 + 0.75 * 4) * 20)


RISK = (
    "scene,phase,scenario,probability,cost,eta,excess,dual,"
    "risk_probability,risk_factor,alpha,weight\n"
)


def test_cvar_duals_become_physical_prices(handmade: Path) -> None:
    """[regresión] The risk-weighted duals of a CVaR run were averaged as if
    they were prices.

    Block 1, bus 1: duals 11 and 21 USD/MWh with pi / p = 0.5 / 0.25 = 2 and
    0.5 / 0.75 = 2/3, so the prices are 5.5 and 31.5 and their mean is
    0.25 x 5.5 + 0.75 x 31.5 = 25 USD/MWh (18.5 for the raw duals).
    """
    planning, out = load_case(handmade / "planning.json")
    risk = out / "risk_measure.csv"
    risk.write_text(
        RISK + f"0,0,1,0.25,1,1,0,0.25,0.5,2,0.5,0.5\n"
        f"0,0,2,0.75,1,1,0,0,0.5,{2 / 3},0.5,0.5\n",
        encoding="utf-8",
    )
    row = expected_nodal_cmg(planning, out).to_pylist()[0]
    assert row["cmg_mean"] == pytest.approx(25.0)
    # sqrt(0.25 x 19.5^2 + 0.75 x 6.5^2)
    assert row["cmg_std"] == pytest.approx(math.sqrt(126.75))
    # scenario 1 outside the tail, all the weight on the tail: no price
    risk.write_text(
        RISK + "0,0,1,0.25,1,1,0,0,0,0,0.5,1\n0,0,2,0.75,1,1,0,1,1,1.3333,0.5,1\n",
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match=r"scenarios \[1\] have no weight"):
        expected_nodal_cmg(planning, out)


def test_stage_level(handmade: Path) -> None:
    planning, results = load_case(handmade / "planning.json", handmade / "out")
    rows = expected_nodal_cmg(
        planning, results, level="stage", first_month=(2026, 11)
    ).to_pylist()
    assert len(rows) == 4
    row = next(r for r in rows if r["stage"] == 1 and r["bus"] == "b1")
    s1 = (11 * 10 + 12 * 30) / 40
    s2 = (21 * 10 + 22 * 30) / 40
    assert row["cmg_mean"] == pytest.approx(0.25 * s1 + 0.75 * s2)
    assert row["cmg_std"] == pytest.approx(math.sqrt(0.25 * 0.75) * (s2 - s1))
    assert row["block"] == 0 and row["block_hours"] == 40.0
    assert (row["year"], row["month"]) == (2026, 11)
    last = next(r for r in rows if r["stage"] == 2 and r["bus"] == "b2")
    assert (last["year"], last["month"]) == (2026, 12)


def test_errors(tmp_path: Path, handmade: Path) -> None:
    with pytest.raises(ValueError, match="level"):
        expected_nodal_cmg(PLANNING, handmade / "out", level="hour")
    with pytest.raises(ValueError, match="balance_dual"):
        expected_nodal_cmg(PLANNING, tmp_path)
    planning, _ = load_case(handmade / "planning.json")
    planning["options"] = {}
    path = tmp_path / "p.json"
    path.write_text(json.dumps(planning))
    assert load_case(path)[1] == tmp_path / "output"
    absolute = tmp_path / "abs.json"
    absolute.write_text(
        json.dumps({"options": {"output_directory": str(tmp_path / "x")}})
    )
    assert load_case(absolute)[1] == tmp_path / "x"


def test_without_demand_outputs(tmp_path: Path) -> None:
    out = tmp_path / "out"
    write_long(out / "Bus" / "balance_dual.parquet", [(1, 1, 1, 1, 5.0)])
    planning = {
        "simulation": {"block_array": [{"uid": 1, "duration": 2.0}]},
        "system": {"bus_array": [{"uid": 1}]},
    }
    rows = expected_nodal_cmg(planning, out).to_pylist()
    assert rows == [
        {
            "bus_uid": 1, "bus": "", "stage": 1, "year": None, "month": None,
            "block": 1, "block_hours": 2.0, "cmg_mean": 5.0, "cmg_std": 0.0,
            "energy_mwh": 0.0, "fail_mwh": 0.0,
        }
    ]  # fmt: skip


def test_cli(tmp_path: Path, handmade: Path) -> None:
    out = tmp_path / "t" / "cmg.parquet"
    assert main(["cmg", str(handmade / "planning.json"), "-o", str(out)]) == 0
    assert pq.read_table(out).num_rows == 8
    csv = tmp_path / "cmg.csv"
    args = ["cmg", str(handmade / "planning.json"), "--results", str(handmade / "out")]
    assert (
        main([*args, "--level", "stage", "--first-month", "2026-11", "-o", str(csv)])
        == 0
    )
    assert csv.read_text().count("\n") == 5
    assert main(["cmg", str(tmp_path / "missing.json"), "-o", str(csv)]) == 2
    with pytest.raises(SystemExit):
        main(["cmg", str(csv), "--first-month", "2026-13", "-o", str(csv)])


def test_module_entry(
    monkeypatch: pytest.MonkeyPatch, handmade: Path, tmp_path: Path
) -> None:
    import runpy  # pylint: disable=import-outside-toplevel

    out = tmp_path / "m.parquet"
    monkeypatch.setattr(
        sys, "argv", ["x", "cmg", str(handmade / "planning.json"), "-o", str(out)]
    )
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_node_price", run_name="__main__")
    assert exc.value.code == 0


@pytest.mark.integration
@pytest.mark.parametrize("method", ["monolithic", "sddp"])
def test_oracle_solve(tmp_path: Path, method: str) -> None:
    gtopt = os.environ.get("GTOPT_BIN")
    if not gtopt or not Path(gtopt).exists():
        pytest.skip("GTOPT_BIN not set")
    case = tmp_path / method
    write_oracle_case(case, method)
    proc = subprocess.run(
        [
            "bash",
            "-c",
            'ulimit -c unlimited; exec "$0" oracle.json --solver highs',
            gtopt,
        ],
        cwd=case,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    planning, results = load_case(case / "oracle.json")
    rows = expected_nodal_cmg(planning, results).to_pylist()
    duals = {1: {1: 30.0, 0: 0.0}, 2: {1: 50.0, 0: 30.0}}  # hydrology -> odd/even block
    for row in rows:
        odd = row["block"] % 2
        mean = 0.25 * duals[1][odd] + 0.75 * duals[2][odd]
        std = math.sqrt(0.25 * 0.75) * abs(duals[2][odd] - duals[1][odd])
        assert row["cmg_mean"] == pytest.approx(mean, abs=1e-6), row
        assert row["cmg_std"] == pytest.approx(std, abs=1e-6), row
        load = (50.0 if odd else 10.0) if row["bus"] == "b1" else 20.0
        assert row["energy_mwh"] == pytest.approx(load * row["block_hours"]), row
        assert row["fail_mwh"] == pytest.approx(0.0, abs=1e-9)
    monthly = expected_nodal_cmg(planning, results, level="stage").to_pylist()
    # per hydrology: (10 * odd + 14 * even) / 24, then the expectation
    h1 = (10 * 30.0 + 14 * 0.0) / 24
    h2 = (10 * 50.0 + 14 * 30.0) / 24
    assert monthly[0]["cmg_mean"] == pytest.approx(0.25 * h1 + 0.75 * h2, abs=1e-6)
