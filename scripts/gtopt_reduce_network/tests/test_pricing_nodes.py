# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Pricing nodes (Bus.pricing_node, unset = true) in the network reducer.

* ratio reductions rank pricing nodes first (voltage, then injection) and
  always keep the CMg reference (Quillota 220 kV);
* ``retain="pricing-nodes"`` keeps exactly the pricing nodes and moves
  every element to its ``pricing_node`` (else to the retained bus its
  connection bus folds into);
* ``pricing_node`` references never name an eliminated bus.
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from gtopt_reduce_network import load_case
from gtopt_reduce_network._cluster import (
    bus_kv_level,
    has_pricing_metadata,
    is_pricing_node,
    nearest_anchor_busmap,
    pricing_node_uids,
    reference_pricing_node_uids,
    select_anchors,
)
from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_reduce_network.main import main
from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)


def _line(uid: int, a: int, b: int, x: float) -> dict[str, Any]:
    return {
        "uid": uid,
        "name": f"l{a}_{b}",
        "bus_a": a,
        "bus_b": b,
        "reactance": x,
        "tmax_ab": 1000,
        "tmax_ba": 1000,
    }


def _raw(meta: bool = True) -> dict[str, Any]:
    """Five buses: 1 Quillota220 (reference), 2 a bare 220 kV pricing
    node (no injection, degree 2), 5 a 220 kV pricing node with a small
    load; 3 (110 kV, big generator) and 4 (66 kV, big load) are explicit
    non-pricing buses.  g3 is priced at bus 1."""
    buses: list[dict[str, Any]] = [
        {"uid": 1, "name": "Quillota220", "voltage": 220},
        {"uid": 2, "name": "Bare220", "voltage": 220},
        {"uid": 3, "name": "Gen110", "voltage": 110},
        {"uid": 4, "name": "Load066", "voltage": 66},
        {"uid": 5, "name": "Small220", "voltage": 220},
    ]
    gens: list[dict[str, Any]] = [
        {"uid": 1, "name": "g1", "bus": 1, "pmax": 100},
        {"uid": 3, "name": "g3", "bus": 3, "pmax": 500},
    ]
    dems: list[dict[str, Any]] = [
        {"uid": 4, "name": "d4", "bus": 4, "lmax": 400},
        {"uid": 5, "name": "d5", "bus": 5, "lmax": 10},
    ]
    if meta:
        buses[0]["pricing_node_key"] = "QUILLOTA______220"
        buses[1]["pricing_node_key"] = "BARE_________220"
        buses[2]["pricing_node"] = False
        buses[3]["pricing_node"] = False
        buses[4]["pricing_node"] = True
        gens[1]["pricing_node"] = "Quillota220"
        dems[1]["pricing_node"] = 5
    return {
        "options": {},
        "simulation": {},
        "system": {
            "bus_array": buses,
            "generator_array": gens,
            "demand_array": dems,
            "line_array": [
                _line(1, 1, 2, 0.1),
                _line(2, 2, 5, 0.1),
                _line(3, 5, 3, 0.1),
                _line(4, 3, 4, 0.1),
                _line(5, 1, 3, 0.3),
            ],
        },
    }


def _case(meta: bool = True) -> Case:
    case = Case(raw=_raw(meta))
    _index_buses(case)
    return case


def _bus_uids(result_case: Case) -> set[int]:
    return {int(b["uid"]) for b in result_case.array("bus_array")}


def _by_name(case: Case, arr: str) -> dict[str, dict[str, Any]]:
    return {str(e["name"]): e for e in case.array(arr)}


# --- helpers ---------------------------------------------------------------


def test_unset_pricing_node_means_true() -> None:
    assert is_pricing_node({"uid": 1})
    assert is_pricing_node({"uid": 1, "pricing_node": True})
    assert not is_pricing_node({"uid": 1, "pricing_node": False})
    # Without any metadata every bus is a pricing node.
    assert pricing_node_uids(_case(meta=False)) == {1, 2, 3, 4, 5}
    assert not has_pricing_metadata(_case(meta=False))
    assert pricing_node_uids(_case()) == {1, 2, 5}
    assert has_pricing_metadata(_case())


