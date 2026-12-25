# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every element with a ``bus`` follows the busmap (data centers and
capacitor banks too: before, their bus was left pointing at a removed
bus)."""

from __future__ import annotations

from typing import Any

from gtopt_reduce_network._io import Case, _index_buses
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case


def _line(uid: int, a: int, b: int) -> dict[str, Any]:
    return {
        "uid": uid,
        "bus_a": a,
        "bus_b": b,
        "reactance": 0.1,
        "tmax_ab": 100,
        "tmax_ba": 100,
    }


def test_datacenter_and_capacitor_buses_are_rewritten() -> None:
    raw = {
        "options": {},
        "simulation": {},
        "system": {
            "bus_array": [{"uid": u, "name": f"b{u}"} for u in (1, 2, 3)],
            "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 100}],
            "demand_array": [{"uid": 1, "name": "d2", "bus": 2, "lmax": 50}],
            "datacenter_array": [{"uid": 1, "name": "dc", "bus": "b3"}],
            "capacitor_array": [{"uid": 1, "name": "cap", "bus": 3}],
            "line_array": [_line(1, 1, 2), _line(2, 2, 3)],
        },
    }
    case = Case(raw=raw)
    _index_buses(case)
    res = reduce_case(
        case, ReduceConfig(target_buses=2, bus_groups={1: "a", 2: "b", 3: "b"})
    )
    kept = {int(b["uid"]) for b in res.case.array("bus_array")}
    assert kept == {1, 2}
    assert res.case.array("datacenter_array")[0]["bus"] == "b2"
    assert res.case.array("capacitor_array")[0]["bus"] == 2
    kinds = {r.component_kind for r in res.aggregator}
    assert {"datacenter", "capacitor"} <= kinds
