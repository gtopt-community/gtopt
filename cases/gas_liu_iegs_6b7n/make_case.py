#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""IEGS-6-7 coupled power-gas system of Liu, Wang, Zeng & Zgheib (2023).

Source: R.-P. Liu, X. Wang, B. Zeng and R. Zgheib, "Modeling Load
Redistribution Attacks in Integrated Electricity-Gas Systems",
arXiv:2312.16712, 2023 (Tables V-IX: the deterministic lower-level
economic dispatch for given power / gas loads), with the authors'
public data workbook for IEGS-6-7.  Only the small numeric data is
transcribed here, with citation; the workbook is not redistributed.

The dispatch (lower level of the paper) is an LP: DC power flow,
Weymouth pipes ``f^2 = W^2 (pi_m - pi_n)``, a compressor
``pi_2 <= 2 pi_4`` (squared pressure), gas wells at a cost, gas-fired
units fuelled at their heat rate, priced power and gas shedding.  The
objective is coal G1's linear cost + well costs + shedding.

Data corrections (both checked against the published points):

* gas loads GL1 / GL2 / GL3 (shares 1/3, 1/2, 1/6) at nodes 1 / 2 / 3:
  the node column of the workbook (2, 1, 3) and the topology figure
  (2, 4, 5) reproduce none of the published objectives;
