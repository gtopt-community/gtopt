# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate unit_study_demo.json (synthetic 4-bus hydrothermal SDDP case).

Run from this directory: ``python make_case.py``.  The data are invented
(no operator data): see README.md.
"""

import json

MONTHS = [
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
]
YEARS = 2
#: representative-day blocks: hours per day
BLOCKS = {"night": 8, "morning": 6, "midday": 6, "evening": 4}
DAYS = 30
LOAD_SHAPE = {"night": 0.75, "morning": 0.95, "midday": 1.0, "evening": 1.1}
SOLAR_SHAPE = {"night": 0.0, "morning": 0.35, "midday": 0.85, "evening": 0.08}
# southern hemisphere: sunny summer (Dec-Feb), rainy winter (May-Aug)
SOLAR_SEASON = [1.1, 1.05, 1.0, 0.9, 0.8, 0.7, 0.7, 0.8, 0.9, 1.0, 1.05, 1.1]
INFLOW_SEASON = [0.9, 0.7, 0.5, 0.5, 0.8, 1.2, 1.4, 1.3, 1.0, 1.0, 1.1, 1.0]
HYDROLOGY = {"wet": 1.4, "normal": 1.0, "dry": 0.55}
INFLOW_MEAN = 70.0  # per hour (flow_conversion_rate 1: MWh of water)
RATE = 0.07


def main() -> None:
    n_stages = 12 * YEARS
    blocks, stages, phases = [], [], []
    for t in range(n_stages):
        first = len(blocks)
        for name, h in BLOCKS.items():
            blocks.append(
                {"uid": len(blocks) + 1, "name": f"{name}", "duration": float(h * DAYS)}
            )
        stages.append(
            {
                "uid": t + 1,
                "first_block": first,
                "count_block": len(BLOCKS),
                "month": MONTHS[t % 12],
                "discount_factor": round(1.0 / (1.0 + RATE) ** (t / 12.0), 6),
            }
        )
        phases.append({"uid": t + 1, "first_stage": t, "count_stage": 1})
    scen = [
        {
            "uid": k + 1,
            "name": h,
            "probability_factor": 1.0 / len(HYDROLOGY),
            "hydrology": k + 1,
        }
        for k, h in enumerate(HYDROLOGY)
    ]
    scenes = [
        {"uid": k + 1, "first_scenario": k, "count_scenario": 1}
        for k in range(len(scen))
    ]

    def tb(fn):
        return [[round(fn(t, b), 4) for b in BLOCKS] for t in range(n_stages)]

    solar_pmax = tb(lambda t, b: 100.0 * SOLAR_SHAPE[b] * SOLAR_SEASON[t % 12])

    def load(peak):
        growth = lambda t: 1.0 + 0.03 * (t // 12)  # noqa: E731
        return tb(lambda t, b: peak * LOAD_SHAPE[b] * growth(t))

    inflow = [
        [
            [round(INFLOW_MEAN * f * INFLOW_SEASON[t % 12], 3) for _ in BLOCKS]
            for t in range(n_stages)
        ]
        for f in HYDROLOGY.values()
    ]
    planning = {
        "options": {
            "method": "sddp",
            "output_format": "parquet",
            "output_compression": "zstd",
            "write_out": "sol,dual,rc:Generator,Line",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "demand_fail_cost": 1000.0,
                "scale_objective": 1.0,
            },
            "sddp_options": {
                "max_iterations": 40,
                "convergence_tol": 1e-4,
                "apertures": [],
                "cut_sharing_mode": "none",
            },
        },
        "simulation": {
            "block_array": blocks,
            "stage_array": stages,
            "phase_array": phases,
            "scenario_array": scen,
            "scene_array": scenes,
        },
        "system": {
            "name": "unit_study_demo",
            "bus_array": [
                {"uid": 1, "name": "b1", "reference_theta": 0.0},
                {"uid": 2, "name": "b2"},
                {"uid": 3, "name": "b3"},
                {"uid": 4, "name": "b4"},
            ],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l1_2",
                    "bus_a": 1,
                    "bus_b": 2,
                    "reactance": 0.05,
                    "tmax_ab": 200.0,
                    "tmax_ba": 200.0,
                },
                {
                    "uid": 2,
                    "name": "l1_3",
                    "bus_a": 1,
                    "bus_b": 3,
                    "reactance": 0.08,
                    "tmax_ab": 160.0,
                    "tmax_ba": 160.0,
                },
                {
                    "uid": 3,
                    "name": "l2_3",
                    "bus_a": 2,
                    "bus_b": 3,
                    "reactance": 0.06,
                    "tmax_ab": 150.0,
                    "tmax_ba": 150.0,
                },
                {
                    "uid": 4,
                    "name": "l2_4",
                    "bus_a": 2,
                    "bus_b": 4,
                    "reactance": 0.07,
                    "tmax_ab": 110.0,
                    "tmax_ba": 110.0,
                },
                {
                    "uid": 5,
                    "name": "l3_4",
                    "bus_a": 3,
                    "bus_b": 4,
                    "reactance": 0.09,
                    "tmax_ab": 90.0,
                    "tmax_ba": 90.0,
                },
            ],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "hydro",
                    "bus": 1,
                    "gcost": 0.0,
                    "capacity": 150.0,
                    "type": "hydro_reservoir",
                },
                {
                    "uid": 2,
                    "name": "coal",
                    "bus": 2,
                    "gcost": 40.0,
                    "capacity": 160.0,
                    "type": "thermal",
                },
                {
                    "uid": 3,
                    "name": "ccgt",
                    "bus": 4,
                    "gcost": 70.0,
                    "capacity": 120.0,
                    "type": "gas",
                },
                {
                    "uid": 4,
                    "name": "diesel",
                    "bus": 3,
                    "gcost": 180.0,
                    "capacity": 80.0,
                    "type": "thermal",
                },
                {
                    "uid": 5,
                    "name": "solar_b1",
                    "bus": 1,
                    "gcost": 0.0,
                    "capacity": 100.0,
                    "pmax": solar_pmax,
                    "type": "solar",
                },
            ],
            "demand_array": [
                {"uid": 1, "name": "load_b3", "bus": 3, "lmax": load(230.0)},
                {"uid": 2, "name": "load_b4", "bus": 4, "lmax": load(150.0)},
            ],
            "junction_array": [
                {"uid": 1, "name": "j_res"},
                {"uid": 2, "name": "j_sea", "drain": True},
            ],
            "waterway_array": [
                {
                    "uid": 1,
                    "name": "ww",
                    "junction_a": 1,
                    "junction_b": 2,
                    "fmin": 0.0,
                    "fmax": 1000.0,
                },
            ],
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "lake",
                    "junction": 1,
                    "capacity": 120000.0,
                    "emin": 5000.0,
                    "emax": 120000.0,
                    "eini": 60000.0,
                    "fmin": -10000.0,
                    "fmax": 10000.0,
                    "flow_conversion_rate": 1.0,
                },
            ],
            "flow_array": [
                {
                    "uid": 1,
                    "name": "inflow",
                    "direction": 1,
                    "junction": 1,
                    "discharge": inflow,
                },
            ],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "turb",
                    "waterway": 1,
                    "generator": 1,
                    "production_factor": 1.0,
                },
            ],
        },
    }
    with open("unit_study_demo.json", "w", encoding="utf-8") as fh:
        json.dump(planning, fh, indent=1)
        fh.write("\n")


if __name__ == "__main__":
    main()
