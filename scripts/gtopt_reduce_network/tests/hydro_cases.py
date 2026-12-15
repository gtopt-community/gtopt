# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small synthetic hydro networks for the hydro hygiene tests."""

from __future__ import annotations

import copy
from typing import Any


def planning(**system: Any) -> dict[str, Any]:
    """A planning dict with one bus and the given system arrays."""
    base: dict[str, Any] = {
        "options": {"model_options": {"spill_om_cost": 0.1}},
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {"bus_array": [{"uid": 1, "name": "b1"}]},
    }
    base["system"].update(copy.deepcopy(system))
    return base


def junctions(*names: str, drains: tuple[str, ...] = ()) -> list[dict[str, Any]]:
    return [
        {"uid": i + 1, "name": n, **({"drain": True} if n in drains else {})}
        for i, n in enumerate(names)
    ]


def gen(uid: int, name: str, bus: str = "b1", pmax: float = 100.0) -> dict[str, Any]:
    return {"uid": uid, "name": name, "bus": bus, "gcost": 0.0, "pmax": pmax}


def turbine(
    uid: int, name: str, a: str, b: str | None, pf: float = 1.0, **extra: Any
) -> dict[str, Any]:
    tur: dict[str, Any] = {
        "uid": uid,
        "name": name,
        "generator": name,
        "junction_a": a,
        "production_factor": pf,
    }
    if b is not None:
        tur["junction_b"] = b
    tur.update(extra)
    return tur


def waterway(
    uid: int, name: str, a: str, b: str | None, **extra: Any
) -> dict[str, Any]:
    ww: dict[str, Any] = {"uid": uid, "name": name, "junction_a": a, "fmin": 0.0}
    if b is not None:
        ww["junction_b"] = b
    ww.update(extra)
    return ww


def chain_system(
    *, two_buses: bool = True, pass_through: bool = True
) -> dict[str, Any]:
    """Reservoir R -> T0 -> J1 -(W1)-> J2 -> T1 -> J3 -> T2 -> J4 (drain).

    Collapsible: J1 (pass-through, plain waterway W1), J2 and J3
    (run-of-river series), J4 (lone drain).
    """
    names = ["R", "J1", "J2", "J3", "J4"] if pass_through else ["R", "J2", "J3", "J4"]
    jarr = junctions(*names, drains=("J4",))
    jarr[-1]["drain_cost"] = 0.5
    wws = [waterway(1, "W1", "J1", "J2")] if pass_through else []
    first_dst = "J1" if pass_through else "J2"
    return {
        "junction_array": jarr,
        "waterway_array": wws,
        "reservoir_array": [
            {
                "uid": 1,
                "name": "R",
                "junction": "R",
                "eini": 50.0,
                "emin": 0.0,
                "emax": 100.0,
                "capacity": 100.0,
                "flow_conversion_rate": 0.0036,
                "spillway_cost": 0.0,
            }
        ],
        "flow_array": [
            {"uid": 1, "name": "inflow", "junction": "R", "discharge": 30.0}
        ],
        "turbine_array": [
            turbine(1, "T0", "R", first_dst, pf=2.0, capacity=60.0),
            turbine(2, "T1", "J2", "J3", pf=1.5, capacity=50.0),
            turbine(3, "T2", "J3", "J4", pf=0.5),
        ],
        "generator_array": [
            gen(1, "T0"),
            gen(2, "T1", bus="b2" if two_buses else "b1", pmax=70.0),
            gen(3, "T2", bus="b2" if two_buses else "b1", pmax=40.0),
        ],
    }
