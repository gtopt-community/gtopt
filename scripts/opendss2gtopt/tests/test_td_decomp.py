# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the T&D split (:mod:`opendss2gtopt.td_decomp`), no gtopt."""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import td_decomp as td

CASE = Path(__file__).resolve().parents[3] / "cases" / "itdep36_c1" / "itdep36_c1.json"


@pytest.fixture(name="planning")
def _planning() -> dict[str, Any]:
    return json.loads(CASE.read_text(encoding="utf-8"))


def _names(pl: dict[str, Any], arr: str) -> set[str]:
    return {str(e["name"]) for e in pl["system"].get(arr, [])}


def test_options_check() -> None:
    td.TdOptions().check()
    for bad in (
        {"group_by": "x"},
        {"d_invest": "x"},
        {"cut_form": "x"},
        {"scenario_blocks": 0},
    ):
        with pytest.raises(ValueError):
            td.TdOptions(**bad).check()  # type: ignore[arg-type]


def test_dc_buses_needs_mixed_model(planning: dict[str, Any]) -> None:
    assert td.dc_buses(planning) == {f"n{i}" for i in range(1, 7)}
    pl = copy.deepcopy(planning)
    pl["options"]["model_options"].pop("ldf_voltage_max")
    with pytest.raises(ValueError, match="mixed planning"):
        td.dc_buses(pl)
    pl = copy.deepcopy(planning)
    pl["system"]["bus_array"][7]["network_model"] = "dc"
    assert "n42" in td.dc_buses(pl)


def test_split_heads_and_zones(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions())
    assert [s.name for s in sp.subs] == ["h_n4", "h_n5"]
    s4 = sp.subs[0]
    assert [p.bus for p in s4.ports] == ["n4"]
    assert len(s4.candidates) == 10
    assert all(c.integer and c.kind == "line" for c in s4.candidates)
    assert s4.resources == ["budget"]
    # the head bus is copied into the sub as a DC root
    head = next(b for b in s4.planning["system"]["bus_array"] if b["name"] == "n4")
    assert head["network_model"] == "dc"
    assert head["reference_theta"] == 0.0
    # boundary lines go with the sub, T lines stay in the master
    assert "d4_41" in _names(s4.planning, "line_array")
    assert "t1_2" in _names(sp.master, "line_array")
    assert "d4_41" not in _names(sp.master, "line_array")
    # T demand at the head bus stays in the master
    assert "d4" in _names(sp.master, "demand_array")
    assert "d4" not in _names(s4.planning, "demand_array")
    # master head-flow columns, alphas and the budget resources
    assert {"td_imp_h_n4_n4", "td_imp_h_n5_n5"} <= _names(sp.master, "demand_array")
    assert "td_exp_h_n4_n4" in _names(sp.master, "generator_array")
    dvs = _names(sp.master, "decision_variable_array")
    assert {"alpha_h_n4", "alpha_h_n5", "B_h_n4_budget", "B_h_n5_budget"} <= dvs
    budget = next(
        u for u in sp.master["system"]["user_constraint_array"] if u["name"] == "budget"
    )
    assert "decision_variable('B_h_n4_budget')" in budget["expression"]
    assert "line('d4_41_r')" not in budget["expression"]
    sub_budget = s4.planning["system"]["user_constraint_array"][0]
    assert "line('d4_41_r')" in sub_budget["expression"]
    assert "line('d5_51_r')" not in sub_budget["expression"]
    assert sub_budget["penalty"] > 0.0
    # sub recourse elements
    assert {"td_imp_n4", "td_def_n4"} <= _names(s4.planning, "generator_array")
    assert {"td_exp_n4", "td_spill_n4"} <= _names(s4.planning, "demand_array")
    assert sp.years == pytest.approx(
        sum(b["duration"] for b in planning["simulation"]["block_array"]) / 8760.0
    )


def test_split_unsigned_and_component(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions(signed_head=False, group_by="component"))
    assert all(s.name.startswith("c_") for s in sp.subs)
    assert not any(n.startswith("td_exp") for n in _names(sp.master, "generator_array"))


