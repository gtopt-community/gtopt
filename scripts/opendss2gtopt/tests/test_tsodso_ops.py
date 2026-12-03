# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the paper's operating constraints (tsodso_ops)."""

from __future__ import annotations

import csv
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt import bench_tsodso as bt
from opendss2gtopt import tsodso_ops as ops
from opendss2gtopt.tests.bench_fixture import HOURS
from opendss2gtopt.tests.test_bench_tsodso import (  # pylint: disable=unused-import
    _archive,  # noqa: F401  (the "archive" fixture)
    _data,
)


def _by_name(system: dict[str, Any]) -> dict[str, str]:
    return {u["name"]: u["expression"] for u in system["user_constraint_array"]}


def test_planning_without_ops_is_unchanged() -> None:
    pl = bt.planning(_data(), variant="bes")
    assert "decision_variable_array" not in pl["system"]
    assert "commitment" not in pl["system"]["battery_array"][0]


def test_planning_with_ops_structure() -> None:
    pl = bt.planning(_data(), variant="bes", ops=True)
    s = pl["system"]
    dvs = [d["name"] for d in s["decision_variable_array"]]
    assert dvs == ["frr_b1", "frr_b13", ops.CURT]
    frr = s["decision_variable_array"][0]
    assert frr["cost_type"] == "power"
    assert frr["cost"] == pytest.approx(ops.CHI * 20.0)  # chi x Cg^{s=1}
    ucs = _by_name(s)
    # (4a), (4b): one row each per unit, every block
    assert ucs["frr_le_p_b1"].startswith("decision_variable('frr_b1').value - (")
    assert ucs["frr_head_b13"].endswith("<= 500.000000")
    # (2d): ramp rows skip each stage's first block
    assert ucs["ramp_up_b1_t2"].endswith("for(stage = 2, block in 4..4)")
    assert "generation_prev" in ucs["ramp_dn_b13_t3"]
    # (4c): 3 % of the block load + 5 % of Wf x wind capacity
    load = (100.0 + 4 * 12.0) * bt.growth(1) * HOURS[0][0]
    req = ucs["frr_req_t1_h1"]
    assert f">= {ops.RESERVE_LOAD * load:.6f}" in req
    assert f"{ops.RESERVE_WIND * HOURS[0][1]:.9f} * (" in req
    # (3e): running sum restarts at each stage, cap on its last block
    assert "prev(" not in ucs["curt_t2_h1"]
    assert "prev(decision_variable('curt_acc').value)" in ucs["curt_t2_h2"]
    wf = sum(h[1] for h in HOURS)
    assert ucs["curt_cap_t3"].startswith(
        f"decision_variable('curt_acc').value - {ops.BETA * wf:.9f} * ("
    )
    assert ucs["curt_cap_t3"].endswith("for(stage = 3, block = 6)")
    bat = s["battery_array"][0]
    assert bat["commitment"] is True and bat["exclusive_charge_discharge"] is True


def test_units_without_ramp_rate_get_no_ramp_rows() -> None:
    sim = _sim()
    system = _system(ramp=0.0, wind=60.0)
    n = ops.add_paper_operation(
        system,
        sim,
        ramp={"b1": 0.0},
        pmax={"b1": 100.0},
        cost1={"b1": 20.0},
        wind_factor=[1.0, 1.0],
    )
    names = _by_name(system)
    assert not any(k.startswith("ramp_") for k in names)
    # 2 unit rows + 2 requirement + 2 running-sum + 1 cap rows
    assert n == {"decision_variables": 2, "user_constraints": 2 + 5}


def test_cli_flag(tmp_path: Path, archive: Path) -> None:
    out = tmp_path / "o"
    assert bt.main(["-o", str(out), "--data", str(archive), "--paper-ops"]) == 0
    text = (out / "tsodso_reduced.json").read_text(encoding="utf-8")
    assert "frr_req_t1_h1" in text and "curt_cap_t3" in text


def _system(*, ramp: float, wind: float) -> dict[str, Any]:
    del ramp
    return {
        "name": "ops",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [
            {"uid": 1, "name": "g1_s1", "bus": "b1", "pmax": 100.0, "gcost": 20.0},
            {
                "uid": 2,
                "name": "w",
                "bus": "b1",
                "type": "wind",
                "capacity": 0.0,
                "expcap": 1.0,
                "expmod": wind,
                "capmax": wind,
                "annual_capcost": 0.0,
                "gcost": 0.0,
            },
        ],
        "generator_profile_array": [
            {"uid": 1, "name": "w_p", "generator": "w", "profile": [[[1.0, 1.0]]]}
        ],
        "demand_array": [{"uid": 1, "name": "d", "bus": "b1", "lmax": [[50.0, 70.0]]}],
        "user_constraint_array": [
            {
                "uid": 1,
                "name": "w_built",
                "constraint_type": "raw",
                "expression": f"generator('w').capainst >= {wind:.6f}"
                ", for(stage = 1, block = 1)",
            }
        ],
    }


def _sim() -> dict[str, Any]:
    return {
        "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 1.0}],
        "stage_array": [
            {
                "uid": 1,
                "first_block": 0,
                "count_block": 2,
                "chronological": True,
            }
        ],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    }


BIN = gtopt_binary()


@pytest.mark.skipif(not BIN, reason="gtopt binary not available")
@pytest.mark.parametrize(
    ("ramp", "obj"),
    [
        # R1 = 4.5 (3 % x 50 + 5 % x 60), R2 = 5.1; P1 = R1 = 4.5 (R <= P),
        # P2 = 70 - 60 = 10: 20 x 14.5 + 0.1 x 20 x 9.6 = 309.2
        (25.0, 309.2),
        # RU = 8: P2 + R2 - P1 <= 8 -> P1 >= 7.1: 20 x 17.1 + 19.2 = 361.2
        (8.0, 361.2),
    ],
)
def test_reserve_and_ramp_solve(tmp_path: Path, ramp: float, obj: float) -> None:
    from opendss2gtopt.vad_decomp_run import GtoptRunner  # noqa: PLC0415

    system = _system(ramp=ramp, wind=60.0)
    sim = _sim()
    ops.add_paper_operation(
        system,
        sim,
        ramp={"b1": ramp},
        pmax={"b1": 100.0},
        cost1={"b1": 20.0},
        wind_factor=[1.0, 1.0],
    )
    pl = {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "demand_fail_cost": 1e4,
                "scale_objective": 1,
            },
        },
        "simulation": sim,
        "system": system,
    }
    runner = GtoptRunner(binary=str(BIN), workdir=tmp_path, solver="highs")
    sol = runner(pl, "ops", False)
    assert sol.obj == pytest.approx(obj, rel=1e-6)
    # the curtailment running sum ends at the stage's total curtailment
    curt = 60.0 * 2 - (50.0 + 70.0) + (obj - 19.2) / 20.0
    acc = _dv_last(sol.out, ops.CURT)
    assert acc == pytest.approx(curt, abs=1e-6)


def _dv_last(out: Path, name: str) -> float:
    del name
    files = sorted(out.glob("DecisionVariable/value_sol*.csv"))
    assert files, sorted(str(p) for p in out.rglob("*.csv"))
    rows = list(csv.DictReader(files[0].read_text(encoding="utf-8").splitlines()))
    vals = [float(r["value"]) for r in rows if r["uid"] == "2" and r["block"] == "2"]
    return vals[0] if vals else 0.0
