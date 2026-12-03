# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the pure helpers of ``outage_equivalence.py``."""
# pylint: disable=protected-access

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import outage_equivalence as oe  # pylint: disable=wrong-import-position


def _case(nblocks: int = 2) -> dict:
    return {
        "options": {"method": "cascade", "cascade_options": {}},
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 2} for b in range(nblocks)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": nblocks}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "line_array": [
                {
                    "uid": 1,
                    "name": "la",
                    "capacity": 10,
                    "expcap": 1,
                    "expmod": 5,
                    "annual_capcost": 8760,
                },
                {"uid": 2, "name": "lb", "capacity": 0, "expcap": 1, "expmod": 5},
                {"uid": 3, "name": "lc", "tmax_ab": 50, "tmax_ba": 50},
            ],
            "generator_profile_array": [{"profile": [[[0.1, 0.2]]]}],
        },
    }


def test_linear_cost_piecewise_and_polynomial():
    assert oe._linear_cost([1, 0, 0, 2, 0.0, 0.0, 10.0, 200.0]) == 20.0
    assert oe._linear_cost([1, 0, 0, 2, 5.0, 1.0, 5.0, 9.0]) == 0.0
    assert oe._linear_cost([2, 0, 0, 3, 0.01, 12.5, 3.0]) == 12.5
    assert oe._linear_cost([2, 0, 0, 1, 3.0]) == 0.0


def test_normalise_monolithic_and_mode():
    c = oe.normalise(_case(), "cycle_basis")
    assert c["options"]["method"] == "monolithic"
    assert "cascade_options" not in c["options"]
    assert c["options"]["model_options"]["kirchhoff_mode"] == "cycle_basis"
    ldf = _case()
    ldf["options"]["model_options"] = {"network_model": "lindistflow"}
    assert (
        "kirchhoff_mode"
        not in oe.normalise(ldf, "node_angle")["options"]["model_options"]
    )


def test_flag_full_and_partial():
    assert oe._flag([4], True, False) == [[0, 0, 0, 0]]
    assert oe._flag([4], True, True) == [[0, 0, 1, 1]]
    assert oe._flag([1, 3], False, False) == [[1], [1, 1, 1]]
    assert oe._flag([1], True, True) == [[0]]


def test_stochastic_sets_flags_and_replicates():
    outages = [oe.Outage(), oe.Outage(["la"]), oe.Outage(["lc"], partial=True)]
    c = oe.stochastic(_case(), outages)
    assert [s["uid"] for s in c["simulation"]["scenario_array"]] == [1, 2, 3]
    lines = {ln["name"]: ln for ln in c["system"]["line_array"]}
    assert lines["la"]["scenario_in_service"] == [[[1, 1]], [[0, 0]], [[1, 1]]]
    assert lines["lc"]["scenario_in_service"] == [[[1, 1]], [[1, 1]], [[0, 1]]]
    assert "scenario_in_service" not in lines["lb"]
    assert len(c["system"]["generator_profile_array"][0]["profile"]) == 3


def test_deterministic_remove_and_in_service():
    rem = oe.deterministic(_case(), oe.Outage(["la"]), 2, "remove")
    assert [ln["name"] for ln in rem["system"]["line_array"]] == ["lb", "lc"]
    assert rem["simulation"]["scenario_array"] == [{"uid": 2, "probability_factor": 1}]
    ins = oe.deterministic(_case(), oe.Outage(["la"], partial=True), 1, "in_service")
    assert ins["system"]["line_array"][0]["in_service"] == [[0, 1]]


def test_freeze_investment_and_zero_rating():
    frozen = oe.freeze_investment(_case(), {1: 14.0})
    names = [ln["name"] for ln in frozen["system"]["line_array"]]
    assert names == ["la", "lc"]  # lb never built: removed
    la = frozen["system"]["line_array"][0]
    assert la["capacity"] == 14.0
    assert la["tmax_ab"] == la["tmax_ba"] == 14.0  # the capacity bounds the flow
    rated = _case()
    rated["system"]["line_array"][0]["tmax_ab"] = 500
    frozen_r = oe.freeze_investment(rated, {1: 14.0})["system"]["line_array"][0]
    assert frozen_r["tmax_ab"] == 14.0
    assert frozen_r["tmax_ba"] == 14.0
    assert not any(k in la for k in oe.EXPANSION_KEYS)
    assert (
        oe.freeze_investment(_case(), None)["system"]["line_array"][0]["capacity"] == 10
    )
    z = oe.zero_rating(_case(), ["la"])["system"]["line_array"][0]
    assert z["tmax_ab"] == z["tmax_ba"] == 0.0
    assert "capacity" not in z


def test_hours_and_blocks():
    c = _case(3)
    assert oe.stage_blocks(c) == [3]
    assert oe.total_hours(c) == 6.0