def test_split_master_investments(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions(d_invest="master"))
    dvs = {d["name"]: d for d in sp.master["system"]["decision_variable_array"]}
    c = sp.subs[0].candidates[0]
    assert dvs[c.dv]["integer"] is True
    assert dvs[c.dv]["upper_bound"] == c.expmod
    assert dvs[c.dv]["cost"] == pytest.approx(c.annual_capcost * c.expcap * sp.years)
    line = next(
        e for e in sp.subs[0].planning["system"]["line_array"] if e["name"] == c.name
    )
    assert line["annual_capcost"] == 0.0
    budget = next(
        u for u in sp.master["system"]["user_constraint_array"] if u["name"] == "budget"
    )
    assert f"decision_variable('{c.dv}')" in budget["expression"]
    assert not sp.subs[0].resources


def test_scenario_groups(planning: dict[str, Any]) -> None:
    with pytest.raises(ValueError, match="here-and-now"):
        td.split(planning, td.TdOptions(scenario_blocks=4))
    with pytest.raises(ValueError, match="multiple"):
        td.split(planning, td.TdOptions(d_invest="master", scenario_blocks=5))
    sp = td.split(planning, td.TdOptions(d_invest="master", scenario_blocks=4))
    assert sp.groups == [[0, 1, 2, 3], [4, 5, 6, 7], [8, 9, 10, 11]]
    dvs = _names(sp.master, "decision_variable_array")
    assert {"alpha_h_n4_g1", "alpha_h_n4_g3"} <= dvs
    p = {"n4": [float(i) for i in range(12)]}
    pl = td.pin_sub(
        sp,
        sp.subs[0],
        p,
        group=1,
        x_hat={c.dv: 0.0 for c in sp.subs[0].candidates},
    )
    assert len(pl["simulation"]["block_array"]) == 4
    imp = next(g for g in pl["system"]["generator_array"] if g["name"] == "td_imp_n4")
    assert imp["pmin"] == [[4.0, 5.0, 6.0, 7.0]]
    d = next(d for d in pl["system"]["demand_array"] if d["name"] == "d41")
    assert len(d["lmax"][0]) == 4
    pins = [
        u for u in pl["system"]["user_constraint_array"] if u["name"].startswith("pin_")
    ]
    assert len(pins) == 10


def test_slice_errors() -> None:
    assert td._slice(5.0, [0], 3) == 5.0  # pylint: disable=protected-access
    with pytest.raises(ValueError, match="single-stage"):
        td._slice([[1.0], [2.0]], [0], 3)  # pylint: disable=protected-access
    with pytest.raises(ValueError, match="input files"):
        td._slice("lmax", [0], 3)  # pylint: disable=protected-access
    pl = {"simulation": {"stage_array": [{}, {}], "block_array": []}}
    with pytest.raises(ValueError, match="single-stage"):
        td.slice_blocks(pl, [0])
    # [scenario][stage][block] profiles
    sl = td._slice([[[1.0, 2.0, 3.0]]], [0, 2], 3)  # pylint: disable=protected-access
    assert sl == [[[1.0, 3.0]]]


def test_pins_snap_to_modules(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions(d_invest="master"))
    s = sp.subs[0]
    x = {c.dv: 0.0 for c in s.candidates}
    c0, c1 = s.candidates[0], s.candidates[1]
    x[c0.dv] = -1.9e-6
    x[c1.dv] = 0.9999993
    pl = copy.deepcopy(s.planning)
    td.add_pins(pl, s, x)
    rows = {u["name"]: u["expression"] for u in pl["system"]["user_constraint_array"]}
    assert rows[td.pin_row(c0)].startswith(f"line('{c0.name}').capainst = 0.000000000")
    assert f"= {c1.expcap:.9f}" in rows[td.pin_row(c1)]


