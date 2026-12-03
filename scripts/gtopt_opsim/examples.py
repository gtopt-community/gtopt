# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Built-in example scenario (``gtopt_opsim example``).

Three buses, the units of ``cases/sced_3b_solar`` (coal / CCGT / peaker
/ solar, same names, costs and ramps), a morning solar ramp with a
cloud passage, a CCGT trip at minute 20 and its return at minute 45,
DC line check with the congested ``l1_3`` corridor.

``match_case`` aligns the example with ``cases/sced_3b_solar`` for the
real engine (``--engine sced``): the demand profiles (about twice the
case's) become the case's hourly ``lmax``, and the initial commitment is
the case's morning one (coal alone covers the net load, the CCGT is off),
so the measured snapshots agree with the engine's forecasts and its
upstream schedule.
"""

from __future__ import annotations

import copy
from typing import Any

_EXAMPLE: dict[str, Any] = {
    "options": {"step_s": 4.0, "duration_s": 3600.0, "start_s": 23400.0, "seed": 1},
    "system": {"f0_hz": 50.0, "inertia_s": 4.0, "load_damping": 1.0},
    "scada": {"latency_s": 2.0, "noise_rel": 0.002, "noise_hz": 0.0005},
    "agc": {"cycle_s": 4.0, "allocation": "participation"},
    "engine": {
        "kind": "merit",
        "period_s": 300.0,
        "deadline_s": 60.0,
        "latency_s": 1.0,
        "fallback": "hold",
        "base_profile": "ramp",
    },
    "units": [
        {
            "name": "coal",
            "bus": "b1",
            "pmin": 80.0,
            "pmax": 200.0,
            "ramp_up": 1.5,
            "ramp_down": 1.5,
            "cost": [0.0, 20.0, 0.01],
            "delay_s": 10.0,
            "lag_s": 30.0,
            "pf": 1.0,
            "reg_up": 5.0,
            "reg_down": 5.0,
        },
        {
            "name": "ccgt",
            "bus": "b2",
            "pmin": 40.0,
            "pmax": 150.0,
            "ramp_up": 4.0,
            "ramp_down": 4.0,
            "cost": [0.0, 45.0, 0.02],
            "delay_s": 5.0,
            "lag_s": 15.0,
            "pf": 2.0,
            "reg_up": 15.0,
            "reg_down": 15.0,
        },
        {
            "name": "peaker",
            "bus": "b2",
            "pmin": 0.0,
            "pmax": 80.0,
            "ramp_up": 8.0,
            "ramp_down": 8.0,
            "cost": [0.0, 90.0, 0.0],
            "delay_s": 2.0,
            "lag_s": 5.0,
            "pf": 1.0,
            "reg_up": 20.0,
            "reg_down": 0.0,
        },
        {
            "name": "solar",
            "bus": "b3",
            "pmin": 0.0,
            "pmax": 160.0,
            "cost": [0.0, 0.0, 0.0],
            "droop": None,
            "agc": False,
            "profile": "solar",
        },
    ],
    "demands": [
        {"name": "d2", "bus": "b2", "profile": "load_d2"},
        {"name": "d3", "bus": "b3", "profile": "load_d3"},
    ],
    "profiles": {
        "load_d2": {
            "kind": "daily",
            "base": 200.0,
            "peak": 40.0,
            "peak_h": 20.0,
            "error": {"sigma_rel": 0.01, "phi_per_min": 0.95},
        },
        "load_d3": {
            "kind": "daily",
            "base": 110.0,
            "peak": 20.0,
            "peak_h": 20.0,
            "error": {"sigma_rel": 0.01, "phi_per_min": 0.95},
        },
        "solar": {
            "kind": "points",
            "points": [[0.0, 10.0], [3600.0, 130.0]],
            "error": {"sigma_rel": 0.02, "phi_per_min": 0.9},
            "shocks": [[2400.0, 2700.0, 0.5]],
        },
    },
    "network": {
        "check": "dc",
        "buses": ["b1", "b2", "b3"],
        "lines": [
            {"name": "l1_2", "bus_a": "b1", "bus_b": "b2", "rating": 250.0},
            {"name": "l2_3", "bus_a": "b2", "bus_b": "b3", "rating": 250.0},
            {"name": "l1_3", "bus_a": "b1", "bus_b": "b3", "rating": 90.0},
        ],
    },
    "events": ["20m trip ccgt", "45m restore ccgt"],
}


#: Hourly ``lmax`` [MW] of the demands of ``cases/sced_3b_solar``.
CASE_LOADS: dict[str, tuple[float, ...]] = {
    "d2": (70, 65, 62, 60, 62, 70, 85, 100, 105, 104, 102, 100,
           98, 97, 98, 102, 110, 125, 135, 130, 118, 105, 90, 78),
    "d3": (80, 76, 74, 72, 74, 80, 95, 110, 115, 112, 110, 108,
           106, 105, 108, 112, 120, 135, 140, 136, 124, 110, 98, 86),
}  # fmt: skip


def hourly_points(
    hourly: tuple[float, ...], start_s: float, duration_s: float
) -> list[list[float]]:
    """Step ``points`` (scenario time) of an hourly-of-day series."""
    pts: list[list[float]] = []
    h0 = int(start_s // 3600.0)
    for h in range(h0, int((start_s + duration_s) // 3600.0) + 1):
        v = float(hourly[h % 24])
        t_a = max(0.0, h * 3600.0 - start_s)
        t_b = (h + 1) * 3600.0 - start_s - 1e-3
        pts += [[t_a, v], [t_b, v]]
    return pts


def example_scenario(match_case: bool = False) -> dict[str, Any]:
    """A fresh copy of the example scenario (``match_case``: see module)."""
    data = copy.deepcopy(_EXAMPLE)
    if match_case:
        start = float(data["options"]["start_s"])
        dur = float(data["options"]["duration_s"])
        for name, hourly in CASE_LOADS.items():
            prof = data["profiles"][f"load_{name}"]
            data["profiles"][f"load_{name}"] = {
                "kind": "points",
                "points": hourly_points(hourly, start, dur),
                "error": prof["error"],
            }
        hour = int(start // 3600.0) % 24
        solar0 = float(data["profiles"]["solar"]["points"][0][1])
        net = sum(h[hour] for h in CASE_LOADS.values()) - solar0
        for unit in data["units"]:
            if unit["name"] == "ccgt":
                unit["online"] = False
            elif unit["name"] == "coal":
                unit["p0"] = min(max(net, unit["pmin"]), unit["pmax"])
            elif unit["name"] == "peaker":
                unit["p0"] = 0.0
    return data
