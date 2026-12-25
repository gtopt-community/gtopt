# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small synthetic radial LinDistFlow cases for the leaf-elimination tests.

Feeder at 10 kV, two blocks, one scenario::

    s (slack, w = 1) --L1--> m --L2--> b      demand d1 (pf 0.9)
                             m <--L3-- c      PV pv1 (pf 0.95) + demand d2
                             m --L4--> e      demand d3
                                       e --L5--> f   demand d4

L3 runs c → m (the leaf is bus A), the others run towards the leaves.
Every non-slack bus has the band [0.9, 1.1] p.u.; ``variant`` tightens
one row so it binds.
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

from gtopt_reduce_network._io import Case, load_case

BASE: dict[str, Any] = {
    "options": {
        "annual_discount_rate": 0.0,
        "output_format": "parquet",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "use_line_losses": False,
            "network_model": "lindistflow",
            "scale_objective": 1,
            "demand_fail_cost": 1000,
        },
    },
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    },
    "system": {
        "name": "leaf_feeder",
        "bus_array": [
            {"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0},
            {"uid": 2, "name": "m", "voltage": 10, "vmin_pu": 0.9, "vmax_pu": 1.1},
            {"uid": 3, "name": "b", "voltage": 10, "vmin_pu": 0.9, "vmax_pu": 1.1},
            {"uid": 4, "name": "c", "voltage": 10, "vmin_pu": 0.9, "vmax_pu": 1.1},
            {"uid": 5, "name": "e", "voltage": 10, "vmin_pu": 0.9, "vmax_pu": 1.1},
            {"uid": 6, "name": "f", "voltage": 10, "vmin_pu": 0.9, "vmax_pu": 1.1},
        ],
        "generator_array": [
            {
                "uid": 1,
                "name": "src",
                "bus": "s",
                "gcost": 50,
                "pmax": 100,
                "qmin": -100,
                "qmax": 100,
            },
            {
                "uid": 2,
                "name": "pv1",
                "bus": "c",
                "gcost": 0,
                "pmax": 1.5,
                "capacity": 1.5,
                "power_factor": 0.95,
            },
        ],
        "generator_profile_array": [
            {
                "uid": 1,
                "name": "pv1_profile",
                "generator": "pv1",
                "profile": [[[0.2, 0.9]]],
            }
        ],
        "demand_array": [
            {
                "uid": 1,
                "name": "d1",
                "bus": "b",
                "lmax": [[1.0, 2.0]],
                "power_factor": 0.9,
            },
            {"uid": 2, "name": "d2", "bus": "c", "lmax": 0.3, "power_factor": 0.95},
            {"uid": 3, "name": "d3", "bus": "e", "lmax": [[0.5, 0.6]]},
            {"uid": 4, "name": "d4", "bus": "f", "lmax": 0.4, "power_factor": 0.9},
        ],
        "line_array": [
            {
                "uid": 1,
                "name": "L1",
                "bus_a": "s",
                "bus_b": "m",
                "voltage": 10,
                "resistance": 0.5,
                "reactance": 1.0,
                "tmax_ab": 20,
                "tmax_ba": 20,
            },
            {
                "uid": 2,
                "name": "L2",
                "bus_a": "m",
                "bus_b": "b",
                "voltage": 10,
                "resistance": 1.0,
                "reactance": 2.0,
                "tmax_ab": 10,
                "tmax_ba": 10,
            },
            {
                "uid": 3,
                "name": "L3",
                "bus_a": "c",
                "bus_b": "m",
                "voltage": 10,
                "resistance": 1.0,
                "reactance": 1.0,
                "tmax_ab": 10,
                "tmax_ba": 10,
            },
            {
                "uid": 4,
                "name": "L4",
                "bus_a": "m",
                "bus_b": "e",
                "voltage": 10,
                "resistance": 0.5,
                "reactance": 0.5,
                "tmax_ab": 10,
                "tmax_ba": 10,
            },
            {
                "uid": 5,
                "name": "L5",
                "bus_a": "e",
                "bus_b": "f",
                "voltage": 10,
                "resistance": 0.5,
                "reactance": 0.5,
                "tmax_ab": 10,
                "tmax_ba": 10,
            },
        ],
    },
}


def feeder(variant: str = "base", *, lossy: bool = False) -> dict[str, Any]:
    """The feeder planning dict.

    ``variant``: ``base`` (no limit binds), ``rating`` (L2 limited to
    1.5 MW, below d1's 2 MW in block 2), ``voltage`` (bus b needs
    |V| >= 0.97 p.u., which the 2 MW block cannot meet without
    curtailment).  ``lossy`` turns on 4-segment piecewise losses.
    """
    data = copy.deepcopy(BASE)
    sys_ = data["system"]
    if variant == "rating":
        sys_["line_array"][1]["tmax_ab"] = 1.5
    elif variant == "voltage":
        sys_["bus_array"][2]["vmin_pu"] = 0.97
    elif variant != "base":
        raise ValueError(variant)
    if lossy:
        mo = data["options"]["model_options"]
        mo["use_line_losses"] = True
        mo["line_losses_mode"] = "piecewise"
        mo["loss_segments"] = 4
        # ε prices the loss columns (arbitrage guard); the reduced case has
        # no loss column for an eliminated branch, so ε = 0 keeps the full
        # and reduced objectives comparable to the cent
        mo["loss_thermal_cost"] = 0.0
    return data


def write_case(path: Path, data: dict[str, Any]) -> Path:
    """Dump @p data as JSON (through the json library)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8") as f:
        json.dump(data, f, indent=1)
    return path


def as_case(tmp_path: Path, data: dict[str, Any], name: str = "case.json") -> Case:
    """@p data as a loaded :class:`Case`."""
    return load_case(write_case(tmp_path / name, data))