def test_reference_node_by_key_then_by_name() -> None:
    assert reference_pricing_node_uids(_case()) == [1]
    # No key: the name rule (Quillota220, not Quillota110 or 2200).
    case = _case(meta=False)
    case.array("bus_array").append({"uid": 9, "name": "Quillota110"})
    case.array("bus_array").append({"uid": 10, "name": "Quillota2200"})
    assert reference_pricing_node_uids(case) == [1]
    # A key elsewhere wins over the name.
    case.array("bus_array")[1]["pricing_node_key"] = "QUILLOTA______220"
    assert reference_pricing_node_uids(case) == [2]


def test_bus_kv_level() -> None:
    assert bus_kv_level({"voltage": 220}) == 220.0
    assert bus_kv_level({"voltage": 1.0, "name": "Ancoa500"}) == 500.0
    assert bus_kv_level({"name": "b1"}) == 0.0
    assert bus_kv_level(None) == 0.0


# --- anchors ----------------------------------------------------------------


def test_injection_ranking_drops_the_bare_pricing_node() -> None:
    sel = select_anchors(_case(), target_buses=3, surviving_bus_uids=[1, 2, 3, 4, 5])
    assert 2 not in sel.bus_uids


def test_pricing_priority_keeps_pricing_nodes_by_voltage() -> None:
    sel = select_anchors(
        _case(),
        target_buses=3,
        surviving_bus_uids=[1, 2, 3, 4, 5],
        pricing_priority=True,
        reference_uids=[1],
    )
    assert sel.bus_uids == [1, 2, 5]
    assert sel.by_rule[1] == ["reference-node"]
    assert sel.by_rule[2] == ["pricing-node"]


def test_pricing_priority_trims_by_voltage_then_injection() -> None:
    # K=2: reference + one 220 kV pricing node; bus 5 (10 MW) beats the
    # bare bus 2 on injection.
    sel = select_anchors(
        _case(),
        target_buses=2,
        surviving_bus_uids=[1, 2, 3, 4, 5],
        pricing_priority=True,
        reference_uids=[1],
    )
    assert sel.bus_uids == [1, 5]


def test_non_pricing_rule_anchors_fill_after_pricing_nodes() -> None:
    sel = select_anchors(
        _case(),
        target_buses=4,
        surviving_bus_uids=[1, 2, 3, 4, 5],
        pricing_priority=True,
        reference_uids=[1],
    )
    # Pricing nodes {1, 2, 5}, then the top-injection bus 3.
    assert sel.bus_uids == [1, 2, 3, 5]
    assert "top-injection" in sel.by_rule[3]


def test_pricing_priority_user_anchors_over_k_raise() -> None:
    with pytest.raises(ValueError, match="exceed"):
        select_anchors(
            _case(),
            target_buses=1,
            surviving_bus_uids=[1, 2, 3, 4, 5],
            user_anchor_uids=[3, 4],
            pricing_priority=True,
        )


def test_nearest_anchor_busmap_and_island() -> None:
    dist = np.array(
        [
            [0.0, 1.0, 2.0, np.inf],
            [1.0, 0.0, 1.0, np.inf],
            [2.0, 1.0, 0.0, np.inf],
            [np.inf, np.inf, np.inf, 0.0],
        ]
    )
    rows = nearest_anchor_busmap([1, 2, 3, 4], dist, [1, 3])
    got = {r.original_bus_uid: r.cluster_bus_uid for r in rows}
    assert got == {1: 1, 2: 1, 3: 3, 4: 4}
    none = nearest_anchor_busmap([1, 2], dist[:2, :2], [])
    assert {r.cluster_bus_uid for r in none} == {1, 2}


# --- reduce_case -------------------------------------------------------------


