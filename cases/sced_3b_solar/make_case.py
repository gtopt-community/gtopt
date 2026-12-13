#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the sced_3b_solar case: a 3-bus hourly UC day with a solar ramp.

Outputs (next to this script):

* ``sced_3b_solar.json`` -- the hourly day-ahead UC case (upstream);
* ``snapshots_1min.csv.zst`` -- a synthetic, seeded 1-min measurement stream
  for 06:00-09:00 (demand, solar availability, ACE), the input of the
  ``gtopt_sced`` snapshot stream.

All data are synthetic (no operator data).
"""

from __future__ import annotations

import csv
import json
import math
from pathlib import Path

import numpy as np
from gtopt_shared.committed_csv import store_for_commit

HERE = Path(__file__).resolve().parent

LOAD_B2 = [
    70,
    65,
    62,
    60,
    62,
    70,
    85,
    100,
    105,
    104,
    102,
    100,
    98,
    97,
    98,
    102,
    110,
    125,
    135,
    130,
    118,
    105,
    90,
    78,
]
LOAD_B3 = [
    80,
    76,
    74,
    72,
    74,
    80,
    95,
    110,
    115,
    112,
    110,
    108,
    106,
    105,
    108,
    112,
    120,
    135,
    140,
    136,
    124,
    110,
    98,
    86,
]


def solar_cf(hour: float) -> float:
    """Clear-sky-like capacity factor, sunrise 6 h, sunset 19 h."""
    if hour <= 6.0 or hour >= 19.0:
        return 0.0
    return math.sin(math.pi * (hour - 6.0) / 13.0) ** 1.5


def planning() -> dict:
    """The upstream hourly case."""
    hours = range(24)
    solar = [round(solar_cf(h + 0.5), 4) for h in hours]
    uc = {"relax": False, "initial_status": 1, "initial_hours": 24}
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "kirchhoff_mode": "node_angle",
                "line_losses_mode": "none",
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1} for h in hours],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 24, "chronological": True}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "sced_3b_solar",
            "bus_array": [
                {"uid": 1, "name": "b1"},
                {"uid": 2, "name": "b2"},
                {"uid": 3, "name": "b3"},
            ],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l1_2",
                    "bus_a": "b1",
                    "bus_b": "b2",
                    "reactance": 0.10,
                    "tmax_ab": 250,
                    "tmax_ba": 250,
                },
                {
                    "uid": 2,
                    "name": "l2_3",
                    "bus_a": "b2",
                    "bus_b": "b3",
                    "reactance": 0.10,
                    "tmax_ab": 250,
                    "tmax_ba": 250,
                },
                {
                    "uid": 3,
                    "name": "l1_3",
                    "bus_a": "b1",
                    "bus_b": "b3",
                    "reactance": 0.10,
                    "tmax_ab": 90,
                    "tmax_ba": 90,
                },
            ],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "coal",
                    "bus": "b1",
                    "pmin": 0,
                    "pmax": 200,
                    "gcost": 20,
                    "capacity": 200,
                },
                {
                    "uid": 2,
                    "name": "ccgt",
                    "bus": "b2",
                    "pmin": 0,
                    "pmax": 150,
                    "gcost": 45,
                    "capacity": 150,
                },
                {
                    "uid": 3,
                    "name": "peaker",
                    "bus": "b2",
                    "pmin": 0,
                    "pmax": 80,
                    "gcost": 90,
                    "capacity": 80,
                },
                {
                    "uid": 4,
                    "name": "solar",
                    "bus": "b3",
                    "pmin": 0,
                    "pmax": 160,
                    "gcost": 0,
                    "capacity": 160,
                },
            ],
            "generator_profile_array": [
                {
                    "uid": 1,
                    "name": "solar_cf",
                    "generator": "solar",
                    "profile": [[solar]],
                },
            ],
            "demand_array": [
                {"uid": 1, "name": "d2", "bus": "b2", "lmax": [LOAD_B2]},
                {"uid": 2, "name": "d3", "bus": "b3", "lmax": [LOAD_B3]},
            ],
            "battery_array": [
                {
                    "uid": 1,
                    "name": "bess",
                    "bus": "b3",
                    "input_efficiency": 0.95,
                    "output_efficiency": 0.95,
                    "emin": 0,
                    "emax": 120,
                    "eini": 30,
                    "efin": 30,
                    "pmax_charge": 40,
                    "pmax_discharge": 40,
                    "capacity": 120,
                },
            ],
            "commitment_array": [
                {
                    "uid": 1,
                    "name": "coal_uc",
                    "generator": "coal",
                    "pmin": 80,
                    "ramp_up": 90,
                    "ramp_down": 90,
                    "min_up_time": 8,
                    "min_down_time": 8,
                    "startup_cost": 2000,
                    "initial_power": 120,
                    **uc,
                },
                {
                    "uid": 2,
                    "name": "ccgt_uc",
                    "generator": "ccgt",
                    "pmin": 40,
                    "ramp_up": 240,
                    "ramp_down": 240,
                    "min_up_time": 3,
                    "min_down_time": 2,
                    "startup_cost": 500,
                    "initial_power": 40,
                    **uc,
                },
                {
                    "uid": 3,
                    "name": "peaker_uc",
                    "generator": "peaker",
                    "pmin": 10,
                    "ramp_up": 480,
                    "ramp_down": 480,
                    "startup_cost": 50,
                    "relax": False,
                    "initial_status": 0,
                    "initial_hours": 24,
                },
            ],
        },
    }


def replay(seed: int = 20261130) -> list[dict]:
    """1-min measurements 06:00-09:00: demand, solar with a cloud dip, ACE."""
    rng = np.random.default_rng(seed)
    rows: list[dict] = []
    for minute in range(360, 540):
        h = minute / 60.0
        k = int(h)
        frac = h - k
        nxt = min(k + 1, 23)
        for name, prof in (("d2", LOAD_B2), ("d3", LOAD_B3)):
            mw = prof[k] + frac * (prof[nxt] - prof[k]) + rng.normal(0.0, 1.0)
            rows.append(
                {
                    "minute": minute,
                    "kind": "demand",
                    "name": name,
                    "value": round(mw, 3),
                }
            )
        cloud = 0.45 if 440 <= minute < 455 else 1.0  # 15-min cloud passage
        avail = 160.0 * solar_cf(h) * cloud
        rows.append(
            {
                "minute": minute,
                "kind": "gen_avail",
                "name": "solar",
                "value": round(avail, 3),
            }
        )
        rows.append(
            {
                "minute": minute,
                "kind": "ace",
                "name": "area1",
                "value": round(rng.normal(0.0, 3.0), 3),
            }
        )
    return rows


def main() -> None:
    """Write the case and the snapshot stream."""
    (HERE / "sced_3b_solar.json").write_text(
        json.dumps(planning(), indent=1) + "\n", encoding="utf-8"
    )
    with (HERE / "snapshots_1min.csv").open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=["minute", "kind", "name", "value"])
        writer.writeheader()
        writer.writerows(replay())
    # Committed CSVs >= 4 KiB are stored as .csv.zst (docs/input-data.md).
    store_for_commit(HERE / "snapshots_1min.csv")


if __name__ == "__main__":
    main()
