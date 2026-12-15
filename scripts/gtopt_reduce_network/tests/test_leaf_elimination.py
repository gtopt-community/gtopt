# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the ``leaf_elimination`` pass (no solver)."""

from __future__ import annotations

import copy
import json
import math
from pathlib import Path

import numpy as np
import pytest

from gtopt_reduce_network import main as cli
from gtopt_reduce_network._leaf_elimination import (
    LeafConfig,
    LinRow,
    eliminate_leaves,
    reactive_ratio,
    row_expression,
)
from gtopt_reduce_network._leaf_losses import (
    LossModel,
    UnsupportedLossModel,
    line_loss_model,
    resolve_mode,
)
from gtopt_reduce_network.tests.leaf_cases import as_case, feeder, write_case


def _cfg(policy: str = "keep_lossy", **kw: object) -> LeafConfig:
    return LeafConfig(loss_policy=policy, **kw)  # type: ignore[arg-type]


def _leaf(result, name):  # type: ignore[no-untyped-def]
    return next(leaf for leaf in result.leaves if leaf.bus_name == name)


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------


def test_reactive_ratio() -> None:
    assert reactive_ratio(1.0) == 0.0
    assert reactive_ratio(0.0) == 0.0
    assert reactive_ratio(0.8) == pytest.approx(0.75)
    assert reactive_ratio(-0.8) == pytest.approx(-0.75)


def test_row_expression_signs_and_units() -> None:
    row = LinRow(
        kind="vmin",
        owner=3,
        anchor=2,
        w_coef=-1.0,
        atoms={("demand", 1, "load"): 0.02, ("generator", 2, "generation"): -1.0},
        rhs=np.array([-0.81, -0.81]),
    )
    assert row_expression(row) == (
        "-bus(2).vsq + 0.02 * demand(1).load - generator(2).generation <= -0.81"
    )
    row2 = LinRow(
        "flow_ab", 3, None, 0.0, {("demand", 1, "load"): 2.0}, np.array([1.5])
    )
    assert row_expression(row2) == "2.0 * demand(1).load <= 1.5"


def test_config_validation() -> None:
    with pytest.raises(ValueError, match="leaf_loss_policy"):
        LeafConfig(loss_policy="maybe")
    with pytest.raises(ValueError, match="max_row_terms"):
        LeafConfig(loss_policy="drop", max_row_terms=0)


# ---------------------------------------------------------------------------
# the pass on the feeder
# ---------------------------------------------------------------------------


def test_lossless_feeder_collapses_to_the_slack(tmp_path: Path) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder()), _cfg())
    names = [leaf.bus_name for leaf in res.leaves]
    assert names == ["b", "c", "f", "e", "m"]
    assert [leaf.round for leaf in res.leaves] == [1, 1, 1, 2, 3]
    out = res.case
    assert [b["name"] for b in out.array("bus_array")] == ["s"]
    assert out.array("line_array") == []
    assert {d["bus"] for d in out.array("demand_array")} == {"s"}
    assert {g["bus"] for g in out.array("generator_array")} == {"s"}
    # the input case is untouched
    assert len(res.case.array("bus_array")) == 1
    m = _leaf(res, "m")
    assert {e["uid"] for e in m.moved if e["kind"] == "demand"} == {1, 2, 3, 4}
    assert sorted(m.children) == [2, 3, 4]
    assert res.summary()["eliminated_buses"] == 5
    assert not res.loss_demands


def test_slack_rows_are_dropped_with_wide_bands(tmp_path: Path) -> None:
    data = feeder()
    for bus in data["system"]["bus_array"][1:]:
        bus["vmin_pu"], bus["vmax_pu"] = 0.5, 1.5
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    statuses = {r["status"] for leaf in res.leaves for r in leaf.rows}
    assert statuses == {"dropped"}
    assert not res.user_constraints


def test_base_feeder_rows_all_slack_once_anchored_at_the_slack(tmp_path: Path) -> None:
    # w_s = 1 is fixed: every accumulated drop is certified inside the band
    res = eliminate_leaves(as_case(tmp_path, feeder()), _cfg())
    assert not res.user_constraints
    b = _leaf(res, "b")
    vmin = next(r for r in b.rows if r["kind"] == "vmin")
    assert vmin["status"] == "dropped"
    assert vmin["reason"] == "slack by bounds once anchored at bus 1"