def test_ratio_reduction_keeps_pricing_nodes_by_default() -> None:
    off = reduce_case(
        _case(), ReduceConfig(target_buses=3, pricing_node_priority="off")
    )
    assert 2 not in _bus_uids(off.case)
    auto = reduce_case(_case(), ReduceConfig(target_buses=3))
    assert _bus_uids(auto.case) == {1, 2, 5}
    # Reduced pricing-node fields survive on the retained buses.
    kept = {int(b["uid"]): b for b in auto.case.array("bus_array")}
    assert kept[1]["pricing_node_key"] == "QUILLOTA______220"


def test_ratio_reduction_without_metadata_is_unchanged() -> None:
    plain = reduce_case(_case(meta=False), ReduceConfig(target_buses=3))
    forced_off = reduce_case(
        _case(meta=False), ReduceConfig(target_buses=3, pricing_node_priority="off")
    )
    assert _bus_uids(plain.case) == _bus_uids(forced_off.case)
    on = reduce_case(
        _case(meta=False), ReduceConfig(target_buses=3, pricing_node_priority="on")
    )
    # "on" without metadata: every bus is a pricing node, Quillota220 kept,
    # then voltage.  The bare series bus 2 is a pricing node only by
    # default (no key, no explicit true): local simplify merges it
    # (exact for the DC flows), so the 220 kV bus 5 and the 110 kV bus 3
    # fill the slots.
    assert _bus_uids(on.case) == {1, 3, 5}


def test_retain_pricing_nodes_moves_elements() -> None:
    res = reduce_case(_case(), ReduceConfig(target_buses=5, retain="pricing-nodes"))
    assert _bus_uids(res.case) == {1, 2, 5}
    gens = _by_name(res.case, "generator_array")
    dems = _by_name(res.case, "demand_array")
    # g3 (bus 3) is priced at Quillota220: it moves there.
    assert gens["g3"]["bus"] == 1
    assert gens["g3"]["pricing_node"] == "Quillota220"
    # d4 has no pricing node: bus 4 folds onto its nearest retained bus 5.
    assert dems["d4"]["bus"] == 5
    agg = {(r.component_kind, r.component_uid): r for r in res.aggregator}
    assert agg["generator", 3].original_bus_uid == 3
    assert agg["generator", 3].cluster_bus_uid == 1


def test_retain_without_metadata_keeps_every_bus() -> None:
    res = reduce_case(
        _case(meta=False), ReduceConfig(target_buses=5, retain="pricing-nodes")
    )
    assert _bus_uids(res.case) == {1, 2, 3, 4, 5}


def test_retain_with_no_pricing_node_raises() -> None:
    case = _case()
    for b in case.array("bus_array"):
        b["pricing_node"] = False
    with pytest.raises(ValueError, match="no pricing node"):
        reduce_case(case, ReduceConfig(target_buses=5, retain="pricing-nodes"))


def test_pricing_node_refs_follow_the_busmap() -> None:
    raw = _raw()
    # d4 priced at the non-pricing bus 3, which a K=3 reduction folds away.
    raw["system"]["demand_array"][0]["pricing_node"] = 3
    case = Case(raw=raw)
    _index_buses(case)
    res = reduce_case(case, ReduceConfig(target_buses=3))
    kept = _bus_uids(res.case)
    for arr in ("generator_array", "demand_array"):
        for elem in res.case.array(arr):
            ref = elem.get("pricing_node")
            if ref is None:
                continue
            uid = ref if isinstance(ref, int) else res.case.bus_uid_by_name[ref]
            assert uid in kept


def test_config_validation() -> None:
    with pytest.raises(ValueError, match="pricing_node_priority"):
        ReduceConfig(target_buses=3, pricing_node_priority="maybe")
    with pytest.raises(ValueError, match="retain"):
        ReduceConfig(target_buses=3, retain="everything")
    with pytest.raises(ValueError, match="mutually exclusive"):
        ReduceConfig(target_buses=3, retain="pricing-nodes", bus_groups={1: "a"})
    cfg = ReduceConfig(target_buses=3, retain="pricing-nodes")
    assert cfg.as_dict()["retain"] == "pricing-nodes"
    assert cfg.as_dict()["pricing_node_priority"] == "auto"