def test_compare_and_top_lines():
    stoch = oe.Run(
        obj=1.0,
        values={f"{c}.{s}": {} for c, s in oe.COMPARED},
    )
    det = oe.Run(obj=1.0, values={f"{c}.{s}": {} for c, s in oe.COMPARED})
    stoch.values["Line.flow_sol"] = {
        (2, 1, 1, 1): 5.0,
        (1, 1, 1, 1): 9.0,
        (2, 1, 1, 3): -7.0,
    }
    det.values["Line.flow_sol"] = {(2, 1, 1, 1): 5.0, (2, 1, 1, 3): -7.0}
    assert not oe.compare_scenario(stoch, det, 2, 1e-9)
    det.values["Line.flow_sol"][(2, 1, 1, 3)] = -6.0
    bad = oe.compare_scenario(stoch, det, 2, 1e-9)
    assert len(bad) == 1 and "Line.flow_sol" in bad[0]
    assert not oe.compare_scenario(stoch, det, 2, 1e-9, skip=("Line.flow_sol",))
    assert oe.top_lines(stoch, _case(), 2) == ["la", "lc"]


def test_report_counts():
    rep = oe.Report()
    rep.ok(True, "a")
    rep.ok(False, "b")
    assert rep.failures == 1
    assert rep.lines == ["PASS a", "FAIL b"]


def test_rts_case_from_matpower(tmp_path):
    m = tmp_path / "t.m"
    m.write_text(
        """mpc.baseMVA = 100;
mpc.bus = [
 1 3 0 0 0 0 1 1 0 230 1 1.1 0.9;
 2 1 50 10 0 0 1 1 0 230 1 1.1 0.9;
];
mpc.gen = [
 1 0 0 10 -10 1 100 1 80 0;
];
mpc.branch = [
 1 2 0.0 0.1 0 60 60 60 0 0 1 -360 360;
];
mpc.gencost = [
 2 0 0 3 0.0 20.0 0.0;
];
""",
        encoding="utf-8",
    )
    c = oe.rts_gmlc_case(m)
    sys_ = c["system"]
    assert sys_["generator_array"][0]["gcost"] == 20.0
    assert sys_["demand_array"][0]["lmax"] == [[50.0]]
    assert sys_["line_array"][0]["tmax_ab"] == 60.0
    assert abs(sys_["line_array"][0]["reactance"] - 0.001) < 1e-12


def test_tie_break_and_keep_unbuilt():
    c = _case()
    c["options"]["model_options"] = {"demand_fail_cost": 500}
    c["system"]["generator_array"] = [
        {"uid": 2, "gcost": 10},
        {"uid": 3, "gcost": [[1.0]]},
        {"uid": 4},
    ]
    c["system"]["demand_array"] = [{"uid": 1}, {"uid": 2, "fcost": 7}]
    oe.tie_break(c)
    gens = c["system"]["generator_array"]
    assert gens[0]["gcost"] == 10 + 2 * oe.TIE_EPS
    assert gens[1]["gcost"] == [[1.0]]
    assert gens[2]["gcost"] == 4 * oe.TIE_EPS
    assert c["system"]["demand_array"][0]["fcost"] == 500 + oe.TIE_EPS
    assert c["system"]["demand_array"][1]["fcost"] == 7
    kept = oe.freeze_investment(_case(), {1: 12.0}, keep_unbuilt=True)
    names = [ln["name"] for ln in kept["system"]["line_array"]]
    assert names == ["la", "lb", "lc"]


def test_invest_base_candidate_kvl():
    assert oe.INVEST_CASE_FILE.name == "invest_garver_mip.json"
    assert oe.INVEST_CASE_FILE.exists()
    plain, keep = oe.invest_base(_case(), "node_angle", "plain")
    mo = plain["options"]["model_options"]
    assert keep is True
    assert mo["candidate_line_kvl_disjunctive"] is False
    assert mo["kirchhoff_mode"] == "node_angle"
    disj, keep = oe.invest_base(_case(), "cycle_basis", "disjunctive")
    assert keep is False
    assert disj["options"]["model_options"]["candidate_line_kvl_disjunctive"] is True
    dropped = oe.freeze_investment(disj, {1: 12.0}, keep_unbuilt=keep)
    assert [ln["name"] for ln in dropped["system"]["line_array"]] == ["la", "lc"]
    try:
        oe.invest_base(_case(), "node_angle", "indicator")
    except ValueError as err:
        assert "candidate_kvl" in str(err)
    else:
        raise AssertionError("invalid candidate_kvl accepted")


@pytest.mark.parametrize("candidate_kvl", oe.CANDIDATE_KVL)
def test_check_b_garver_solves(tmp_path, candidate_kvl):
    """Check (b) end to end on the integer-module Garver case."""
    gtopt = os.environ.get("GTOPT_BIN")
    if not gtopt or not Path(gtopt).exists():
        pytest.skip("GTOPT_BIN not set: needs the compiled gtopt")
    args = argparse.Namespace(
        work_dir=tmp_path,
        gtopt=Path(gtopt),
        solver=os.environ.get("GTOPT_SOLVER"),
        tol=1e-6,
        candidate_kvl=candidate_kvl,
    )
    raw = json.loads(oe.INVEST_CASE_FILE.read_text(encoding="utf-8"))
    rep = oe.Report()
    oe.check_investment("garver", raw, "node_angle", args, rep)
    print("\n".join(rep.lines))
    assert rep.lines
    assert rep.failures == 0
