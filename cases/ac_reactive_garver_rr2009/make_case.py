#!/usr/bin/env python3
"""Garver 6-bus, base topology + the Test-2 plan of Rahmani & Rashidinejad
(2009): (2-6), (3-5), (4-6)x2, one peak block, capacitor candidates at the
load buses, `ac_check_calibrate = voltage` with
`ac_check_calibrate_slack_q` (g1 at its Q limit is a deficit).

Data: Garver reactances / base topology (Romero et al. 2002, Table 2);
loads with Q = 0.2 P (760 MW / 152 MVAr); the operating point of the
paper's Fig. 5 (g3 345.93 MW, g6 268.00 MW, |V| 1.031 / 1.046 / 1.100 at
b1 / b3 / b6); Q limits [-10, 48 / 101 / 183] MVAr (Rider et al. 2007;
g3 at 101 MVAr in the paper's figures); r = x / 10 (gives the paper's AC losses); VAr
sources at 0.3 $/kvar (the paper's variable cost, fixed cost dropped).
Writes ac_reactive_garver_rr2009.json (and the _novar variant).
"""

import json
from pathlib import Path

X = {
    (1, 2): 0.40,
    (1, 4): 0.60,
    (1, 5): 0.20,
    (2, 3): 0.20,
    (2, 4): 0.40,
    (3, 5): 0.20,
    (2, 6): 0.30,
    (4, 6): 0.30,
}
CIRCUITS = [
    (1, 2),
    (1, 4),
    (1, 5),
    (2, 3),
    (2, 4),
    (3, 5),  # base
    (2, 6),
    (3, 5),
    (4, 6),
    (4, 6),
]  # Test-2 additions
LOAD = {1: 80, 2: 240, 3: 40, 4: 160, 5: 240}


def case(with_var: bool) -> dict:
    lines = []
    for k, (a, b) in enumerate(CIRCUITS, start=1):
        x = X[(a, b)]
        lines.append(
            {
                "uid": k,
                "name": f"l{a}_{b}_{k}",
                "bus_a": f"b{a}",
                "bus_b": f"b{b}",
                "reactance": x,
                "resistance": x / 10,
                "tmax_ab": 1000,
                "tmax_ba": 1000,
            }
        )
    system = {
        "name": "ac_reactive_garver_rr2009",
        "bus_array": [
            {
                "uid": i,
                "name": f"b{i}",
                "vmin_pu": 0.95,
                "vmax_pu": 1.10,
                **({"reference_theta": 0} if i == 1 else {}),
            }
            for i in range(1, 7)
        ],
        "generator_array": [
            {
                "uid": 1,
                "name": "g1",
                "bus": "b1",
                "gcost": 10,
                "pmax": 160,
                "vset": 1.031,
                "qmin": -10,
                "qmax": 48,
            },
            {
                "uid": 3,
                "name": "g3",
                "bus": "b3",
                "gcost": 10,
                "pmin": 345.93,
                "pmax": 345.93,
                "vset": 1.046,
                "qmin": -10,
                "qmax": 101,
            },
            {
                "uid": 6,
                "name": "g6",
                "bus": "b6",
                "gcost": 10,
                "pmin": 268.0,
                "pmax": 268.0,
                "vset": 1.100,
                "qmin": -10,
                "qmax": 183,
            },
        ],
        "demand_array": [
            {"uid": i, "name": f"d{i}", "bus": f"b{i}", "lmax": p, "qload": 0.2 * p}
            for i, p in LOAD.items()
        ],
        "line_array": lines,
    }
    if with_var:
        system["capacitor_array"] = [
            {
                "uid": i,
                "name": f"var_b{i}",
                "bus": f"b{i}",
                "capacity": 0,
                "expcap": 1,
                "expmod": 500,
                "capmax": 500,
                "annual_capcost": 300.0,
            }
            for i in LOAD
        ]
    mo = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "use_line_losses": False,
        "scale_objective": 1,
        "demand_fail_cost": 10000,
        "ac_check": "report",
        "ac_check_base_mva": 100,
        "ac_check_slack": "single",
    }
    if with_var:
        # the paper's g1 Q limit binds: slack Q beyond qmax is a deficit
        mo |= {
            "ac_check_calibrate": "voltage",
            "ac_check_calibrate_slack_q": True,
            "ac_check_iterations": 10,
        }
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": mo,
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 8760}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


here = Path(__file__).parent
for var, name in ((True, ""), (False, "_novar")):
    (here / f"ac_reactive_garver_rr2009{name}.json").write_text(
        json.dumps(case(var), indent=1) + "\n"
    )