def test_kept_rows_become_user_constraints(tmp_path: Path) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder("voltage")), _cfg())
    b = _leaf(res, "b")
    status = {r["kind"]: r["status"] for r in b.rows}
    assert status["vmin"] == "kept"  # drop > 0 can reach the 0.97 p.u. floor
    assert status["vmax"] == "dropped"
    assert status["flow_ab"] == "dropped"
    vmin = next(r for r in b.rows if r["kind"] == "vmin")
    assert vmin["anchor"] == 1
    uc = next(u for u in res.user_constraints if u["uid"] == vmin["uc_uid"])
    assert uc["name"] == "leaf:b:vmin"
    expr = uc["expression"]
    # anchored at the slack after the m collapse: w_s - drop(b) - drop(m) >= 0.97^2
    assert expr.startswith("-bus(1).vsq") and "demand(1).load" in expr
    assert expr.endswith(f"<= {-(0.97**2)!r}")
    assert "generator(2).generation" in expr  # m's branch carries the PV


def test_rating_row_kept_when_it_can_bind(tmp_path: Path) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder("rating")), _cfg())
    b = _leaf(res, "b")
    status = {r["kind"]: r["status"] for r in b.rows}
    assert status["flow_ab"] == "kept"
    expr = next(
        u["expression"] for u in res.user_constraints if u["name"] == "leaf:b:flow_ab"
    )
    assert expr == "demand(1).load <= 1.5"


def test_reversed_branch_orientation(tmp_path: Path) -> None:
    # L3 runs c -> m: P_ab = -P_c, so flow_ba bounds +P_c
    data = feeder()
    data["system"]["line_array"][2]["tmax_ba"] = 0.2
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    c = _leaf(res, "c")
    assert c.leaf_is_a
    assert {r["kind"]: r["status"] for r in c.rows}["flow_ba"] == "kept"
    expr = next(
        u["expression"] for u in res.user_constraints if u["name"] == "leaf:c:flow_ba"
    )
    assert expr == "demand(2).load - generator(2).generation <= 0.2"


def test_mva_polygon_row_kept(tmp_path: Path) -> None:
    data = feeder()
    data["system"]["line_array"][1].update(tmax_ab=1.9, tmax_ba=1.9)
    data["options"]["model_options"]["mva_polygon_inscribed"] = True
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    kept = {r["kind"] for r in _leaf(res, "b").rows if r["status"] == "kept"}
    assert "mva_1" in kept  # P and Q together exceed the inscribed rating


def test_no_polygon_when_sides_below_three(tmp_path: Path) -> None:
    data = feeder()
    data["options"]["model_options"]["mva_polygon_sides"] = 0
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    assert not any(r["kind"].startswith("mva") for r in _leaf(res, "b").rows)


def test_unrated_branch_has_no_rating_rows(tmp_path: Path) -> None:
    data = feeder()
    for key in ("tmax_ab", "tmax_ba"):
        del data["system"]["line_array"][1][key]
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    kinds = {r["kind"] for r in _leaf(res, "b").rows}
    assert kinds == {"vmin", "vmax"}


def test_one_way_rating_polygon(tmp_path: Path) -> None:
    data = feeder()
    del data["system"]["line_array"][1]["tmax_ba"]
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    kinds = {r["kind"] for r in _leaf(res, "b").rows}
    assert "mva_0" in kinds and "flow_ba" not in kinds


def test_qgen_leaf_row_uses_qgen(tmp_path: Path) -> None:
    data = feeder()
    pv = data["system"]["generator_array"][1]
    del pv["power_factor"]
    pv.update(qmin=-0.5, qmax=0.5)
    data["system"]["bus_array"][3]["vmax_pu"] = 1.0
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    exprs = [
        u["expression"] for u in res.user_constraints if u["name"] == "leaf:c:vmax"
    ]
    assert exprs and "generator(2).qgen" in exprs[0]