def test_pin_signed_head(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions())
    s4 = sp.subs[0]
    p = {"n4": [5.0, -3.0] + [0.0] * 10}
    pl = td.pin_sub(sp, s4, p, resources={"B_h_n4_budget": 1234.5})
    imp = next(g for g in pl["system"]["generator_array"] if g["name"] == "td_imp_n4")
    exp = next(d for d in pl["system"]["demand_array"] if d["name"] == "td_exp_n4")
    assert imp["pmin"][0][:2] == [5.0, 0.0] and imp["pmax"] == imp["pmin"]
    assert exp["lmin"][0][:2] == [0.0, 3.0] and exp["lmax"] == exp["lmin"]
    assert exp["sink_price"] == 0.0
    uc = pl["system"]["user_constraint_array"][0]
    assert "<= 1234.500000" in uc["expression"]
    # the sub planning itself is untouched
    imp0 = next(
        g for g in s4.planning["system"]["generator_array"] if g["name"] == "td_imp_n4"
    )
    assert imp0["pmax"] == 0.0


def test_priced_sub(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions())
    s4 = sp.subs[0]
    pl = td.priced_sub(
        sp, s4, {"n4": [50.0] * 12}, resource_prices={"B_h_n4_budget": 2.0}
    )
    names_g = _names(pl, "generator_array")
    assert "td_def_n4" not in names_g and "td_spill_n4" not in _names(
        pl, "demand_array"
    )
    imp = next(g for g in pl["system"]["generator_array"] if g["name"] == "td_imp_n4")
    exp = next(d for d in pl["system"]["demand_array"] if d["name"] == "td_exp_n4")
    assert imp["gcost"] == [[50.0] * 12] and exp["sink_price"] == [[50.0] * 12]
    dv = pl["system"]["decision_variable_array"][0]
    assert dv["name"] == "B_h_n4_budget" and dv["cost"] == 2.0
    uc = pl["system"]["user_constraint_array"][0]
    assert "- decision_variable('B_h_n4_budget').value <= 0" in uc["expression"]
    spm = td.split(planning, td.TdOptions(d_invest="master"))
    x = {c.dv: 1.0 for c in spm.subs[0].candidates}
    plm = td.priced_sub(spm, spm.subs[0], {"n4": [50.0] * 12}, x_hat=x)
    assert sum(
        u["name"].startswith("pin_") for u in plm["system"]["user_constraint_array"]
    ) == len(x)


def _cut(nb: int = 12) -> td.Cut:
    return td.Cut(
        value=100.0,
        point={"n4": [1.0] * nb},
        slope={"n4": [-2.0] + [0.0] * (nb - 1)},
        rpoint={"B_h_n4_budget": 10.0},
        rslope={"B_h_n4_budget": -0.5},
    )


def test_cut_rhs_and_eval() -> None:
    c = _cut()
    # rhs = V - s.p - r.y = 100 + 2 + 5
    assert c.rhs() == pytest.approx(107.0)
    p = {"n4": [3.0] + [1.0] * 11}
    assert c.eval(p, {"B_h_n4_budget": 12.0}) == pytest.approx(100.0 - 4.0 - 1.0)


@pytest.mark.parametrize("signed", [True, False])
def test_master_cut_forms(planning: dict[str, Any], signed: bool) -> None:
    opt = td.TdOptions(signed_head=signed)
    sp = td.split(planning, opt)
    cuts = {("h_n4", 0): [_cut(), _cut()]}
    compact = td.build_master(sp, opt, cuts)
    ucs = [
        u
        for u in compact["system"]["user_constraint_array"]
        if u["name"].startswith("alpha")
    ]
    assert len(ucs) == 2 and ucs[0]["scope"] == "stage"
    assert "sum{b in stage}" in ucs[0]["expression"]
    assert ("td_exp_h_n4_n4" in ucs[0]["expression"]) is signed
    assert "decision_variable('B_h_n4_budget')" in ucs[0]["expression"]
    opt_acc = td.TdOptions(signed_head=signed, cut_form="accumulator")
    acc = td.build_master(sp, opt_acc, cuts)
    size_c = td.size_of(compact)
    size_a = td.size_of(acc)
    nb = sp.nblocks
    assert size_a["user_constraints"] - size_c["user_constraints"] == 2 * nb
    assert size_a["decision_variables"] - size_c["decision_variables"] == 2
    box = {"h_n4/n4": ([-1.0] * nb, [2.0] * nb), "h_n5/n5": ([0.5] * nb, [3.0] * nb)}
    boxed = td.build_master(sp, opt, {}, box=box)
    imp = next(
        d for d in boxed["system"]["demand_array"] if d["name"] == "td_imp_h_n4_n4"
    )
    assert imp["lmin"][0][0] == 0.0 and imp["lmax"][0][0] == 2.0
    if signed:
        ex = next(
            g
            for g in boxed["system"]["generator_array"]
            if g["name"] == "td_exp_h_n4_n4"
        )
        assert ex["pmin"][0][0] == 0.0 and ex["pmax"][0][0] == 1.0
        ex5 = next(
            g
            for g in boxed["system"]["generator_array"]
            if g["name"] == "td_exp_h_n5_n5"
        )
        assert ex5["pmax"][0][0] == 0.0