# --- CLI ---------------------------------------------------------------------


def test_cli_retain_pricing_nodes(tmp_path: Path) -> None:
    src = tmp_path / "case.json"
    src.write_text(json.dumps(_raw()), encoding="utf-8")
    with pytest.raises(SystemExit) as exc:
        main(["reduce", str(src), "--retain", "pricing-nodes", "--verify-map", "off"])
    assert exc.value.code == 0
    out = tmp_path / "case.reduced.pricing_nodes.json"
    data = json.loads(out.read_text(encoding="utf-8"))
    assert {b["uid"] for b in data["system"]["bus_array"]} == {1, 2, 5}
    cfg = json.loads(
        (tmp_path / "case.reduced.pricing_nodes.reducer_config.json").read_text(
            encoding="utf-8"
        )
    )
    assert cfg["retain"] == "pricing-nodes"


def test_cli_retain_rejects_k(tmp_path: Path) -> None:
    src = tmp_path / "case.json"
    src.write_text(json.dumps(_raw()), encoding="utf-8")
    with pytest.raises(SystemExit) as exc:
        main(["reduce", str(src), "--retain", "pricing-nodes", "-K", "3"])
    assert exc.value.code == 1


def test_cli_priority_opt_out(tmp_path: Path) -> None:
    src = tmp_path / "case.json"
    src.write_text(json.dumps(_raw()), encoding="utf-8")
    out = tmp_path / "off.json"
    with pytest.raises(SystemExit) as exc:
        main(
            [
                "reduce",
                str(src),
                "-K",
                "3",
                "--pricing-node-priority",
                "off",
                "-o",
                str(out),
                "--verify-map",
                "off",
            ]
        )
    assert exc.value.code == 0
    data = json.loads(out.read_text(encoding="utf-8"))
    assert 2 not in {b["uid"] for b in data["system"]["bus_array"]}


# --- real PLP-derived case (GTOPT_CASES_DIR) ----------------------------------

_CASE_REL = "chile/medium_long_term/gtopt_case_2y"


@pytest.fixture
def case_2y() -> Case:
    src = external_case_path(_CASE_REL)
    if src is None or not (src / "gtopt_case_2y.json").is_file():
        pytest.skip(missing_case_reason(_CASE_REL))
    return load_case(src / "gtopt_case_2y.json")


def test_real_plp_case_ratio_keeps_quillota_and_high_voltage(case_2y: Case) -> None:
    case = copy.deepcopy(case_2y)
    n = len(case.array("bus_array"))
    k = round(0.3 * n)
    res = reduce_case(case, ReduceConfig(target_buses=k, pricing_node_priority="on"))
    names = {str(b["name"]) for b in res.case.array("bus_array")}
    assert "Quillota220" in names
    # Every bus is a pricing node (no metadata): the retained buses
    # (anchors) are the highest voltage levels first.
    by_uid = {int(b["uid"]): b for b in case.array("bus_array")}
    full_kv = sorted((bus_kv_level(b) for b in by_uid.values()), reverse=True)
    anchor_kv = [bus_kv_level(by_uid[u]) for u in res.anchor_uids]
    assert len(res.anchor_uids) == k
    assert min(anchor_kv) >= full_kv[k - 1]


def test_real_plp_case_retain_keeps_every_bus(case_2y: Case) -> None:
    res = reduce_case(
        copy.deepcopy(case_2y),
        ReduceConfig(target_buses=1, retain="pricing-nodes"),
    )
    assert len(res.case.array("bus_array")) == len(case_2y.array("bus_array"))


def test_cli_retain_rejects_bus_groups(tmp_path: Path) -> None:
    src = tmp_path / "case.json"
    src.write_text(json.dumps(_raw()), encoding="utf-8")
    with pytest.raises(SystemExit) as exc:
        main(
            [
                "reduce",
                str(src),
                "--retain",
                "pricing-nodes",
                "--bus-group-regex",
                "^(Q)",
            ]
        )
    assert exc.value.code == 1