def test_unbounded_qgen_keeps_rows(tmp_path: Path) -> None:
    data = feeder()
    pv = data["system"]["generator_array"][1]
    del pv["power_factor"]
    pv["qmax"] = 0.5  # qmin unset: unbounded below
    data["system"]["bus_array"][3].update(vmin_pu=0.5, vmax_pu=1.5)
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    c = _leaf(res, "c")
    assert {r["kind"]: r["status"] for r in c.rows}["vmin"] == "kept"


def test_max_row_terms_stops_the_collapse(tmp_path: Path) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder("voltage")), _cfg(max_row_terms=3))
    assert "m" not in [leaf.bus_name for leaf in res.leaves]
    assert "kept row exceeds max_row_terms" in res.skipped.values()
    # rows anchored at the surviving m are still emitted
    assert any("bus(2).vsq" in u["expression"] for u in res.user_constraints)


def test_max_rounds(tmp_path: Path) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder()), _cfg(max_rounds=1))
    assert [leaf.bus_name for leaf in res.leaves] == ["b", "c", "f"]
    assert res.n_rounds == 1


def test_dry_run_keeps_the_case(tmp_path: Path) -> None:
    case = as_case(tmp_path, feeder())
    res = eliminate_leaves(case, _cfg(), dry_run=True)
    assert res.case is case
    assert len(case.array("bus_array")) == 6
    mapping = res.mapping("keep_lossy")
    assert mapping["format"] == "gtopt_leaf_elimination/1"
    assert mapping["block_duration"] == {"1": 1.0, "2": 2.0}
    assert len(mapping["leaves"]) == 5
    json.dumps(mapping)  # serialisable


# ---------------------------------------------------------------------------
# untouchable buses
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("mutate", "bus", "reason"),
    [
        (
            lambda d: d["system"].update(
                capacitor_array=[{"uid": 1, "name": "cap", "bus": "b", "capacity": 1}]
            ),
            3,
            "hosts capacitor_array",
        ),
        (lambda d: d["system"]["bus_array"][2].update(voltage=110), 3, "HV bus"),
        (lambda d: d["system"]["bus_array"][2].update(type="head"), 3, "role head"),
        (
            lambda d: d["system"]["bus_array"][2].update(shunt_q=1.0),
            3,
            "bus field shunt_q",
        ),
        (
            lambda d: d["system"].update(
                user_constraint_array=[
                    {"uid": 1, "name": "u", "expression": "bus('b').vsq >= 0.9"}
                ]
            ),
            3,
            "user constraint",
        ),
        (
            lambda d: d["system"]["demand_array"][0].update(forced=True),
            3,
            "demand field forced",
        ),
        (
            lambda d: d["system"]["demand_array"][0].update(lmax="d1.parquet"),
            3,
            "demand schedule from a file",
        ),
        (
            lambda d: d["system"]["demand_array"][0].update(lmax=[[1.0]]),
            3,
            "demand schedule shape",
        ),
        (
            lambda d: d["system"]["generator_array"][1].update(vset=1.0),
            4,
            "generator field vset",
        ),
        (
            lambda d: d["system"]["generator_profile_array"][0].update(scale=2),
            4,
            "generator profile fields",
        ),
        (
            lambda d: d["system"].update(
                reserve_provision_array=[{"uid": 1, "name": "rp", "generator": "pv1"}]
            ),
            4,
            "generator referenced by another element",
        ),
        (
            lambda d: d["system"].update(
                demand_profile_array=[{"uid": 1, "name": "dp", "demand": "d1"}]
            ),
            3,
            "demand referenced by another element",
        ),
        (
            lambda d: d["system"]["generator_array"][1].pop("capacity"),
            4,
            "generator profile without capacity",
        ),
        (
            lambda d: d["system"]["generator_profile_array"][0].update(
                profile=[[0.2, 0.9]]
            ),
            4,
            "generator schedule shape",
        ),
        (
            lambda d: d["system"]["generator_profile_array"][0].update(
                profile="pv.parquet"
            ),
            4,
            "generator profile shape",
        ),
    ],
)
def test_untouchable_reasons(tmp_path: Path, mutate, bus: int, reason: str) -> None:  # type: ignore[no-untyped-def]
    data = feeder()
    mutate(data)
    res = eliminate_leaves(as_case(tmp_path, data), _cfg(), dry_run=True)
    assert res.untouchable[bus] == reason
    assert bus not in {leaf.bus_uid for leaf in res.leaves}