def test_compact_needs_single_stage(planning: dict[str, Any]) -> None:
    opt = td.TdOptions()
    sp = td.split(planning, opt)
    sp.master["simulation"]["stage_array"].append({"uid": 2})
    with pytest.raises(ValueError, match="single-stage"):
        td.build_master(sp, opt, {("h_n4", 0): [_cut()]})


def test_radial_plan_and_nogood(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions(d_invest="master"))
    s4 = sp.subs[0]
    none = {c.name: 0.0 for c in s4.candidates}
    assert not td.radial_plan(sp, s4, none)  # new nodes 48, 415 unfed
    plan = dict(none, d44_48_n=1.0, d411_415_n=1.0)
    assert td.radial_plan(sp, s4, plan)
    assert not td.radial_plan(sp, s4, dict(plan, d47_48_n=1.0))  # a loop
    # a replacement swaps the line: still radial
    assert td.radial_plan(sp, s4, dict(plan, d4_41_r=1.0))
    x = {c.dv: (1.0 if c.name == "d44_48_n" else 0.0) for c in s4.candidates}
    row = td.nogood_row(s4, x, 3)
    assert row["name"] == "nogood_h_n4_3"
    assert ">= 0," in row["expression"]
    assert "- decision_variable('x_line_d44_48_n')" in row["expression"]
    # a non-line candidate (DG) stays out of the cut
    dg = td.Candidate("generator", "w41", 1.0, 3.0, False, 1.0)
    s4.candidates.append(dg)
    assert dg.dv not in td.nogood_row(s4, x, 4)["expression"]
    s4.candidates[0].integer = False
    with pytest.raises(ValueError, match="binary"):
        td.nogood_row(s4, x, 1)


def test_split_rejections(planning: dict[str, Any]) -> None:
    pl = copy.deepcopy(planning)
    pl["system"]["reservoir_array"] = [{"uid": 1, "name": "r"}]
    with pytest.raises(ValueError, match="not supported"):
        td.split(pl, td.TdOptions())
    pl = copy.deepcopy(planning)
    pl["system"]["user_constraint_array"][0]["expression"] = (
        "line('t1_2_c1').capainst - line('d4_41_r').capainst >= 0"
    )
    with pytest.raises(ValueError, match="couples zones"):
        td.split(pl, td.TdOptions())
    pl = copy.deepcopy(planning)
    pl["system"]["user_constraint_array"][0]["expression"] = "line('zz').flow <= 1"
    with pytest.raises(ValueError, match="unknown elements"):
        td.split(pl, td.TdOptions())
    pl = copy.deepcopy(planning)
    pl["system"]["bus_array"].append({"uid": 99, "name": "lone", "voltage": 10.0})
    with pytest.raises(ValueError, match="no path"):
        td.split(pl, td.TdOptions())
    pl = copy.deepcopy(planning)
    for b in pl["system"]["bus_array"]:
        b["network_model"] = "lindistflow"
    with pytest.raises(ValueError, match="no DC bus"):
        td.split(pl, td.TdOptions())


