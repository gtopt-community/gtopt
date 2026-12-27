#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate the emin_ramp_hydro_thermal case JSONs (monolithic + SDDP).

    python gen_case.py [OUT_DIR]      (default: this directory)

Hydro_thermal of SDDP.jl (finite 3-stage variant, see README.md) with the
reservoir starting BELOW its minimum volume: eini = 2 < emin = 5, under
model_options.strict_storage_emin = true.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent
W = [1.0, 3.0, 10.0]  # dry / mid / wet inflow (SDDP.jl: 0 / 3 / 10)
EINI, EMIN, EMAX = 2.0, 5.0, 15.0
RATE = 0.5  # emin_ramp_rate [hm3/h] of the `rate` variant

RAMP = {
    "noramp": {},
    "rate": {"emin_ramp": "from_eini", "emin_ramp_rate": RATE},
    "inflow": {"emin_ramp": "from_eini", "emin_ramp_mode": "inflow"},
}


def system(variant: str, discharge: list) -> dict:
    gcost = [[[1.0], [2.0], [3.0]] for _ in discharge]
    rsv = {
        "uid": 1,
        "name": "rsv",
        "junction": "j_top",
        "capacity": EMAX,
        "emin": EMIN,
        "emax": EMAX,
        "eini": EINI,
        "flow_conversion_rate": 1.0,
    }
    rsv.update(RAMP[variant])
    return {
        "name": f"emin_ramp_hydro_thermal_{variant}",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "junction_array": [
            {"uid": 1, "name": "j_top"},
            {"uid": 2, "name": "j_mid"},
        ],
        "waterway_array": [
            {
                "uid": 1,
                "name": "ww_turb",
                "junction_a": "j_top",
                "junction_b": "j_mid",
                "fmin": 0.0,
                "fmax": 50.0,
            },
            {
                "uid": 2,
                "name": "ww_spill",
                "junction_a": "j_top",
                "junction_b": "j_mid",
                "fmin": 0.0,
                "fmax": 10000.0,
            },
            {"uid": 3, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0},
        ],
        "reservoir_array": [rsv],
        "flow_array": [
            {
                "uid": 1,
                "name": "inflow",
                "direction": 1,
                "junction": "j_top",
                "discharge": discharge,
            }
        ],
        "generator_array": [
            {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0, "capacity": 50.0},
            {
                "uid": 2,
                "name": "g_thermal",
                "bus": 1,
                "gcost": gcost,
                "capacity": 100.0,
            },
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": "t",
                "waterway": "ww_turb",
                "generator": "g_hydro",
                "production_factor": 1.0,
            }
        ],
        "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 7.5}],
    }


def options(method: str) -> dict:
    o: dict = {
        "method": method,
        "annual_discount_rate": 0.0,
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": True,
            "scale_objective": 1.0,
            "demand_fail_cost": 1000.0,
            "strict_storage_emin": True,
        },
    }
    if method == "sddp":
        o["sddp_options"] = {
            "cut_sharing_mode": "none",
            "max_iterations": 30,
            "convergence_tol": 1.0e-6,
            "alpha_min": 0.0,
        }
    return o


def main() -> None:
    blocks = [{"uid": t + 1, "duration": 1.0} for t in range(3)]
    stages = [{"uid": t + 1, "first_block": t, "count_block": 1} for t in range(3)]
    for variant in RAMP:
        scen = [
            {"uid": k + 1, "name": n, "probability_factor": 1.0 / 3.0}
            for k, n in enumerate(("dry", "mid", "wet"))
        ]
        dis = [[[w] for _ in range(3)] for w in W]
        case = {
            "options": options("monolithic"),
            "simulation": {
                "block_array": blocks,
                "stage_array": stages,
                "scenario_array": scen,
            },
            "system": system(variant, dis),
        }
        (OUT / f"{variant}.json").write_text(json.dumps(case, indent=2) + "\n")
        if variant == "noramp":
            continue
        # SDDP: scenarios 1..3 = constant dry / mid / wet hydrologies, used
        # only as aperture sources (probability 0, in no scene); three scenes
        # (p = 1/3) with first-stage inflow dry / mid / wet; the apertures
        # make phases 2..3 stagewise independent (3 x 3 x 3 tree).
        paths = [(0, 0, 0), (1, 1, 1), (2, 2, 2), (0, 1, 0), (1, 0, 0), (2, 0, 0)]
        scen = [
            {
                "uid": i + 1,
                "name": "p" + "".join(map(str, p)),
                "probability_factor": (0.0 if i < 3 else 1.0 / 3.0),
            }
            for i, p in enumerate(paths)
        ]
        scenes = [
            {"uid": i + 1, "name": n, "first_scenario": 3 + i, "count_scenario": 1}
            for i, n in enumerate(("first_dry", "first_mid", "first_wet"))
        ]
        apertures = [
            {"uid": k + 1, "source_scenario": k + 1, "probability_factor": 1.0 / 3.0}
            for k in range(3)
        ]
        phases = [
            {"uid": t + 1, "first_stage": t, "count_stage": 1, "apertures": [1, 2, 3]}
            for t in range(3)
        ]
        dis = [[[W[p[t]]] for t in range(3)] for p in paths]
        case = {
            "options": options("sddp"),
            "simulation": {
                "block_array": blocks,
                "stage_array": stages,
                "scenario_array": scen,
                "scene_array": scenes,
                "phase_array": phases,
                "aperture_array": apertures,
            },
            "system": system(variant, dis),
        }
        (OUT / f"{variant}_sddp.json").write_text(json.dumps(case, indent=2) + "\n")


if __name__ == "__main__":
    main()
