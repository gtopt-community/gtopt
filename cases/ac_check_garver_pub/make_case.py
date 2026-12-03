#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the published Garver 6-bus AC-TEP case as gtopt JSON.

Data: Garver (1970) with the AC data of the AC-TEP literature (Rider,
Garcia & Romero 2007), as distributed in MATPOWER form by
github.com/EdgarMorquecho/STNEP (garver_dina_cost_r.m): 230 kV, base
100 MVA, Qd = 0.2 Pd, r = x/10, |V| in [0.95, 1.05], generator Q in
[-10, Qmax] Mvar at 1.05 p.u.  The dummy +-1000 Mvar compensators of
that file are left out: reactive support comes from the AC check.

Each of the 15 corridors gets five separate candidate circuits (integer,
0 MW installed, one module each), so a second circuit halves the
corridor reactance as in the published models (gtopt's expansion
modules keep the line reactance fixed).  Investment cost per circuit in
10^3 US$ (annual_capcost = cost / rating over one 8760 h block).

usage: python make_case.py   -> ac_check_garver_pub.json (redispatch)
                                ac_check_garver_pub_fixed.json (fixed
                                generation of Rider's test 4 / Das 2018)
"""

import json
from pathlib import Path

ZB = 230.0**2 / 100.0  # Ohm per p.u.
PD = (80, 240, 40, 160, 240, 0)
EXISTING = (  # a, b, x [p.u.], rating [MW]
    (1, 2, 0.40, 120),
    (1, 4, 0.60, 100),
    (1, 5, 0.20, 120),
    (2, 3, 0.20, 120),
    (2, 4, 0.40, 120),
    (3, 5, 0.20, 120),
)
CORRIDORS = (  # a, b, x [p.u.], rating [MW], cost [10^3 US$]
    (1, 2, 0.40, 120, 40),
    (1, 3, 0.38, 120, 38),
    (1, 4, 0.60, 100, 60),
    (1, 5, 0.20, 120, 20),
    (1, 6, 0.68, 90, 68),
    (2, 3, 0.20, 120, 20),
    (2, 4, 0.40, 120, 40),
    (2, 5, 0.31, 120, 31),
    (2, 6, 0.30, 120, 30),
    (3, 4, 0.59, 102, 59),
    (3, 5, 0.20, 120, 20),
    (3, 6, 0.48, 120, 48),
    (4, 5, 0.63, 95, 63),
    (4, 6, 0.30, 120, 30),
    (5, 6, 0.61, 98, 61),
)
MAX_CIRCUITS = 5
GENS = ((1, 160, 48), (3, 370, 101), (6, 610, 183))  # bus, Pmax, Qmax
FIXED = {3: 322.22, 6: 297.13}  # Rider test 4 (Das et al. 2018, Tab. 2)


def line(uid, name, a, b, x, rating, **extra):
    """One circuit: r = x/10, Ohm at 230 kV, rated `rating` MVA."""
    return {
        "uid": uid,
        "name": name,
        "bus_a": a,
        "bus_b": b,
        "voltage": 230,
        "resistance": round(0.1 * x * ZB, 4),
        "reactance": round(x * ZB, 4),
        "tmax_ab": rating,
        "tmax_ba": rating,
        "smax": rating,
        **extra,
    }


def case(fixed: bool) -> dict:
    """The planning JSON (redispatch, or Rider's fixed generation)."""
    lines = [
        line(k + 1, f"e{a}_{b}", a, b, x, r, capacity=r)
        for k, (a, b, x, r) in enumerate(EXISTING)
    ]
    for a, b, x, r, cost in CORRIDORS:
        for n in range(1, MAX_CIRCUITS + 1):
            lines.append(
                line(
                    len(lines) + 1,
                    f"c{a}_{b}_{n}",
                    a,
                    b,
                    x,
                    r,
                    capacity=0,
                    expcap=r,
                    expmod=1,
                    integer_expmod=True,
                    annual_capcost=round(cost / r, 9),
                )
            )
    gens = []
    for bus, pmax, qmax in GENS:
        g = {
            "uid": bus,
            "name": f"g{bus}",
            "bus": bus,
            "gcost": 0,
            "pmin": 0,
            "pmax": pmax,
            "vset": 1.05,
            "qmin": -10,
            "qmax": qmax,
        }
        if fixed and bus in FIXED:
            g["pmin"] = g["pmax"] = FIXED[bus]
        gens.append(g)
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "line_losses_mode": "none",
                # unbuilt candidates must not tie angles (the published
                # DC / AC TEP models); the gtopt default is the plain KVL
                "candidate_line_kvl_disjunctive": True,
                "scale_objective": 1,
                "demand_fail_cost": 1e6,
                "ac_check": "report",
                "ac_check_blocks": "all",
                "ac_check_slack": "single" if fixed else "headroom",
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": 1, "duration": 8760}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ac_check_garver_pub" + ("_fixed" if fixed else ""),
            "bus_array": [
                {
                    "uid": i,
                    "name": f"b{i}",
                    "voltage": 230,
                    "vmin_pu": 0.95,
                    "vmax_pu": 1.05,
                    **({"reference_theta": 0} if i == 1 else {}),
                }
                for i in range(1, 7)
            ],
            "generator_array": gens,
            "demand_array": [
                {
                    "uid": i,
                    "name": f"d{i}",
                    "bus": i,
                    "lmax": [[p]],
                    "qload": [[0.2 * p]],
                }
                for i, p in enumerate(PD, start=1)
                if p > 0
            ],
            "line_array": lines,
        },
    }


def main() -> None:
    here = Path(__file__).parent
    for fixed, stem in ((False, ""), (True, "_fixed")):
        out = here / f"ac_check_garver_pub{stem}.json"
        out.write_text(json.dumps(case(fixed), indent=1) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