def test_protected_reference_and_boundary(tmp_path: Path) -> None:
    data = feeder()
    data["options"]["model_options"]["ldf_voltage_max"] = 25.0
    data["system"]["bus_array"][4]["network_model"] = "dc"  # e in the DC zone
    res = eliminate_leaves(
        as_case(tmp_path, data), _cfg(protected_buses=frozenset({"b"})), dry_run=True
    )
    assert res.untouchable[1] == "reference bus"
    assert res.untouchable[3] == "protected"
    assert res.untouchable[5] == "DC zone"
    assert res.untouchable[6] == "boundary (adjacent to the DC zone)"
    assert res.untouchable[2] == "boundary (adjacent to the DC zone)"


def test_dc_junction_is_not_used(tmp_path: Path) -> None:
    data = feeder()
    data["options"]["model_options"]["ldf_voltage_max"] = 25.0
    data["system"]["bus_array"][1]["voltage"] = 66.0  # m: DC zone by voltage
    res = eliminate_leaves(as_case(tmp_path, data), _cfg(), dry_run=True)
    assert res.untouchable[2] == "DC zone"
    assert res.untouchable[3] == "boundary (adjacent to the DC zone)"


def test_line_reasons_skip_the_leaf(tmp_path: Path) -> None:
    data = feeder()
    data["system"]["line_array"][1]["tap_ratio_max"] = 1.05
    data["system"]["line_array"][4]["resistance"] = [[0.5, 0.5]]
    data["system"]["line_array"][2]["tmax_ab"] = "l3.parquet"
    data["system"]["user_constraint_array"] = [
        {"uid": 1, "name": "u", "expression": "line(4).flow <= 9"}
    ]
    res = eliminate_leaves(as_case(tmp_path, data), _cfg(), dry_run=True)
    assert res.skipped[3] == "line field tap_ratio_max"
    assert res.skipped[6] == "impedance schedule"
    assert res.skipped[4] == "loss model: schedule from a file"


def test_bad_options_and_refs(tmp_path: Path) -> None:
    bad = [
        ("network_model", "dc", "network_model"),
        ("use_single_bus", True, "use_single_bus"),
        ("ldf_radiality", True, "ldf_radiality"),
        ("ldf_q_loss_segments", 2, "ldf_q_loss_segments"),
        ("line_impedance_units", "pu", "per-unit"),
    ]
    for key, value, match in bad:
        data = feeder()
        data["options"]["model_options"][key] = value
        with pytest.raises(ValueError, match=match):
            eliminate_leaves(as_case(tmp_path, data), _cfg())
    data = feeder()
    data["system"]["user_constraint_file"] = "x.pampl"
    with pytest.raises(ValueError, match="user_constraint_file"):
        eliminate_leaves(as_case(tmp_path, data), _cfg())
    data = feeder()
    data["system"]["user_constraint_array"] = [
        {"uid": 1, "name": "u", "expression": "sum(line(all).flow) <= 3"}
    ]
    with pytest.raises(ValueError, match="iterates"):
        eliminate_leaves(as_case(tmp_path, data), _cfg())
    data = feeder()
    data["system"]["demand_array"][0]["bus"] = "nowhere"
    with pytest.raises(ValueError, match="unknown bus"):
        eliminate_leaves(as_case(tmp_path, data), _cfg())


# ---------------------------------------------------------------------------
# loss policies
# ---------------------------------------------------------------------------


def test_keep_lossy_skips_lossy_branches(tmp_path: Path) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder(lossy=True)), _cfg())
    assert not res.leaves
    assert set(res.skipped.values()) == {"lossy branch"}


