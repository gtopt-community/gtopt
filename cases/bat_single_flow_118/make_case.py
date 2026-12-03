#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build ``bat_single_flow_118.json``: IEEE 118-bus, one week, ten BESS.

The network, generators and loads come from ``cases/ieee_118b``.  The
case adds a 168-hour load shape (night 1.2x, evening peak 2.0x of the
base load), a strict merit order (``gcost`` + 0.01 $/MWh per unit) and
ten batteries on the ten largest load buses.  Prices stay non-negative
(no binding line limits, no must-run), so ``battery_flow_mode = single``
must reproduce the ``split`` objective (Al Taha & Bitar 2024).

Usage::

    python cases/bat_single_flow_118/make_case.py
"""

from __future__ import annotations

import json
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "ieee_118b" / "ieee_118b.json"
TARGET = HERE / "bat_single_flow_118.json"
HOURS = 168
N_BATTERIES = 10


def load_factor(hour: int) -> float:
    """Daily load shape: 1.2 at night, up to 2.0 in the evening."""
    h = hour % 24
    if 6 <= h <= 22:
        return 1.2 + 0.8 * math.sin(math.pi * (h - 6) / 16.0)
    return 1.2


def build() -> dict:
    """Return the planning dict."""
    base = json.loads(SOURCE.read_text(encoding="utf-8"))
    system = base["system"]
    shape = [load_factor(h) for h in range(HOURS)]
    for dem in system["demand_array"]:
        lmax = float(dem["lmax"][0][0])
        dem["lmax"] = [[round(lmax * f, 4) for f in shape]]
    for k, gen in enumerate(system["generator_array"]):
        gen["gcost"] = round(float(gen["gcost"]) + 0.01 * k, 4)
    biggest = sorted(system["demand_array"], key=lambda d: -d["lmax"][0][0])[
        :N_BATTERIES
    ]
    system["battery_array"] = [
        {
            "uid": i + 1,
            "name": f"bess{i + 1}",
            "bus": dem["bus"],
            "input_efficiency": 0.92,
            "output_efficiency": 0.92,
            "annual_standing_loss": 0,
            "emin": 0,
            "emax": 400,
            "eini": 200,
            "efin": 200,
            "pmax_charge": 100,
            "pmax_discharge": 100,
            "capacity": 400,
            "use_state_variable": True,
            "daily_cycle": False,
        }
        for i, dem in enumerate(biggest)
    ]
    system["name"] = "bat_single_flow_118"
    return {
        "options": {
            "method": "monolithic",
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
                "battery_flow_mode": "single",
            },
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1} for h in range(HOURS)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": HOURS, "active": 1}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


def main() -> None:
    """Write the case file."""
    TARGET.write_text(json.dumps(build(), indent=1) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
