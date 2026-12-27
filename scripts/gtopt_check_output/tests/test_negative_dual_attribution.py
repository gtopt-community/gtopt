# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A (KVL angular coupling) / B (other) attribution of negative bus duals.

Synthetic outputs of a 3-bus loop (Kirschen & Strbac style): a cheap unit
at b1, an expensive one at b3 with the load, and the b2-b3 line binding.
With equal reactances the empty bus b2 prices at -80 $/MWh -- KVL
coupling, no generator involved.
"""

from __future__ import annotations

import copy
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_check_output import _negative_dual_attribution as na
from gtopt_check_output._price_tol import PriceTol
from gtopt_check_output._checks import check_negative_duals, run_all_checks

# Two blocks: block 1 (1 h) has the negative b2; block 2 (3 h) does not.
_T = {"scenario": [1, 1], "stage": [1, 1], "block": [1, 2]}

_PLANNING: dict[str, Any] = {
    "options": {"model_options": {"use_kirchhoff": True}},
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 3.0}],
    },
    "system": {
        "bus_array": [
            {"uid": 1, "name": "b1"},
            {"uid": 2, "name": "b2"},
            {"uid": 3, "name": "b3"},
        ],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10.0},
            {"uid": 3, "name": "g3", "bus": "b3", "gcost": 100.0},
        ],
        "line_array": [
            {"uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2", "tmax": 500},
            {
                "uid": 2,
                "name": "l2_3",
                "bus_a": "b2",
                "bus_b": "b3",
                "tmax_ab": 50.0,
                "tmax_ba": 50.0,
            },
            {"uid": 3, "name": "l1_3", "bus_a": 1, "bus_b": 3, "tmax": 500},
        ],
    },
}


def _write(results: Path, stem: str, data: dict) -> None:
    part = results / f"{stem}.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    pd.DataFrame({**_T, **data}).to_parquet(part / "part.parquet", index=False)


def _loop(tmp_path: Path, *, flow_cost: bool = True, flow: bool = True) -> Path:
    res = tmp_path / "results"
    _write(
        res,
        "Bus/balance_dual",
        {"uid:1": [10.0, 10.0], "uid:2": [-80.0, 10.0], "uid:3": [100.0, 10.0]},
    )
    if flow:
        _write(
            res,
            "Line/flow_sol",
            {"uid:1": [50.0, 10.0], "uid:2": [50.0, 10.0], "uid:3": [100.0, 20.0]},
        )
    if flow_cost:
        _write(
            res,
            "Line/flow_cost",
            {"uid:1": [0.0, 0.0], "uid:2": [-270.0, 0.0], "uid:3": [0.0, 0.0]},
        )
    _write(
        res, "Generator/generation_sol", {"uid:1": [150.0, 30.0], "uid:3": [150.0, 0.0]}
    )
    return res


def _planning(**system: Any) -> dict:
    plan = copy.deepcopy(_PLANNING)
    for key, rows in system.items():
        plan["system"].setdefault(key, []).extend(rows)
    return plan


def test_kvl_loop_is_class_a(tmp_path: Path) -> None:
    attr = na.compute_negative_dual_attribution(_loop(tmp_path), _PLANNING)
    assert attr["status"] == "OK"
    assert attr["neg_cells"] == 1
    assert attr["classes"]["A"]["cells"] == 1
    assert attr["classes"]["A"]["buses"] == ["b2"]
    assert attr["classes"]["B"]["cells"] == 0
    assert attr["a_lines"] == [{"uid": 2, "name": "l2_3", "cells": 1}]
    assert attr["congestion_basis"] == "limit duals + flow at tmax"
    assert "Line/flow_cost" in attr["streams_used"]
    assert "theta" in attr["not_written"][0]
    lines = na.format_attribution_lines(attr)
    assert lines[0].startswith("negative duals A (KVL angular coupling")
    assert "l2_3 (1)" in lines[0]
    assert lines[1].startswith("negative duals B (other, actionable): 0")
    assert len(lines) == 2


def test_must_run_at_negative_bus_is_class_b(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    _write(
        res, "Generator/generation_sol", {"uid:1": [150.0, 0.0], "uid:2": [20.0, 0.0]}
    )
    plan = _planning(
        generator_array=[
            {"uid": 2, "name": "g2", "bus": "b2", "gcost": 5.0, "pmin": 20.0}
        ]
    )
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["classes"]["B"]["cells"] == 1
    assert attr["classes"]["A"]["cells"] == 0
    assert attr["classes"]["B"]["kvl_also"] == 1
    cause = attr["b_causes"][0]
    assert (cause["kind"], cause["element"]) == (na.KIND_MUST_RUN, "generator g2")
    assert cause["min_dual"] == pytest.approx(-80.0)
    assert cause["buses"] == ["b2"]
    text = na.format_attribution_lines(attr)[1]
    assert "must-run / pmin generator g2 (1)" in text
    assert "1 of them also KVL-coupled" in text


@pytest.mark.parametrize(
    ("gen", "extra", "kind", "element"),
    [
        ({"gcost": -5.0}, {}, na.KIND_NEG_COST, "generator g2"),
        (
            {"gcost": 0.0},
            {"converter_array": [{"uid": 1, "generator": "g2", "battery": "bat"}]},
            na.KIND_STORAGE,
            "generator g2",
        ),
        (
            {"gcost": 1.0},
            {
                "reserve_zone_array": [{"uid": 7, "name": "z7"}],
                "reserve_provision_array": [
                    {"uid": 1, "generator": "g2", "reserve_zones": ["z7", "nope"]},
                    {"uid": 2, "generator": "ghost", "reserve_zones": ["z7"]},
                ],
            },
            na.KIND_RESERVE,
            "generator g2 (zone z7)",
        ),
    ],
)
def test_generator_kinds(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    tmp_path: Path, gen: dict, extra: dict, kind: str, element: str
) -> None:
    res = _loop(tmp_path)
    _write(res, "Generator/generation_sol", {"uid:2": [20.0, 0.0]})
    _write(res, "ReserveZone/urequirement_dual", {"uid:7": [3.0, 0.0]})
    plan = _planning(
        generator_array=[{"uid": 2, "name": "g2", "bus": "b2", **gen}], **extra
    )
    attr = na.compute_negative_dual_attribution(res, plan)
    assert [(c["kind"], c["element"]) for c in attr["b_causes"]] == [(kind, element)]


@pytest.mark.parametrize(
    ("gen", "system", "kind"),
    [
        ({}, {}, na.KIND_FORCED),
        ({"pmin": 10.0}, {}, na.KIND_FORCED),
        ({"pmin": [[20.0, 0.0]]}, {}, na.KIND_MUST_RUN),
        (
            {},
            {
                "commitment_array": [
                    {"uid": 1, "generator": "g2", "pmin": 20.0},
                    {"uid": 2, "generator": "ghost", "pmin": 20.0},
                ]
            },
            na.KIND_MUST_RUN,
        ),
    ],
)
def test_must_run_only_at_the_minimum_output(
    tmp_path: Path, gen: dict, system: dict, kind: str
) -> None:
    res = _loop(tmp_path)
    _write(res, "Generator/generation_sol", {"uid:2": [20.0, 0.0]})
    plan = _planning(
        generator_array=[{"uid": 2, "name": "g2", "bus": "b2", **gen}], **system
    )
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["b_causes"][0]["kind"] == kind


@pytest.mark.parametrize("workers", [1, 2])
def test_user_constraint_on_a_looped_flow_is_class_a(
    tmp_path: Path, workers: int
) -> None:
    """The row that sets the price at b2 limits the flow of l1_3; no line
    is at its own limit."""
    res = tmp_path / "results"
    prices = {"uid:1": [10.0, 10.0], "uid:2": [-80.0, 10.0], "uid:3": [100.0, 10.0]}
    flows = {"uid:1": [1.0, 1.0], "uid:2": [1.0, 1.0], "uid:3": [40.0, 1.0]}
    for scene in (0, 1):
        for stem, data in (
            ("Bus/balance_dual", prices),
            ("Line/flow_sol", flows),
            ("UserConstraint/constraint_dual", {"uid:5": [-90.0, 0.0]}),
            ("Flowgate/flow_dual", {"uid:5": [-10.0, 0.0]}),
        ):
            part = res / f"{stem}.parquet" / f"scene={scene}" / "phase=0"
            part.mkdir(parents=True)
            pd.DataFrame({**_T, "scenario": scene + 1, **data}).to_parquet(
                part / "part.parquet", index=False
            )
    plan = _planning(
        user_constraint_array=[
            {"uid": 5, "name": "n1", "expression": "line('l1_3').flow <= 40"},
            {"uid": 6, "name": "other", "expression": "line('nope').flow <= 40"},
        ],
        flowgate_array=[
            {"uid": 5, "name": "gate", "lines": ["l1_3"], "max_flow": 40},
            {"uid": 6, "name": "other", "lines": ["nope"]},
        ],
    )
    attr = na.compute_negative_dual_attribution(res, plan, workers=workers)
    assert attr["classes"]["A"]["cells"] == 2
    assert attr["a_user_constraints"] == [{"uid": 5, "name": "n1", "cells": 2}]
    assert attr["a_flowgates"] == [{"uid": 5, "name": "gate", "cells": 2}]
    text = na.format_attribution_lines(attr)[0]
    assert "user constraints on looped flows: n1 (2)" in text
    assert "flowgates on looped flows: gate (2)" in text


def test_flowgate_with_a_line_at_the_bus(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    _write(res, "Flowgate/flow_dual", {"uid:1": [2.0, 0.0]})
    plan = _planning(flowgate_array=[{"uid": 1, "name": "gate", "lines": ["l1_2"]}])
    attr = na.compute_negative_dual_attribution(res, plan)
    assert [(c["kind"], c["element"]) for c in attr["b_causes"]] == [
        (na.KIND_FLOWGATE, "gate")
    ]


@pytest.mark.parametrize(
    ("dual", "kind"), [(1.5, na.KIND_RESERVE), (0.0, na.KIND_FORCED)]
)
def test_output_min_of_a_reserve(tmp_path: Path, dual: float, kind: str) -> None:
    """No requirement dual is written: the range row of the provision
    alone tells what holds the unit."""
    res = _loop(tmp_path)
    _write(res, "Generator/generation_sol", {"uid:2": [20.0, 0.0]})
    _write(res, "ReserveProvision/range_lower_dual", {"uid:4": [dual, 0.0]})
    plan = _planning(
        generator_array=[{"uid": 2, "name": "g2", "bus": "b2"}],
        reserve_provision_array=[
            {"uid": 4, "generator": "g2", "output_min": 20.0},
            {"uid": 5, "generator": "ghost"},
        ],
    )
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["b_causes"][0]["kind"] == kind


def test_reserve_zone_not_binding_is_plain_must_run(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    _write(res, "Generator/generation_sol", {"uid:2": [20.0, 0.0]})
    _write(res, "ReserveZone/urequirement_dual", {"uid:7": [0.0, 4.0]})
    plan = _planning(
        generator_array=[{"uid": 2, "name": "g2", "bus": "b2", "pmin": 20}],
        reserve_zone_array=[{"uid": 7, "name": "z7"}],
        reserve_provision_array=[{"uid": 1, "generator": 2, "reserve_zones": [7]}],
    )
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["b_causes"][0]["kind"] == na.KIND_MUST_RUN


def test_battery_discharge_is_storage(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    _write(res, "Battery/fout_sol", {"uid:4": [5.0, 0.0]})
    plan = _planning(battery_array=[{"uid": 4, "name": "bat", "bus": "b2"}])
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["b_causes"][0]["kind"] == na.KIND_STORAGE
    assert attr["b_causes"][0]["element"] == "battery bat"


def test_user_constraint_tied_to_bus(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    _write(
        res,
        "UserConstraint/constraint_dual",
        {"uid:1": [2.0, 0.0], "uid:2": [9.0, 0.0]},
    )
    plan = _planning(
        battery_array=[{"uid": 4, "name": "bat", "bus": "b2"}],
        demand_array=[{"uid": 1, "name": "d2", "bus": "b2"}, {"uid": 2, "bus": "zz"}],
        user_constraint_array=[
            {"uid": 1, "name": "uc_flow", "expression": "line('l1_2').flow <= 10"},
            {
                "uid": 2,
                "name": "uc_far",
                "expression": "generator('g3').generation <= 9",
            },
            {"uid": 3, "name": "uc_none", "expression": "foo('x').y <= 1"},
        ],
    )
    net = na.resolve_network(plan)
    assert set(net.ucs) == {1, 2}
    attr = na.compute_negative_dual_attribution(res, plan)
    assert [(c["kind"], c["element"]) for c in attr["b_causes"]] == [
        (na.KIND_USER, "uc_flow")
    ]
    assert attr["classes"]["B"]["cells"] == 1


def test_user_constraint_refs_every_class() -> None:
    plan = _planning(
        battery_array=[{"uid": 4, "name": "bat", "bus": "b2"}],
        demand_array=[{"uid": 1, "name": "d1", "bus": "b1"}],
        converter_array=[
            {"uid": 9, "name": "cv", "generator": "g1"},
            {"uid": 10, "generator": "ghost"},
        ],
        user_constraint_array=[
            {"uid": 1, "expression": "battery('bat').energy <= 1"},
            {"uid": 2, "expression": "demand('d1').load <= 1"},
            {"uid": 3, "expression": 'converter("cv").x <= 1'},
            {"uid": 4, "expression": "bus('b3').theta <= 1"},
        ],
    )
    ucs = na.resolve_network(plan).ucs
    assert {u: set(b) for u, (_, b) in ucs.items()} == {
        1: {2},
        2: {1},
        3: {1},
        4: {3},
    }
    assert ucs[1][0] == "uid:1"


def test_loss_segments_without_kvl(tmp_path: Path) -> None:
    # Radial 2-bus system: no loop, so no A; the incident line books a loss.
    res = tmp_path / "results"
    _write(res, "Bus/balance_dual", {"uid:1": [10.0, 10.0], "uid:2": [-3.0, 10.0]})
    _write(res, "Line/flow_sol", {"uid:1": [80.0, 0.0]})
    _write(res, "Line/flow_cost", {"uid:1": [-5.0, 0.0]})
    _write(res, "Line/loss_sol", {"uid:1": [2.0, 0.0]})
    plan = {
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
            "line_array": [
                {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2", "tmax": 80}
            ],
        }
    }
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["classes"]["B"]["cells"] == 1
    assert attr["b_causes"][0]["kind"] == na.KIND_LOSS
    assert attr["b_causes"][0]["element"] == "line l12"
    assert attr["a_lines"] == []
    assert attr["congestion_basis"] == "n/a"


def test_radial_without_cause_is_unattributed(tmp_path: Path) -> None:
    res = tmp_path / "results"
    _write(res, "Bus/balance_dual", {"uid:1": [10.0, 10.0], "uid:2": [-3.0, 10.0]})
    plan = {
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
            "line_array": [{"uid": 1, "bus_a": 1, "bus_b": 2}],
        }
    }
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["classes"]["unattributed"]["cells"] == 1
    lines = na.format_attribution_lines(attr)
    assert lines[2].startswith("negative duals unattributed: 1")
    assert "(buses: b2)" in lines[2]


def test_kirchhoff_off_never_class_a(tmp_path: Path) -> None:
    plan = copy.deepcopy(_PLANNING)
    plan["options"]["model_options"]["use_single_bus"] = True
    attr = na.compute_negative_dual_attribution(_loop(tmp_path), plan)
    assert attr["classes"]["A"]["cells"] == 0
    assert attr["classes"]["unattributed"]["cells"] == 1
    assert "Kirchhoff off" in na.format_attribution_lines(attr)[0]


def test_flow_at_tmax_basis_without_limit_duals(tmp_path: Path) -> None:
    attr = na.compute_negative_dual_attribution(
        _loop(tmp_path, flow_cost=False), _PLANNING
    )
    assert attr["classes"]["A"]["cells"] == 1
    assert attr["congestion_basis"] == "flow at tmax (no limit dual written)"


def test_limit_dual_basis_without_flow(tmp_path: Path) -> None:
    attr = na.compute_negative_dual_attribution(_loop(tmp_path, flow=False), _PLANNING)
    assert attr["classes"]["A"]["cells"] == 1
    assert attr["congestion_basis"] == "limit duals"


def test_limit_dual_below_tmax_is_not_congestion(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    # Segment-loss reduced cost on l2_3 below its 50 MW limit.
    _write(res, "Line/flow_sol", {"uid:1": [0.0, 0.0], "uid:2": [20.0, 0.0]})
    attr = na.compute_negative_dual_attribution(res, _PLANNING)
    assert attr["classes"]["A"]["cells"] == 0
    assert attr["classes"]["unattributed"]["cells"] == 1


def test_unknown_tmax_trusts_the_dual(tmp_path: Path) -> None:
    plan = copy.deepcopy(_PLANNING)
    line = plan["system"]["line_array"][1]
    line["tmax_ab"] = line["tmax_ba"] = "tmax.parquet"
    attr = na.compute_negative_dual_attribution(_loop(tmp_path), plan)
    assert attr["classes"]["A"]["cells"] == 1


def test_not_available(tmp_path: Path) -> None:
    attr = na.compute_negative_dual_attribution(tmp_path, _PLANNING)
    assert attr["status"] == "N/A"
    assert not na.format_attribution_lines(attr)
    res = tmp_path / "results"
    _write(res, "Bus/balance_dual", {"uid:1": [1.0, 2.0]})
    assert na.compute_negative_dual_attribution(res, _PLANNING)["status"] == "N/A"


def test_long_layout_and_missing_partition(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    long = res / "Bus" / "balance_dual.parquet" / "scene=0" / "phase=0"
    pd.DataFrame(
        {"block": [1, 1, 2], "uid": [1, 2, 2], "value": [10.0, -80.0, 5.0]}
    ).to_parquet(long / "part.parquet", index=False)
    # A second partition with a negative bus but no line / generator data.
    other = res / "Bus" / "balance_dual.parquet" / "scene=1" / "phase=0"
    other.mkdir(parents=True)
    pd.DataFrame({"block": [1], "uid": [2], "value": [-1.0]}).to_parquet(
        other / "part.parquet", index=False
    )
    attr = na.compute_negative_dual_attribution(res, _PLANNING)
    assert attr["neg_cells"] == 2
    assert attr["classes"]["A"]["cells"] == 1
    assert attr["classes"]["unattributed"]["cells"] == 1


def test_read_negative_cells_fills_time_columns(tmp_path: Path) -> None:
    res = tmp_path / "results"
    part = res / "Bus" / "balance_dual.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True)
    pd.DataFrame({"uid:3": [1.0, -2.0, None]}).to_parquet(
        part / "part.parquet", index=False
    )
    from gtopt_check_output._reader import (  # pylint: disable=import-outside-toplevel
        open_dataset,
    )

    ds = open_dataset(res, "Bus/balance_dual")
    frame = na.read_negative_cells(ds, list(ds.get_fragments()), PriceTol({}, 1e-6))
    assert frame.to_dict("records") == [
        {"scenario": 1, "stage": 1, "block": 1, "uid": 3, "value": -2.0}
    ]


def test_bridges_and_components() -> None:
    edges = {1: (1, 2), 2: (2, 3), 3: (3, 1), 4: (3, 4), 5: (5, 6), 6: (5, 6)}
    assert na._bridges(edges) == {4}  # pylint: disable=protected-access
    comp = na._components({1, 2, 3, 4, 5, 6, 7}, edges)  # pylint: disable=protected-access
    assert comp[1] == comp[4] != comp[5] == comp[6] != comp[7]


def test_kirchhoff_option_sources() -> None:
    on = na._kirchhoff_on  # pylint: disable=protected-access
    assert on({})
    assert not on({"options": {"use_kirchhoff": False}})
    assert not on({"options": {"model_options": {"use_single_bus": True}}})
    assert on({"options": {"model_options": {"use_kirchhoff": None}}})


def test_resolve_network_skips_unusable_rows() -> None:
    net = na.resolve_network(
        {
            "system": {
                "bus_array": [{"uid": 1}],
                "generator_array": [{"uid": 1, "bus": "nowhere"}],
                "line_array": [
                    {"uid": 1, "bus_a": 1, "bus_b": 1},
                    {"uid": 2, "bus_a": 1},
                ],
                "battery_array": [{"uid": 1, "name": "floating"}],
            }
        }
    )
    assert not net.gens
    assert not net.lines
    assert not net.batteries


def test_check_negative_duals_carries_attribution(tmp_path: Path) -> None:
    findings, ind = check_negative_duals(_loop(tmp_path), _PLANNING)
    assert ind["attribution"]["classes"]["A"]["cells"] == 1
    msgs = [f.message for f in findings if f.severity == "WARNING"]
    assert msgs[0].startswith("negative duals: WARN")
    assert msgs[1].startswith("negative price cause: line limit l2_3")
    info = [f.message for f in findings if f.severity == "INFO"]
    assert info[0].startswith("negative price causes: residual p50 ")
    assert info[1].startswith("negative duals A (KVL angular coupling")
    assert info[2].startswith("negative duals B (other, actionable)")
    assert info[3].startswith("negative duals: top 1 bus(es): b2")

    _, ind = check_negative_duals(_loop(tmp_path), _PLANNING, attribution=False)
    assert "attribution" not in ind


def test_run_all_checks_attribution_switch(tmp_path: Path) -> None:
    res = _loop(tmp_path)
    assert "attribution" in run_all_checks(res, _PLANNING).indicators["negative_duals"]
    off = run_all_checks(res, _PLANNING, neg_dual_attribution=False)
    assert "attribution" not in off.indicators["negative_duals"]


def test_evidence_outside_the_negative_cell_is_ignored(tmp_path: Path) -> None:
    res = _loop(tmp_path, flow_cost=False, flow=False)
    # g2 produces and the UC binds only in block 2, where b2 is positive;
    # the battery stream has no column of the planning battery.
    _write(res, "Generator/generation_sol", {"uid:2": [0.0, 20.0]})
    _write(res, "UserConstraint/constraint_dual", {"uid:1": [0.0, 3.0]})
    _write(res, "Battery/fout_sol", {"uid:99": [5.0, 5.0]})
    plan = _planning(
        generator_array=[{"uid": 2, "name": "g2", "bus": "b2"}],
        battery_array=[{"uid": 4, "name": "bat", "bus": "b2"}],
        demand_array=[{"uid": 3, "bus": "b2"}],
        user_constraint_array=[
            {"uid": 1, "name": "uc", "expression": "demand('3').load <= 1"}
        ],
    )
    attr = na.compute_negative_dual_attribution(res, plan)
    assert attr["b_causes"] == []
    assert attr["classes"]["unattributed"]["cells"] == 1
    assert "Battery/fout_sol" not in attr["streams_used"]