def test_keep_lossy_takes_lossless_lines_of_a_lossy_case(tmp_path: Path) -> None:
    data = feeder(lossy=True)
    data["system"]["line_array"][1]["use_line_losses"] = False
    res = eliminate_leaves(as_case(tmp_path, data), _cfg())
    assert [leaf.bus_name for leaf in res.leaves] == ["b"]


def test_booked_expected_books_the_pwl_loss(tmp_path: Path) -> None:
    res = eliminate_leaves(
        as_case(tmp_path, feeder(lossy=True)), _cfg("booked_expected")
    )
    assert len(res.loss_demands) == 5
    b = _leaf(res, "b")
    model = LossModel.from_dict(b.loss["model"])
    assert model.kind == "pwl" and model.segments == 4
    assert b.loss["expected_flow"] == [1.0, 2.0]
    # b withdraws: L2 sends f with f - loss(f) = withdrawal (segment 1 of
    # 4 over 10 MW, slope c = R/V²·2.5 = 0.025): f = w / (1 - c)
    assert b.loss["booked"] == pytest.approx([0.025 * 1.0 / 0.975, 0.025 * 2.0 / 0.975])
    assert b.loss["booked"] == pytest.approx(
        [model.branch_loss(1.0), model.branch_loss(2.0)]
    )
    assert b.loss["booked"][0] > model.loss(1.0)
    c = _leaf(res, "c")
    assert c.loss["expected_flow"] == pytest.approx([0.3 - 0.3, 0.3 - 1.35])
    dem = next(d for d in res.case.array("demand_array") if d["name"] == "leafloss:L2")
    assert dem["forced"] is True and dem["bus"] == "s"
    assert dem["lmax"] == [b.loss["booked"]]
    # m's expected flow carries its children's booked losses
    m = _leaf(res, "m")
    children_loss = sum(np.array(_leaf(res, n).loss["booked"]) for n in "bcfe")
    own = np.array([1.0 + 0.3 + 0.5 + 0.4 - 0.3, 2.0 + 0.3 + 0.6 + 0.4 - 1.35])
    assert m.loss["expected_flow"] == pytest.approx(list(own + children_loss))


def test_booked_expected_needs_an_expected_flow(tmp_path: Path) -> None:
    data = feeder(lossy=True)
    data["system"]["generator_profile_array"] = []
    res = eliminate_leaves(as_case(tmp_path, data), _cfg("booked_expected"))
    assert res.skipped[4] == "no expected flow (dispatchable generator)"


def test_drop_policy_is_a_model_change(tmp_path: Path) -> None:
    data = feeder(lossy=True)
    data["system"]["line_array"][1]["loss_pwl_layout"] = "tangent"
    res = eliminate_leaves(as_case(tmp_path, data), _cfg("drop"))
    assert len(res.leaves) == 5 and not res.loss_demands
    mapping = res.mapping("drop")
    assert mapping["model_change"] is True
    assert _leaf(res, "b").loss["unsupported"] == "loss_pwl_layout 'tangent'"
    res2 = eliminate_leaves(as_case(tmp_path, data), _cfg("booked_expected"))
    assert res2.skipped[3] == "loss model: loss_pwl_layout 'tangent'"


def test_multi_stage_and_scenario_schedules(tmp_path: Path) -> None:
    data = feeder(lossy=True)
    data["simulation"] = {
        "block_array": [{"uid": i, "duration": 1} for i in range(1, 4)],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 2},
            {"uid": 2, "first_block": 2, "count_block": 1},
        ],
        "scenario_array": [
            {"uid": 1, "probability_factor": 3},
            {"uid": 2, "probability_factor": 1},
        ],
    }
    sys_ = data["system"]
    sys_["demand_array"][0]["lmax"] = [[1.0, 2.0], [1.5]]
    sys_["demand_array"][2]["lmax"] = [[0.5, 0.6], [0.7]]
    sys_["generator_array"][1]["capacity"] = [1.5, 1.0]
    sys_["generator_profile_array"][0]["profile"] = [
        [[0.2, 0.9], [0.4]],
        [[0.6, 0.1], [0.0]],
    ]
    res = eliminate_leaves(as_case(tmp_path, data), _cfg("booked_expected"))
    c = _leaf(res, "c")
    pv = [0.75 * 0.3 + 0.25 * 0.9, 0.75 * 1.35 + 0.25 * 0.15, 0.75 * 0.4]
    assert c.loss["expected_flow"] == pytest.approx([0.3 - x for x in pv])
    dem = next(d for d in res.case.array("demand_array") if d["name"] == "leafloss:L2")
    assert [len(row) for row in dem["lmax"]] == [2, 1]