def test_uc_inside_one_zone_and_uid_refs(planning: dict[str, Any]) -> None:
    pl = copy.deepcopy(planning)
    pl["system"]["user_constraint_array"].append(
        {"uid": 2, "name": "dcap", "expression": "line('d4_41_r').capainst <= 5"}
    )
    for ln in pl["system"]["line_array"]:  # bus refs by uid
        uid = {b["name"]: b["uid"] for b in pl["system"]["bus_array"]}
        ln["bus_a"] = uid[ln["bus_a"]]
        ln["bus_b"] = f"uid:{uid[ln['bus_b']]}"
    sp = td.split(pl, td.TdOptions())
    assert "dcap" in _names(sp.subs[0].planning, "user_constraint_array")
    assert "dcap" not in _names(sp.master, "user_constraint_array")


def test_input_directory_made_absolute(
    planning: dict[str, Any], tmp_path: Path
) -> None:
    pl = copy.deepcopy(planning)
    pl["options"]["input_directory"] = "data"
    sp = td.split(pl, td.TdOptions(), base_dir=tmp_path)
    assert sp.master["options"]["input_directory"] == str((tmp_path / "data").resolve())


def test_candidate_of() -> None:
    assert td.candidate_of("line", {"name": "a"}) is None
    with pytest.raises(ValueError, match="scheduled"):
        td.candidate_of("line", {"name": "a", "expcap": [1.0], "annual_capcost": 1.0})


def test_block_weights_and_stage_rows() -> None:
    pl = {
        "simulation": {
            "annual_discount_rate": 0.1,
            "block_array": [{"duration": 8760.0}, {"duration": 10.0}],
            "stage_array": [
                {"first_block": 0, "count_block": 1},
                {"first_block": 1, "count_block": 1},
            ],
            "scenario_array": [{"probability_factor": 0.5}],
        }
    }
    w = td.block_weights(pl)
    assert w[0] == pytest.approx(4380.0)
    assert w[1] == pytest.approx(5.0 / 1.1)
    assert td.stage_rows(pl, [1.0, 2.0]) == [[1.0], [2.0]]
    with pytest.raises(ValueError, match="values"):
        td.stage_rows(pl, [1.0])
    pl["simulation"]["scenario_array"].append({})
    with pytest.raises(ValueError, match="one scenario"):
        td.block_weights(pl)


def test_isclose_and_names() -> None:
    assert td.isclose(1.0, 1.0 + 1e-9, 1e-6)
    assert td.alpha_name("h", 0, 1) == "alpha_h"
    assert td.alpha_name("h", 1, 3) == "alpha_h_g2"
    assert td.resource_name("h", "budget") == "B_h_budget"


def test_radial_rows_in_master(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions(d_invest="master"))
    s4 = next(s for s in sp.subs if s.name == "h_n4")
    assert td.has_radiality(s4)
    rows = td.radial_rows(s4)
    assert [r["name"] for r in rows] == [
        "radial_count_h_n4",
        "radial_reach_h_n4_n48",
        "radial_reach_h_n4_n415",
    ]
    assert rows[0]["expression"].endswith("= 2, for(stage = 1, block = 1)")
    assert "d4_41_r" not in rows[0]["expression"]  # replacements keep the count
    # the monolithic optimum's plan satisfies them and is radial
    plan = {"d4_41_r": 1.0, "d4_49_r": 1.0, "d44_48_n": 1.0, "d414_415_n": 1.0}
    assert td.radial_plan(sp, s4, plan)
    m = td.build_master(sp, td.TdOptions(d_invest="master"), {})
    names = {u["name"] for u in m["system"]["user_constraint_array"]}
    assert {"radial_count_h_n4", "radial_count_h_n5"} <= names
    # sub mode: no rows; no radiality or no candidates: none
    assert not any(
        u["name"].startswith("radial_")
        for u in td.build_master(
            td.split(planning, td.TdOptions()), td.TdOptions(), {}
        )["system"]["user_constraint_array"]
    )
    s4.planning["options"]["model_options"]["ldf_radiality"] = False
    assert not td.radial_rows(s4)
    s4.planning["options"]["model_options"]["ldf_radiality"] = True
    s4.candidates.append(td.Candidate("generator", "w41", 1.0, 5.0, False, 1.0))
    assert td.radial_rows(s4)  # a DG candidate does not switch the rows off
    s4.candidates = [td.Candidate("line", "x", 1.0, 2.0, True, 1.0)]
    assert not td.radial_rows(s4)


