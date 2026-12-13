# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A tiny solvable case whose bus duals are known by hand (tests, e2e)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq


def write_long(
    path: Path, rows: list[tuple[int, int, int, int, float]], *, scenario: bool = True
) -> None:
    """Write ``(scenario, stage, block, uid, value)`` rows as a long Parquet table."""
    path.parent.mkdir(parents=True, exist_ok=True)
    cols = list(zip(*rows))
    data = {
        "scenario": pa.array(cols[0], pa.int32()),
        "stage": pa.array(cols[1], pa.int32()),
        "block": pa.array(cols[2], pa.int32()),
        "uid": pa.array(cols[3], pa.int32()),
        "value": pa.array(cols[4], pa.float64()),
    }
    if not scenario:
        del data["scenario"]
    pq.write_table(pa.table(data), path)


def write_oracle_case(case: Path, method: str) -> None:
    """2 buses, 2 stages x 2 blocks, 2 hydrologies (p = 0.25 / 0.75).

    Bus ``b1``: run-of-river ``ror`` (cost 0, 60 MW times a profile: 1 in
    hydrology 1, 1/3 in hydrology 2), ``g30`` (30 USD/MWh, 50 MW), ``g50`` (50 USD/MWh,
    200 MW).  Bus ``b2`` is fed from ``b1`` through an uncongested line.
    Demand 70 MW in odd blocks, 30 MW in even ones (b1 50/10 + b2 20/20).
    Marginal unit -> dual: hydrology 1: odd 30, even 0; hydrology 2:
    odd 50, even 30.
    """
    sim: dict[str, Any] = {
        "block_array": [
            {"uid": b, "duration": d} for b, d in ((1, 10), (2, 14), (3, 10), (4, 14))
        ],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 2},
            {"uid": 2, "first_block": 2, "count_block": 2},
        ],
        "scenario_array": [
            {"uid": 1, "probability_factor": 0.25},
            {"uid": 2, "probability_factor": 0.75},
        ],
    }
    if method == "sddp":
        sim["phase_array"] = [
            {"uid": 1, "first_stage": 0, "count_stage": 1},
            {"uid": 2, "first_stage": 1, "count_stage": 1},
        ]
        sim["scene_array"] = [
            {"uid": 1, "first_scenario": 0, "count_scenario": 1},
            {"uid": 2, "first_scenario": 1, "count_scenario": 1},
        ]
    planning = {
        "options": {
            "method": method,
            "input_directory": ".",
            "input_format": "parquet",
            "output_directory": "results",
            "output_format": "parquet",
            "model_options": {
                "use_kirchhoff": False,
                "scale_objective": 1,
                "demand_fail_cost": 1000,
            },
            **({"sddp_options": {"max_iterations": 5}} if method == "sddp" else {}),
        },
        "simulation": sim,
        "system": {
            "name": "oracle",
            "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l12",
                    "bus_a": "b1",
                    "bus_b": "b2",
                    "tmax_ab": 500,
                    "tmax_ba": 500,
                }
            ],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "ror",
                    "bus": "b1",
                    "capacity": 60,
                    "pmax": 60,
                    "gcost": 0,
                },
                {
                    "uid": 2,
                    "name": "g30",
                    "bus": "b1",
                    "capacity": 50,
                    "pmax": 50,
                    "gcost": 30,
                },
                {
                    "uid": 3,
                    "name": "g50",
                    "bus": "b1",
                    "capacity": 200,
                    "pmax": 200,
                    "gcost": 50,
                },
            ],
            "generator_profile_array": [
                {
                    "uid": 1,
                    "name": "ror_profile",
                    "generator": "ror",
                    "profile": "profile",
                }
            ],
            "demand_array": [
                {"uid": 1, "name": "d1", "bus": "b1", "lmax": "lmax"},
                {"uid": 2, "name": "d2", "bus": "b2", "lmax": 20},
            ],
        },
    }
    case.mkdir(parents=True)
    profile = [
        (s, st, b, 1, 1.0 if s == 1 else 1.0 / 3.0)
        for s in (1, 2)
        for st, b in ((1, 1), (1, 2), (2, 3), (2, 4))
    ]
    write_long(case / "GeneratorProfile" / "profile.parquet", profile)
    lmax = [
        (s, st, b, 1, 50.0 if b % 2 else 10.0)
        for s in (1,)
        for st, b in ((1, 1), (1, 2), (2, 3), (2, 4))
    ]
    write_long(case / "Demand" / "lmax.parquet", lmax, scenario=False)
    (case / "oracle.json").write_text(json.dumps(planning))