* line capacity 125 MW (the paper's Tables V-IX; the workbook says 120);
* unit commitment relaxed (pmin = 0): every published point is
  reproduced without it.

Units: power MW, gas km3/h (the paper's Sm3/h / 1000), so
``weymouth_k = 1e6 / W^2``, well cost 0.4 / 0.36 $/Sm3 = 400 / 360
$/km3, heat rates 0.04 / 0.05 km3/MWh, one 1-h block.  Pressure units
are not stated in the source (they cancel).

Writes ``gas_liu_iegs_6b7n.json`` (published point A1, Table V) and
``expected.json`` (every published point with this script's
independent scipy/HiGHS LP).  ``planning(point)`` builds any point.
Run: ``python3 cases/gas_liu_iegs_6b7n/make_case.py``.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import NamedTuple

import numpy as np
from scipy.optimize import linprog

HERE = Path(__file__).resolve().parent

#: (from bus, to bus, reactance p.u.)
LINES = [
    (1, 2, 0.17),
    (1, 4, 0.258),
    (2, 4, 0.197),
    (5, 6, 0.14),
    (2, 3, 0.037),
    (4, 5, 0.037),
    (3, 6, 0.018),
]
#: name: (bus, pmax MW, cost $/MWh, gas node or 0, heat rate Sm3/MWh)
GENERATORS = {
    "G1": (1, 220.0, 13.5, 0, 0.0),
    "G2": (2, 100.0, 0.0, 1, 40.0),
    "G3": (6, 50.0, 0.0, 3, 50.0),
}
#: power loads: (bus, share of the total, shedding cost $/MWh)
POWER_LOADS = {"PL1": (3, 0.2, 100.0), "PL2": (4, 0.4, 90.0), "PL3": (5, 0.4, 80.0)}
#: gas loads: (node, share of the total, shedding cost $/Sm3)
GAS_LOADS = {"GL1": (1, 1 / 3, 5.0), "GL2": (2, 0.5, 4.0), "GL3": (3, 1 / 6, 3.0)}
#: wells: (node, capacity Sm3/h, cost $/Sm3)
WELLS = {"GW1": (7, 5300.0, 0.4), "GW2": (6, 6000.0, 0.36)}
#: passive pipes (from, to, W) with f = W sqrt(pi_from - pi_to)
PIPES = [(2, 1, 50.6), (5, 2, 37.5), (6, 5, 45.3), (5, 3, 43.5), (7, 4, 50.1)]
#: compressor C1: 4 -> 2, pi_2 <= 2 pi_4
COMPRESSOR = (4, 2, 2.0)
PMIN = {1: 20.0, 2: 20.0, 3: 50.0, 4: 0.0, 5: 50.0, 6: 60.0, 7: 50.0}
PMAX = {1: 150.0, 2: 170.0, 3: 195.0, 4: 100.0, 5: 200.0, 6: 240.0, 7: 140.0}
#: Weymouth tangents per pipe in the gtopt case.
SEGMENTS = 32


class Point(NamedTuple):
    """One published dispatch: loads, injected deltas, limits, objective."""

    source: str
    power: float  # total power load [MW]
    gas: float  # total gas load [Sm3/h]
    d_power: tuple[float, float, float]  # delta on PL1..PL3 [MW]
    d_gas: tuple[float, float, float]  # delta on GL1..GL3 [Sm3/h]
    line_cap: float  # every line [MW]
    gas_cap: float  # every pipe and the compressor [Sm3/h]
    published: float  # objective [$]


Z3 = (0.0, 0.0, 0.0)
#: Published deterministic dispatch objectives (arXiv:2312.16712).
POINTS = {
    "A1": Point("Table V, A1", 352, 5324, Z3, Z3, 125, 6000, 7099.6),
    "A3": Point(
        "Table V, A3 (= Table VIII, M-R&D)",
        352,
        5324,
        (-35.2, 70.4, -35.2),
        (887.3, -1250.0, 362.7),
        125,
        6000,
        7592.4,
    ),
    "A4": Point(
        "Table V, A4 (= Table IX)",
        370,
        4800,
        (-37.0, 74.0, -37.0),
        (800.0, -500.0, -300.0),
        125,
        6000,
        8567.4,
    ),
    "A5": Point("Table V, A5", 252, 4324, Z3, Z3, 125, 6000, 4987.4),
    "A6": Point("Table V, A6", 52, 2324, Z3, Z3, 125, 6000, 1538.6),
    "VII_125": Point("Table VII, 125 MW / 7000", 302, 6324, Z3, Z3, 125, 7000, 6571.6),
    "VII_110": Point("Table VII, 110 MW / 5500", 302, 6324, Z3, Z3, 110, 5500, 6707.1),
    "VII_150": Point("Table VII, 150 MW / 8000", 302, 6324, Z3, Z3, 150, 8000, 6571.6),
    "VII_200": Point(
        "Table VII, 200 MW / 10000", 302, 6324, Z3, Z3, 200, 10000, 6571.6
    ),
    "VIII_U252": Point(
        "Table VIII, U-R&D, 252 MW / 6324",
        252,
        6324,
        (0.0, -100.8, 100.8),
        (-834.0, 1388.0, -554.0),
        125,
        6000,
        6190.3,
    ),
    "VIII_M252": Point(
        "Table VIII, M-R&D, 252 MW / 6324",
        252,
        6324,
        (0.0, -100.8, 100.8),
        (2108.0, -3162.0, 1054.0),
        125,
        6000,
        6395.0,
    ),
    "IX_352": Point(
        "Table IX, 352 MW / 5324, 125 / 7000",
        352,
        5324,
        (35.2, -70.4, 35.2),
        (358.3, -470.9, 112.6),
        125,
        7000,
        7513.8,
    ),
    "IX_ext2": Point(
        "Table IX, 370 MW / 4800, second extension",
        370,
        4800,
        (-37.0, 37.0, 0.0),
        (800.0, -800.0, 0.0),
        125,
        6000,
        8406.3,
    ),
}


def loads(p: Point) -> tuple[list[float], list[float]]:
    """Power loads [MW] and gas loads [Sm3/h] of a point."""
    pl = [p.power * s + d for (_, s, _), d in zip(POWER_LOADS.values(), p.d_power)]
    gl = [p.gas * s + d for (_, s, _), d in zip(GAS_LOADS.values(), p.d_gas)]
    return pl, gl


def reference_lp(p: Point, ntan: int = 400) -> dict:
    """Independent scipy/HiGHS LP of the paper's dispatch (tangent Weymouth).

    Columns: P1..P3, power shed x3, gas shed x3, theta 2..6, wells x2,
    pipe flows x5, compressor flow, pi 1..7.  Flows in Sm3/h.
    """
    pl, gl = loads(p)
    names = ["P1", "P2", "P3", "sp1", "sp2", "sp3", "sg1", "sg2", "sg3"]
    names += [f"th{b}" for b in range(2, 7)] + ["W1", "W2"]
    names += [f"f{i}" for i in range(len(PIPES))] + ["fc"]
    names += [f"pi{n}" for n in range(1, 8)]
    ix = {n: i for i, n in enumerate(names)}
    nv = len(names)
    cost = np.zeros(nv)
    bounds: list[tuple[float | None, float | None]] = [(0.0, 0.0)] * nv
    for k, (g, (_, pmax, c, _, _)) in enumerate(GENERATORS.items(), start=1):
        cost[ix[f"P{k}"]] = c
        bounds[ix[f"P{k}"]] = (0.0, pmax)
        del g
    for k, ((_, _, c), load) in enumerate(zip(POWER_LOADS.values(), pl), start=1):
        cost[ix[f"sp{k}"]] = c
        bounds[ix[f"sp{k}"]] = (0.0, load)
    for k, ((_, _, c), load) in enumerate(zip(GAS_LOADS.values(), gl), start=1):
        cost[ix[f"sg{k}"]] = c
        bounds[ix[f"sg{k}"]] = (0.0, load)
    for b in range(2, 7):
        bounds[ix[f"th{b}"]] = (None, None)
    for k, (_, cap, c) in enumerate(WELLS.values(), start=1):
        cost[ix[f"W{k}"]] = c
        bounds[ix[f"W{k}"]] = (0.0, cap)
    for i in range(len(PIPES)):
        bounds[ix[f"f{i}"]] = (0.0, p.gas_cap)
    bounds[ix["fc"]] = (0.0, p.gas_cap)
    for n in range(1, 8):
        bounds[ix[f"pi{n}"]] = (PMIN[n] ** 2, PMAX[n] ** 2)

    aeq, beq, aub, bub = [], [], [], []

    def th(bus: int) -> int | None:
        return None if bus == 1 else ix[f"th{bus}"]

    for bus in range(1, 7):
        row = np.zeros(nv)
        for k, (gb, *_rest) in enumerate(GENERATORS.values(), start=1):
            if gb == bus:
                row[ix[f"P{k}"]] += 1
        rhs = 0.0
        for k, ((lb, _, _), load) in enumerate(zip(POWER_LOADS.values(), pl), start=1):
            if lb == bus:
                row[ix[f"sp{k}"]] += 1
                rhs += load
        for a, b, x in LINES:
            for end, sign in ((a, 1.0), (b, -1.0)):
                if end == bus:
                    if (ta := th(a)) is not None:
                        row[ta] -= sign / x
                    if (tb := th(b)) is not None:
                        row[tb] += sign / x
        aeq.append(row)
        beq.append(rhs)
    for a, b, x in LINES:
        row = np.zeros(nv)
        if (ta := th(a)) is not None:
            row[ta] += 1 / x
        if (tb := th(b)) is not None:
            row[tb] -= 1 / x
        aub += [row, -row]
        bub += [p.line_cap, p.line_cap]
    for n in range(1, 8):
        row = np.zeros(nv)
        rhs = 0.0
        for k, (wn, _, _) in enumerate(WELLS.values(), start=1):
            if wn == n:
                row[ix[f"W{k}"]] += 1
        for i, (a, b, _) in enumerate(PIPES):
            row[ix[f"f{i}"]] += (b == n) - (a == n)
        c_in, c_out, _ = COMPRESSOR
        row[ix["fc"]] += (c_out == n) - (c_in == n)
        for k, ((gn, _, _), load) in enumerate(zip(GAS_LOADS.values(), gl), start=1):
            if gn == n:
                row[ix[f"sg{k}"]] += 1
                rhs += load
        for k, (_, _, _, node, hr) in enumerate(GENERATORS.values(), start=1):
            if node == n:
                row[ix[f"P{k}"]] -= hr
        aeq.append(row)
        beq.append(rhs)
    for i, (a, b, w) in enumerate(PIPES):
        for f0 in np.linspace(0.0, p.gas_cap, ntan):
            row = np.zeros(nv)  # pi_a - pi_b >= (2 f0 f - f0^2) / W^2
            row[ix[f"pi{a}"]] -= 1
            row[ix[f"pi{b}"]] += 1
            row[ix[f"f{i}"]] += 2 * f0 / w**2
            aub.append(row)
            bub.append(f0 * f0 / w**2)
    c_in, c_out, alpha = COMPRESSOR
    row = np.zeros(nv)
    row[ix[f"pi{c_out}"]] += 1
    row[ix[f"pi{c_in}"]] -= alpha
    aub.append(row)
    bub.append(0.0)
    res = linprog(
        cost,
        A_ub=np.array(aub),
        b_ub=bub,
        A_eq=np.array(aeq),
        b_eq=beq,
        bounds=bounds,
        method="highs",
    )
    assert res.status == 0, res.message
    x = res.x
    return {
        "objective": float(res.fun),
        "generation": {g: float(x[ix[f"P{k}"]]) for k, g in enumerate(GENERATORS, 1)},
        "wells": {w: float(x[ix[f"W{k}"]]) for k, w in enumerate(WELLS, 1)},
        "power_shed": {d: float(x[ix[f"sp{k}"]]) for k, d in enumerate(POWER_LOADS, 1)},
        "gas_shed": {d: float(x[ix[f"sg{k}"]]) for k, d in enumerate(GAS_LOADS, 1)},
    }


def planning(point: str) -> dict:
    """The gtopt planning of a published point (one 1-h block)."""
    p = POINTS[point]
    pl, gl = loads(p)
    buses = [{"uid": b, "name": f"b{b}"} for b in range(1, 7)]
    lines = [
        {
            "uid": i,
            "name": f"l{a}_{b}",
            "bus_a": f"b{a}",
            "bus_b": f"b{b}",
            "reactance": x,
            "tmax_ab": p.line_cap,
            "tmax_ba": p.line_cap,
        }
        for i, (a, b, x) in enumerate(LINES, start=1)
    ]
    gens = [
        {
            "uid": i,
            "name": g,
            "bus": f"b{bus}",
            "pmax": pmax,
            "capacity": pmax,
            "gcost": cost,
        }
        for i, (g, (bus, pmax, cost, _, _)) in enumerate(GENERATORS.items(), start=1)
    ]
    turbines = [
        {
            "uid": i,
            "name": f"{g}_gas",
            "generator": g,
            "gas_node": f"N{node}",
            "heat_rate": hr / 1000.0,
        }
        for i, (g, (_, _, _, node, hr)) in enumerate(
            ((g, v) for g, v in GENERATORS.items() if v[3]), start=1
        )
    ]
    demands = [
        {
            "uid": i,
            "name": d,
            "bus": f"b{bus}",
            "lmax": load,
            "fcost": cost,
        }
        for i, ((d, (bus, _, cost)), load) in enumerate(
            zip(POWER_LOADS.items(), pl), start=1
        )
    ]
    gas_demands = [
        {
            "uid": i,
            "name": d,
            "gas_node": f"N{node}",
            "load": load / 1000.0,
            "fail_cost": cost * 1000.0,
        }
        for i, ((d, (node, _, cost)), load) in enumerate(
            zip(GAS_LOADS.items(), gl), start=1
        )
    ]
    system = {
        "name": f"liu_iegs_6b7n_{point}",
        "bus_array": buses,
        "generator_array": gens,
        "demand_array": demands,
        "line_array": lines,
        "gas_node_array": [
            {"uid": n, "name": f"N{n}", "pmin": PMIN[n], "pmax": PMAX[n]}
            for n in range(1, 8)
        ],
        "gas_supply_array": [
            {
                "uid": i,
                "name": w,
                "gas_node": f"N{node}",
                "fmax": cap / 1000.0,
                "cost": cost * 1000.0,
            }
            for i, (w, (node, cap, cost)) in enumerate(WELLS.items(), start=1)
        ],
        "gas_demand_array": gas_demands,
        "gas_pipe_array": [
            {
                "uid": i,
                "name": f"P{a}_{b}",
                "gas_node_a": f"N{a}",
                "gas_node_b": f"N{b}",
                "weymouth_k": 1.0e6 / w**2,
                "fmax": p.gas_cap / 1000.0,
                "segments": SEGMENTS,
            }
            for i, (a, b, w) in enumerate(PIPES, start=1)
        ],
        "gas_compressor_array": [
            {
                "uid": 1,
                "name": "C4_2",
                "gas_node_in": f"N{COMPRESSOR[0]}",
                "gas_node_out": f"N{COMPRESSOR[1]}",
                "fmax": p.gas_cap / 1000.0,
                "max_ratio": COMPRESSOR[2] ** 0.5,
                "fuel_model": "none",
                "allow_bypass": False,
            }
        ],
        "gas_turbine_array": turbines,
    }
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1,
                "demand_fail_cost": 1000.0,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


def expected() -> dict:
    """Published objectives and the independent reference LP per point."""
    out = {}
    for name, p in POINTS.items():
        ref = reference_lp(p)
        out[name] = {"source": p.source, "published": p.published, "reference": ref}
    return out


def main() -> None:
    (HERE / "gas_liu_iegs_6b7n.json").write_text(
        json.dumps(planning("A1"), indent=1) + "\n"
    )
    exp = expected()
    (HERE / "expected.json").write_text(json.dumps(exp, indent=1) + "\n")
    for name, e in exp.items():
        ref = e["reference"]["objective"]
        print(f"{name:10s} published {e['published']:9.1f} reference {ref:10.3f}")


if __name__ == "__main__":
    main()