# ---------------------------------------------------------------------------
# loss model mirror
# ---------------------------------------------------------------------------


def test_sending_flow_inverts_the_receiver_loss() -> None:
    pwl = LossModel(kind="pwl", r_over_v2=0.01, fmax=10.0, segments=4)
    for d in (0.0, 0.3, 2.4, 2.5, 4.0, 7.0, 9.0):
        f = pwl.sending_flow(d)
        assert f - pwl.loss(f) == pytest.approx(d, abs=1e-12)
        assert f >= d
    # segment 1: slope 0.025, f = d / 0.975
    assert pwl.sending_flow(1.0) == pytest.approx(1.0 / 0.975)
    # past the envelope the loss is flat at R·fmax²/V² = 1.0
    assert pwl.sending_flow(20.0) == pytest.approx(21.0)
    assert pwl.sending_flow(-1.0) == 0.0
    lin = LossModel(kind="linear", lossfactor=0.2)
    assert lin.sending_flow(4.0) == pytest.approx(5.0)
    assert LossModel(kind="none").sending_flow(3.0) == 3.0
    with pytest.raises(ValueError, match="lossfactor"):
        LossModel(kind="linear", lossfactor=1.0).sending_flow(1.0)
    with pytest.raises(ValueError, match="slope"):
        LossModel(kind="pwl", r_over_v2=1.0, fmax=2.0, segments=2).sending_flow(1.0)


def test_branch_loss_by_leaf_direction() -> None:
    pwl = LossModel(kind="pwl", r_over_v2=0.01, fmax=10.0, segments=4)
    # withdrawing leaf: the junction sends the loss too
    assert pwl.flow_to_leaf(1.0) == pytest.approx(1.0 / 0.975)
    assert pwl.branch_loss(1.0) == pytest.approx(pwl.loss(1.0 / 0.975))
    # injecting leaf: it is the sending end, its injection is the flow
    assert pwl.flow_to_leaf(-1.05) == -1.05
    assert pwl.branch_loss(-1.05) == pytest.approx(pwl.loss(1.05))
    assert pwl.branch_loss(0.0) == 0.0


def test_loss_allocation_other_than_receiver_is_unsupported() -> None:
    line = {"voltage": 10.0, "resistance": 1.0}
    assert line_loss_model(
        {**line, "loss_allocation_mode": "receiver"}, {}, 10.0
    ).kind == ("pwl")
    for bad_line, bad_mo in [
        ({**line, "loss_allocation_mode": "sender"}, {}),
        (line, {"loss_allocation_mode": "split"}),
    ]:
        with pytest.raises(UnsupportedLossModel, match="loss_allocation_mode"):
            line_loss_model(bad_line, bad_mo, 10.0)


def test_resolve_mode_precedence() -> None:
    assert resolve_mode({}, {}) == "piecewise"  # compiled default adaptive
    assert resolve_mode({}, {"use_line_losses": False}) == "none"
    assert resolve_mode({"use_line_losses": False}, {}) == "none"
    assert resolve_mode({"line_losses_mode": "linear"}, {}) == "linear"
    assert (
        resolve_mode({"use_line_losses": True}, {"use_line_losses": False})
        == "piecewise"
    )
    assert resolve_mode(
        {"use_line_losses": True}, {"line_losses_mode": "bidirectional"}
    ) == ("bidirectional")
    mo = {"line_losses_mode": "linear", "line_losses_override": True}
    assert resolve_mode({"line_losses_mode": "piecewise"}, mo) == "linear"
    assert resolve_mode({}, {"line_losses_mode": "dynamic"}) == "piecewise"