def test_split_full_output_precision(planning: dict[str, Any]) -> None:
    sp = td.split(planning, td.TdOptions())
    assert sp.master["options"]["output_precision"] == "full"
    assert all(s.planning["options"]["output_precision"] == "full" for s in sp.subs)


def test_replicate_distribution(planning: dict[str, Any]) -> None:
    assert td.replicate_distribution(planning, 1) == planning
    with pytest.raises(ValueError, match="k must be"):
        td.replicate_distribution(planning, 0)
    r = td.replicate_distribution(planning, 3)
    s, s0 = r["system"], planning["system"]
    nd = len(s0["bus_array"]) - len(td.dc_buses(planning))
    assert len(s["bus_array"]) == len(s0["bus_array"]) + 2 * nd
    assert "battery_array" not in s
    lines = {ln["name"]: ln for ln in s["line_array"]}
    orig = next(ln for ln in s0["line_array"] if ln["name"] == "d4_41_r")
    for name in ("d4_41_r", "d4_41_r_k1", "d4_41_r_k2"):
        assert lines[name]["expcap"] == pytest.approx(orig["expcap"] / 3)
        assert lines[name]["resistance"] == pytest.approx(orig["resistance"] * 3)
    assert lines["d4_41_r_k2"]["replaces"] == "d4_41_k2"
    assert lines["d4_41_r_k2"]["bus_b"] == "n41_k2"
    assert lines["d4_41_r_k2"]["bus_a"] == "n4"  # the head stays
    uids = [ln["uid"] for ln in s["line_array"]]
    assert len(uids) == len(set(uids))
    # transmission untouched
    t = next(ln for ln in s["line_array"] if ln["name"] == "t2_3_c1")
    assert t == next(ln for ln in s0["line_array"] if ln["name"] == "t2_3_c1")
    dem = [d for d in s["demand_array"] if d["name"].split("_k")[0] == "d41"]
    assert [d["bus"] for d in dem] == ["n41", "n41_k1", "n41_k2"]
    assert [d["name"] for d in s["demand_array"]].count("d4") == 1  # at a T bus
    expr = s["user_constraint_array"][0]["expression"]
    assert "line('d4_41_r_k2').capainst" in expr
    assert "line('t2_3_c1_k1')" not in expr
    sp = td.split(r, td.TdOptions(group_by="component"))
    assert len(sp.subs) == 6


def test_replicate_profiles_and_uid_refs() -> None:
    pl: dict[str, Any] = {
        "options": {
            "model_options": {"network_model": "lindistflow", "ldf_voltage_max": 50.0}
        },
        "simulation": {},
        "system": {
            "bus_array": [
                {"uid": 1, "name": "t", "voltage": 110.0},
                {"uid": 2, "name": "d", "voltage": 10.0},
            ],
            "line_array": [
                {"uid": 1, "name": "l", "bus_a": 1, "bus_b": "uid:2", "tmax_ab": [4.0]}
            ],
            "generator_array": [{"uid": 7, "name": "g", "bus": 2, "pmax": 2.0}],
            "generator_profile_array": [
                {"uid": 1, "name": "gp", "generator": 7, "profile": 0.5}
            ],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "u",
                    "expression": "2 * generator('g').capainst <= 1",
                }
            ],
        },
    }
    r = td.replicate_distribution(pl, 2)["system"]
    assert [g["name"] for g in r["generator_array"]] == ["g", "g_k1"]
    assert r["generator_array"][1]["pmax"] == 1.0
    assert [p["generator"] for p in r["generator_profile_array"]] == ["g", "g_k1"]
    assert r["line_array"][1]["bus_a"] == "t" and r["line_array"][1]["tmax_ab"] == [2.0]
    assert "generator('g_k1').capainst" in r["user_constraint_array"][0]["expression"]
