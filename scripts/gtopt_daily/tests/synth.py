# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tiny synthetic PLP-like base and PCP-like week for the gtopt_daily tests.

Base: 2026-01-01 .. 2026-05-01, four monthly stages with three load blocks
(night 0-7 h, day 8-17 h, evening 18-23 h), two hydrologies, one bus, a
thermal, a peaker, one hydro reservoir with a turbine, a boundary cut.
PCP: one stage of 168 hourly blocks starting on the programme day, the
same elements under slightly different names (``RSV`` vs ``rsv``), a
commitment on the thermal and day-D states in PCP volume units.
"""

from __future__ import annotations

import json
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

ORIGIN = datetime(2026, 1, 1)
MONTH_STARTS = [datetime(2026, m, 1) for m in (1, 2, 3, 4, 5)]
SCENARIOS = (1, 2)
BLOCK_HOURS = ((0, 8), (8, 18), (18, 24))  # [lo, hi) hour of day per position


def _position(hour_of_day: int) -> int:
    for k, (lo, hi) in enumerate(BLOCK_HOURS):
        if lo <= hour_of_day < hi:
            return k
    raise AssertionError(hour_of_day)


def _write(path: Path, cols: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(pa.table(cols), path)


def write_base(directory: Path, *, boundary: bool = True) -> Path:
    """Write the synthetic base case; return its JSON path."""
    directory.mkdir(parents=True, exist_ok=True)
    blocks, stages, phases = [], [], []
    bhm: dict[str, list[int]] = {
        k: [] for k in ("year", "month", "day", "hour", "block")
    }
    for s_idx in range(4):
        a, b = MONTH_STARTS[s_idx], MONTH_STARTS[s_idx + 1]
        n_days = (b - a).days
        first = len(blocks)
        for k, (lo, hi) in enumerate(BLOCK_HOURS):
            blocks.append({"uid": first + k + 1, "duration": float(n_days * (hi - lo))})
        stages.append(
            {
                "uid": s_idx + 1,
                "first_block": first,
                "count_block": 3,
                "discount_factor": 1.0,
            }
        )
        phases.append(
            {
                "uid": s_idx + 1,
                "first_stage": s_idx,
                "count_stage": 1,
                "apertures": [1, 2],
            }
        )
        t = a
        while t < b:
            bhm["year"].append(t.year)
            bhm["month"].append(t.month)
            bhm["day"].append(t.day)
            bhm["hour"].append(t.hour + 1)
            bhm["block"].append(first + _position(t.hour) + 1)
            t += timedelta(hours=1)
    _write(
        directory / "BlockHourMap" / "block_hour_map.parquet",
        {k: pa.array(v, pa.int32()) for k, v in bhm.items()},
    )
    sb = [
        (st["uid"], first + k + 1)
        for st in stages
        for first in [st["first_block"]]
        for k in range(3)
    ]
    load = {0: 60.0, 1: 100.0, 2: 120.0}
    _write(
        directory / "Demand" / "lmax.parquet",
        {
            "block": [b for _, b in sb],
            "stage": [s for s, _ in sb],
            "uid": [1] * len(sb),
            "value": [load[(b - 1) % 3] for _, b in sb],
        },
    )
    _write(
        directory / "Generator" / "pmax.parquet",
        {
            "block": [b for _, b in sb] * 2,
            "stage": [s for s, _ in sb] * 2,
            "uid": [1] * len(sb) + [3] * len(sb),
            "value": [100.0] * len(sb) + [60.0] * len(sb),
        },
    )
    rows: dict[str, list[Any]] = {
        k: [] for k in ("scenario", "stage", "block", "uid", "value")
    }
    for scen in SCENARIOS:
        for s, b in sb:
            rows["scenario"].append(scen)
            rows["stage"].append(s)
            rows["block"].append(b)
            rows["uid"].append(1)
            rows["value"].append(20.0 if scen == 1 else 40.0)
    _write(directory / "Flow" / "discharge.parquet", rows)
    _write(
        directory / "Reservoir" / "emax.parquet",
        {
            "stage": [1, 2, 3, 4],
            "uid": [1] * 4,
            "value": [1000.0, 1000.0, 950.0, 1000.0],
        },
    )
    system: dict[str, Any] = {
        "name": "synth_base",
        "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
        "demand_array": [
            {"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax", "fcost": 1000.0}
        ],
        "generator_array": [
            {
                "uid": 1,
                "name": "G_TH",
                "bus": 1,
                "gcost": 50.0,
                "capacity": 100.0,
                "pmax": "pmax",
            },
            {
                "uid": 2,
                "name": "G_PK",
                "bus": 1,
                "gcost": 200.0,
                "capacity": 100.0,
                "pmax": 100.0,
            },
            {
                "uid": 3,
                "name": "G_HY",
                "bus": 1,
                "gcost": 0.0,
                "capacity": 60.0,
                "pmax": "pmax",
            },
        ],
        "junction_array": [
            {"uid": 1, "name": "rsv"},
            {"uid": 2, "name": "sea", "drain": True},
        ],
        "waterway_array": [
            {
                "uid": 1,
                "name": "ww_turb",
                "junction_a": 1,
                "junction_b": 2,
                "fmin": 0.0,
                "fmax": 60.0,
            },
            {
                "uid": 2,
                "name": "ww_spill",
                "junction_a": 1,
                "junction_b": 2,
                "fmin": 0.0,
                "fmax": 5000.0,
            },
        ],
        "reservoir_array": [
            {
                "uid": 1,
                "name": "rsv",
                "junction": 1,
                "capacity": 1000.0,
                "emin": 0.0,
                "emax": "emax",
                "eini": 500.0,
                "flow_conversion_rate": 0.0036,
            }
        ],
        "flow_array": [
            {"uid": 1, "name": "rsv", "junction": 1, "discharge": "discharge"}
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": "t_hy",
                "waterway": 1,
                "generator": 3,
                "production_factor": 1.0,
            }
        ],
    }
    if boundary:
        (directory / "boundary_cuts.csv").write_text(
            "name,iteration,scene,rhs,rsv\nbc_1,1,1,200000.0,-150.0\n", encoding="utf-8"
        )
        system["future_cost_array"] = [
            {
                "uid": 1,
                "name": "fcf",
                "cuts_file": "boundary_cuts.csv",
                "mode": "combined",
            }
        ]
    case = {
        "options": {
            "method": "sddp",
            "input_directory": ".",
            "input_format": "parquet",
            "output_format": "parquet",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1.0,
                "demand_fail_cost": 1000.0,
            },
            "sddp_options": {"max_iterations": 5},
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": blocks,
            "stage_array": stages,
            "phase_array": phases,
            "block_hour_map": "BlockHourMap/block_hour_map",
            "scenario_array": [
                {"uid": s, "probability_factor": 0.5, "hydrology": s - 1}
                for s in SCENARIOS
            ],
            "scene_array": [
                {"uid": i + 1, "first_scenario": i, "count_scenario": 1}
                for i in range(2)
            ],
            "aperture_array": [
                {"uid": s, "source_scenario": s, "probability_factor": 0.5}
                for s in SCENARIOS
            ],
        },
        "system": system,
    }
    path = directory / "synth_base.json"
    path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    (directory / "README.md").write_text("synthetic base\n", encoding="utf-8")
    return path


def write_pcp(directory: Path, day: date, n_hours: int = 168) -> Path:
    """Write the synthetic hourly PCP week; return its JSON path."""
    directory.mkdir(parents=True, exist_ok=True)
    h = np.arange(n_hours)
    load = (90.0 + 30.0 * np.sin((h % 24 - 6) / 24 * 2 * np.pi)).round(3)
    case = {
        "options": {
            "input_format": "parquet",
            "model_options": {"scale_objective": 1.0},
        },
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(n_hours)],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": n_hours,
                    "chronological": True,
                }
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
            "start": day.isoformat(),
        },
        "system": {
            "bus_array": [
                {"uid": 1, "name": "b1"},
                {"uid": 2, "name": "pcp_only_bus"},
                {"uid": 3, "name": "b2"},
            ],
            "demand_array": [
                {"uid": 1, "name": "load_b1", "bus": "b1", "lmax": [load.tolist()]},
                {"uid": 2, "name": "load_x", "bus": "pcp_only_bus", "lmax": 5.0},
            ],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "G_TH",
                    "bus": "b1",
                    "pmax": [[90.0] * n_hours],
                    "fuel": "coal",
                    "heat_rate": 0.4,
                },
                {"uid": 2, "name": "G_PK", "bus": "b2", "pmax": 100.0},
                {"uid": 3, "name": "g_hy", "bus": "b1", "pmax": 55.0},
                {
                    "uid": 4,
                    "name": "PCP_ONLY_GEN",
                    "bus": "b1",
                    "pmax": 10.0,
                    "fuel": "coal",
                    "heat_rate": 0.4,
                },
                {"uid": 5, "name": "G_BAD", "bus": "b1", "pmax": 1.0, "fuel": "x"},
            ],
            "fuel_array": [
                {
                    "uid": 1,
                    "name": "coal",
                    "heat_content": 25.0,
                    "emission_factors": [
                        {"emission": "co2", "combustion": 0.1},
                        {"emission": "ch4", "combustion": 1e-06},
                        {"emission": "so2", "combustion": 1e-04},
                    ],
                },
                {"uid": 2, "name": "x", "heat_content": 1.0},
            ],
            "emission_zone_array": [
                {
                    "uid": 1,
                    "name": "global_ghg",
                    "emissions": [
                        {"emission": "co2", "weight": 1.0},
                        {"emission": "ch4", "weight": 27.9},
                    ],
                },
            ],
            "commitment_array": [
                {
                    "uid": 1,
                    "name": "uc_G_TH",
                    "generator": "G_TH",
                    "pmin": [[40.0] * n_hours],
                    "startup_cost": 1000.0,
                    "min_up_time": 4.0,
                    "min_down_time": 4.0,
                    "initial_status": 1.0,
                    "initial_hours": 10.0,
                    "fixed_status": [[1.0] * 4],
                },
                {
                    "uid": 2,
                    "name": "uc_PCP_ONLY_GEN",
                    "generator": "PCP_ONLY_GEN",
                    "initial_status": 0.0,
                },
                {
                    "uid": 3,
                    "name": "uc_MACHINE",
                    "status_sum": [{"commitment": "uc_G_TH"}],
                },
            ],
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "RSV",
                    "junction": "RSV",
                    "eini": 6000.0,
                    "emax": 12000.0,
                    "flow_conversion_rate": 1.0 / 24.0,
                }
            ],
            "flow_array": [
                {
                    "uid": 1,
                    "name": "inflow_RSV",
                    "junction": "RSV",
                    "discharge": [[25.0] * n_hours],
                }
            ],
            "battery_array": [],
        },
    }
    path = directory / "pcp.json"
    path.write_text(json.dumps(case), encoding="utf-8")
    return path