def test_line_loss_model_fallbacks() -> None:
    line = {"voltage": 10.0, "resistance": 1.0}
    assert line_loss_model(line, {"use_line_losses": False}, 10.0).kind == "none"
    pwl = line_loss_model(line, {"loss_segments": 4}, 10.0)
    assert (pwl.kind, pwl.segments, pwl.r_over_v2) == ("pwl", 4, 0.01)
    # chord of the parabola at a breakpoint is exact
    assert pwl.loss(5.0) == pytest.approx(0.01 * 25.0)
    assert pwl.loss(-5.0) == pytest.approx(0.25)
    assert pwl.loss(0.0) == 0.0
    assert line_loss_model(line, {"loss_segments": 0}, 10.0).kind == "none"
    lin = line_loss_model(line, {"loss_segments": 1}, 10.0)
    assert (lin.kind, lin.lossfactor) == ("linear", pytest.approx(0.1))
    assert lin.loss(-2.0) == pytest.approx(0.2)
    lf = line_loss_model(
        {**line, "lossfactor": 0.03}, {"line_losses_mode": "linear"}, 10.0
    )
    assert lf.lossfactor == 0.03
    assert line_loss_model({**line, "resistance": 0.0}, {}, 10.0).kind == "none"
    assert line_loss_model(
        {**line, "resistance": 0.0, "lossfactor": 0.02}, {}, 10.0
    ).kind == ("linear")
    assert LossModel(kind="none").loss(3.0) == 0.0
    for bad_line, bad_mo, fmax, match in [
        (
            line,
            {"line_losses_mode": "tangent_signed_flow"},
            10.0,
            "tangent_signed_flow",
        ),
        ({**line, "loss_envelope": 5.0}, {}, 10.0, "loss_envelope"),
        ({"resistance": 1.0}, {}, 10.0, "voltage"),
        ({**line, "resistance": [[1.0]]}, {}, 10.0, "resistance"),
        ({**line, "lossfactor": [[1.0]]}, {}, 10.0, "lossfactor"),
        (line, {}, math.inf, "unrated"),
    ]:
        with pytest.raises(UnsupportedLossModel, match=match):
            line_loss_model(bad_line, bad_mo, fmax)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def test_cli_leaf_eliminate(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    src = write_case(tmp_path / "f.json", feeder(lossy=True))
    out = tmp_path / "f.red.json"
    with pytest.raises(SystemExit) as exc:
        cli.main(
            [
                "leaf-eliminate",
                str(src),
                "-o",
                str(out),
                "--leaf-loss-policy",
                "booked_expected",
                "--protect-bus",
                "e",
            ]
        )
    assert exc.value.code == 0
    data = json.loads(out.read_text(encoding="utf-8"))
    assert {b["name"] for b in data["system"]["bus_array"]} == {"s", "m", "e"}
    mapping = json.loads((tmp_path / "f.red.leafmap.json").read_text(encoding="utf-8"))
    assert mapping["loss_policy"] == "booked_expected"
    err = capsys.readouterr().err
    assert '"buses": "6 -> 3"' in err


def test_cli_dry_run_and_errors(tmp_path: Path) -> None:
    src = write_case(tmp_path / "f.json", feeder())
    with pytest.raises(SystemExit) as exc:
        cli.main(
            [
                "leaf-eliminate",
                str(src),
                "--leaf-loss-policy",
                "keep_lossy",
                "--dry-run",
            ]
        )
    assert exc.value.code == 0
    assert not (tmp_path / "f.leaves.json").exists()
    assert (tmp_path / "f.leaves.leafmap.json").exists()
    with pytest.raises(SystemExit) as exc:
        cli.main(["leaf-eliminate", str(src)])  # policy is required
    assert exc.value.code == 2
    bad = copy.deepcopy(feeder())
    bad["options"]["model_options"]["network_model"] = "dc"
    with pytest.raises(SystemExit) as exc:
        cli.main(
            [
                "leaf-eliminate",
                str(write_case(tmp_path / "g.json", bad)),
                "--leaf-loss-policy",
                "drop",
            ]
        )
    assert exc.value.code == 1
