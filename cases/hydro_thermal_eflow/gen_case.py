"""Generate the hydro_thermal_eflow case JSONs (monolithic + SDDP)."""

import json
import sys
from pathlib import Path

OUT = Path(sys.argv[1])
W = [0.0, 3.0, 10.0]
TENNANT = 0.4 * sum(W) / 3.0  # 26/15


def river(variant):
    ww = {"uid": 3, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0}
    if variant in ("fixed", "fixed_soft"):
        ww["fmin"] = TENNANT
        if variant == "fixed_soft":
            ww["fmin_fcost"] = 1000.0
    elif variant in ("rule", "richter"):
        rule = {
            "axis": "inflow",
            "flows": ["inflow"],
            "aggregate": "block",
            "segments": [{"volume": 0.0, "slope": 0.8, "constant": 0.0}],
            "floor": 0.0,
        }
        if variant == "rule":
            rule["cap"] = TENNANT
        ww["fmin_rule"] = rule
        del ww["fmin"]
    return ww


def system(variant, discharge):
    # gcost is a 3-D [scenario][stage][block] schedule
    gcost = [[[1.0], [2.0], [3.0]] for _ in discharge]
    return {
        "name": f"hydro_thermal_eflow_{variant}",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "junction_array": [{"uid": 1, "name": "j_top"}, {"uid": 2, "name": "j_mid"}],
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
            river(variant),
        ],
        "reservoir_array": [
            {
                "uid": 1,
                "name": "rsv",
                "junction": "j_top",
                "capacity": 15.0,
                "emin": 5.0,
                "emax": 15.0,
                "eini": 10.0,
                "flow_conversion_rate": 1.0,
            }
        ],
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


def options(method):
    o = {
        "method": method,
        "annual_discount_rate": 0.0,
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": True,
            "scale_objective": 1.0,
            "demand_fail_cost": 1000.0,
        },
    }
    if method == "sddp":
        # every cost is >= 0, so alpha >= 0 is a valid floor; without it
        # the first steep cut (fmin_fcost slope) drives LB far below zero.
        o["sddp_options"] = {
            "cut_sharing_mode": "none",
            # The bound is pinned to the tree value: run every iteration.  The
            # stationary stop may end earlier on a plateau where the tied
            # forward vertex has not visited every kink of the cost-to-go.
            "min_iterations": 30,
            "max_iterations": 30,
            "convergence_tol": 1.0e-6,
            "alpha_min": 0.0,
        }
    return o


blocks = [{"uid": t + 1, "duration": 1.0} for t in range(3)]
stages = [{"uid": t + 1, "first_block": t, "count_block": 1} for t in range(3)]

desc_common = [
    "Hydro_thermal (SDDP.jl docs example, MPL-2.0, finite 3-stage",
    "variant) + environmental minimum release on the river reach",
    "downstream of the reservoir (turbine + spill).  See README.md.",
]

for variant in ("none", "fixed", "fixed_soft", "rule", "richter"):
    # monolithic: three constant hydrologies dry / mid / wet, p = 1/3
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
    (OUT / f"eflow_{variant}.json").write_text(json.dumps(case, indent=2) + "\n")
    if variant == "fixed":
        continue
    # SDDP: scenarios 1..3 are the constant dry / mid / wet hydrologies,
    # used only as aperture sources (probability 0, in no scene); the
    # three scenes (p = 1/3) have first-stage inflow dry / mid / wet.
    # Their continuations are chosen so that the forward path visits the
    # states where the cost-to-go is curved: with cut_sharing none each
    # scene's LB is then the exact conditional tree value.  The apertures
    # make phases 2..3 stagewise independent: a hazard-decision tree of
    # 3 x 3 x 3 paths.  The uncapped Richter floor (0.8 Q) bends the
    # first_dry cost-to-go elsewhere: its forward path needs a wet second
    # stage (0/10/0) to reach the exact tree value 17 (0/3/0 stops at
    # 16.8333, a valid but loose bound).
    dry_cont = (0, 2, 0) if variant == "richter" else (0, 1, 0)
    paths = [(0, 0, 0), (1, 1, 1), (2, 2, 2), dry_cont, (1, 0, 0), (2, 0, 0)]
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
    src = {0: 1, 1: 2, 2: 3}
    apertures = [
        {"uid": k + 1, "source_scenario": src[k], "probability_factor": 1.0 / 3.0}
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
    (OUT / f"eflow_{variant}_sddp.json").write_text(json.dumps(case, indent=2) + "\n")
