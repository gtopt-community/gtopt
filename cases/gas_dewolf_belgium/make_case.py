#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""De Wolf & Smeers (2000) Belgian gas network as native gtopt cases.

Data: Table of nodes and arcs of D. De Wolf and Y. Smeers, "The gas
transmission problem solved by an extension of the simplex algorithm",
*Management Science* 46(11):1454-1465, 2000 (pp. 1463-1464), as
transcribed in the GAMS model library ``gastrans.gms`` (SEQ=217) and
MINLPLib instance ``gastrans``.  Only numeric data is used.

Writes three files:

* ``gas_dewolf_belgium.json`` -- the original cost minimisation (supply
  costs 2.28 / 1.68 $/MBTU, free supplies within their bounds); the
  published optimum is 89.08584 (MINLPLib best known, SCIP and SHOT;
  GAMS ``gastrans``);
* ``gas_dewolf_belgium_fixed.json`` -- the supply pattern of Bakhouya &
  De Wolf (2008), Tables 2-4, fixed, with the minimum-compression
  objective approximated by a flow-weighted cost on the compressor
  discharge (+) and suction (-) squared pressures;
* ``gas_dewolf_belgium_lng.json`` / ``gas_dewolf_belgium_lng_stock.json``
  -- the cost case with Zeebrugge (the LNG terminal of the network) as an
  ``LngTerminal`` feeding its gas node (``gas_node``, pending
  feat/lng-terminal-gas-node): spot LNG at the paper's price (same
  optimum, 89.08584) and a delivered sunk-cost cargo of 12 000 m3 LNG
  (7.2 Mm3 of gas) burnt first (89.08584 - 2.28 x 7.2 = 72.66984);
* ``expected.json`` -- the published values and this script's
  independent references (merit-order bound, exact Weymouth pressures
  of the published flows).

Both cases use ``weymouth_mode: linearized`` pipes and the gas SLP, so
at convergence the pipes satisfy the exact Weymouth equation.

Units: the paper gives flows in 10^6 standard m^3 per day (Mm3/d),
pressures in bar and the pipe constant ``C^2`` of
``f|f| = C^2 (p_i^2 - p_j^2)`` in (Mm3/d)^2/bar^2.  gtopt uses km3/h,
so ``f[km3/h] = f[Mm3/d] * 1000/24`` and
``weymouth_k = 1 / C^2 / (1000/24)^2`` [bar^2/(km3/h)^2].  One block of
24 h with a supply cost of ``c/1000`` $/km3 makes the gtopt objective
``sum_i c_i s_i`` in the paper's units ($/MBTU x Mm3/d).

Run: ``python3 cases/gas_dewolf_belgium/make_case.py``.
"""

from __future__ import annotations

import json
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent

#: km3/h per Mm3/d.
Q = 1000.0 / 24.0

#: Gas data (De Wolf & Smeers p. 1464; GAMS ``gastrans``).
T_GAS = 281.15  # K
RUGOSITY = 0.05  # mm
DENSITY = 0.616  # relative to air
Z_GAS = 0.8

#: name: (supply lower, supply upper [Mm3/d; negative = demand],
#:        pmin, pmax [bar], cost [$/MBTU])
NODES: dict[str, tuple[float, float, float, float, float]] = {
    "Anderlues": (0.0, 1.2, 0.0, 66.2, 0.0),
    "Antwerpen": (-4.034, -4.034, 30.0, 80.0, 0.0),
    "Arlon": (-0.222, -0.222, 0.0, 66.2, 0.0),
    "Berneau": (0.0, 0.0, 0.0, 66.2, 0.0),
    "Blaregnies": (-15.616, -15.616, 50.0, 66.2, 0.0),
    "Brugge": (-3.918, -3.918, 30.0, 80.0, 0.0),
    "Dudzele": (0.0, 8.4, 0.0, 77.0, 2.28),
    "Gent": (-5.256, -5.256, 30.0, 80.0, 0.0),
    "Liege": (-6.385, -6.385, 30.0, 66.2, 0.0),
    "Loenhout": (0.0, 4.8, 0.0, 77.0, 2.28),
    "Mons": (-6.848, -6.848, 0.0, 66.2, 0.0),
    "Namur": (-2.120, -2.120, 0.0, 66.2, 0.0),
    "Petange": (-1.919, -1.919, 25.0, 66.2, 0.0),
    "Peronnes": (0.0, 0.96, 0.0, 66.2, 1.68),
    "Sinsin": (0.0, 0.0, 0.0, 63.0, 0.0),
    "Voeren": (20.344, 22.012, 50.0, 66.2, 1.68),
    "Wanze": (0.0, 0.0, 0.0, 66.2, 0.0),
    "Warnand": (0.0, 0.0, 0.0, 66.2, 0.0),
    "Zeebrugge": (8.870, 11.594, 0.0, 77.0, 2.28),
    "Zomergem": (0.0, 0.0, 0.0, 80.0, 0.0),
}

#: (arc, from, to, diameter [mm], length [km], active)
ARCS: list[tuple[int, str, str, float, float, bool]] = [
    (1, "Zeebrugge", "Dudzele", 890.0, 4.0, False),
    (2, "Zeebrugge", "Dudzele", 890.0, 4.0, False),
    (3, "Dudzele", "Brugge", 890.0, 6.0, False),
    (4, "Dudzele", "Brugge", 890.0, 6.0, False),
    (5, "Brugge", "Zomergem", 890.0, 26.0, False),
    (6, "Loenhout", "Antwerpen", 590.1, 43.0, False),
    (7, "Antwerpen", "Gent", 590.1, 29.0, False),
    (8, "Gent", "Zomergem", 590.1, 19.0, False),
    (9, "Zomergem", "Peronnes", 890.0, 55.0, False),
    (10, "Voeren", "Berneau", 890.0, 5.0, True),
    (11, "Voeren", "Berneau", 395.0, 5.0, True),
    (12, "Berneau", "Liege", 890.0, 20.0, False),
    (13, "Berneau", "Liege", 395.0, 20.0, False),
    (14, "Liege", "Warnand", 890.0, 25.0, False),
    (15, "Liege", "Warnand", 395.0, 25.0, False),
    (16, "Warnand", "Namur", 890.0, 42.0, False),
    (17, "Namur", "Anderlues", 890.0, 40.0, False),
    (18, "Anderlues", "Peronnes", 890.0, 5.0, False),
    (19, "Peronnes", "Mons", 890.0, 10.0, False),
    (20, "Mons", "Blaregnies", 890.0, 25.0, False),
    (21, "Warnand", "Wanze", 395.5, 10.5, False),
    (22, "Wanze", "Sinsin", 315.5, 26.0, True),
    (23, "Sinsin", "Arlon", 315.5, 98.0, False),
    (24, "Arlon", "Petange", 315.5, 6.0, False),
]

#: The two compressor stations (active arcs 10+11 and 22): the pipe ends
#: at the suction node ``<town>`` and the station discharges into
#: ``<town>_out``, as in Bakhouya & De Wolf (2008), Table 3.
STATIONS = ("Berneau", "Sinsin")
#: Maximum compression ratio p_out / p_in (Bakhouya & De Wolf, Table 4).
MAX_RATIO = 1.6
#: Discharge pressure bound of the stations (Bakhouya & De Wolf, Table 5).
PMAX_OUT = 66.2

#: Published optimum of the cost minimisation (MINLPLib ``gastrans``,
#: best known objective, SCIP and SHOT; GAMS model library ``gastrans``).
PUBLISHED_OBJECTIVE = 89.08584

#: Bakhouya & De Wolf (2008), Table 3: supplies and demands [Mm3/d].
#: (Liege 6.365 and the 1 Mm3/d "taken and which remains at Voeren", as
#: printed; the table balances to 47.298 Mm3/d.)
FIXED_SUPPLY = {
    "Zeebrugge": 11.594,
    "Dudzele": 8.400,
    "Loenhout": 4.800,
    "Voeren": 20.344,
    "Anderlues": 1.200,
    "Peronnes": 0.960,
}
FIXED_DEMAND = {
    "Brugge": 3.918,
    "Antwerpen": 4.034,
    "Gent": 5.256,
    "Voeren": 1.0,
    "Liege": 6.365,
    "Namur": 2.120,
    "Mons": 6.848,
    "Blaregnies": 15.616,
    "Arlon": 0.222,
    "Petange": 1.919,
}
#: Bakhouya & De Wolf (2008), Table 2: optimal flows [Mm3/d] on the
#: merged arcs, signed in the arc's direction.
PUBLISHED_FLOWS = {
    "Zeebrugge-Dudzele": 11.594,
    "Dudzele-Brugge": 19.994,
    "Brugge-Zomergem": 16.076,
    "Loenhout-Antwerpen": 4.800,
    "Antwerpen-Gent": 0.766,
    "Gent-Zomergem": -4.490,
    "Zomergem-Peronnes": 11.586,
    "Voeren-Berneau": 19.344,
    "Berneau-Liege": 19.344,
    "Liege-Warnand": 12.979,
    "Warnand-Namur": 10.838,
    "Namur-Anderlues": 8.718,
    "Anderlues-Peronnes": 9.918,
    "Peronnes-Mons": 22.464,
    "Mons-Blaregnies": 15.616,
    "Warnand-Wanze": 2.141,
    "Wanze-Sinsin": 2.141,
    "Sinsin-Arlon": 2.141,
    "Arlon-Petange": 1.919,
}
#: Bakhouya & De Wolf (2008), Table 3: pressures [bar].
PUBLISHED_PRESSURES = {
    "Zeebrugge": 56.710,
    "Dudzele": 56.678,
    "Brugge": 56.532,
    "Zomergem": 54.869,
    "Loenhout": 56.174,
    "Antwerpen": 54.090,
    "Gent": 54.053,
    "Voeren": 50.000,
    "Berneau": 49.579,
    "Berneau_out": 57.820,
    "Liege": 56.126,
    "Warnand": 55.140,
    "Namur": 53.893,
    "Anderlues": 53.110,
    "Peronnes": 52.982,
    "Mons": 51.653,
    "Blaregnies": 50.000,
    "Wanze": 54.326,
    "Sinsin": 47.300,
    "Sinsin_out": 58.726,
    "Arlon": 27.520,
    "Petange": 25.000,
}
#: Bakhouya & De Wolf (2008), Table 4: compression ratios p_out / p_in.
PUBLISHED_RATIOS = {"Berneau": 1.166, "Sinsin": 1.242}

#: Pipe capacity [Mm3/d] (no capacity in the paper; non-binding).
FMAX = 60.0
#: Unserved gas [$/km3]: far above the supply cost (2.28e-3 $/km3).
FAIL_COST = 1.0
#: Flow-weighted squared-pressure cost of the compression surrogate
#: [$/(bar^2 h) per Mm3/d of station flow].
COMPRESSION_WEIGHT = 1.0e-6

#: LNG variants (pending LngTerminal.gas_node): gas per m3 of LNG
#: [km3/m3] (1 m3 LNG ~ 600 Sm3), the paper's Zeebrugge send-out
#: [Mm3/d], an illustrative non-binding tank [m3 LNG] and spot cargo
#: size [m3 LNG], and the delivered stock of the ``lng_stock`` variant.
REGAS_FACTOR = 0.6
ZEEBRUGGE_SENDOUT = (8.870, 11.594)
LNG_TANK = 400_000.0
LNG_SPOT_VOLUME = 25_000.0
LNG_STOCK = 12_000.0

#: planning variant -> path of its JSON (one case directory per CTest
#: case: ``add_e2e_case`` reads one ``output/`` per directory).
VARIANTS = {
    "cost": HERE / "gas_dewolf_belgium.json",
    "fixed": HERE.parent / "gas_dewolf_belgium_fixed" / "gas_dewolf_belgium_fixed.json",
    "lng": HERE.parent / "gas_dewolf_belgium_lng" / "gas_dewolf_belgium_lng.json",
    "lng_stock": HERE.parent
    / "gas_dewolf_belgium_lng"
    / "gas_dewolf_belgium_lng_stock.json",
}


def pipe_constant(diameter_mm: float, length_km: float) -> float:
    """C^2 of one pipe [(Mm3/d)^2/bar^2] (De Wolf & Smeers p. 1463)."""
    lam = 1.0 / (2.0 * math.log10(3.7 * diameter_mm / RUGOSITY)) ** 2
    return 96.074830e-15 * diameter_mm**5 / lam / Z_GAS / T_GAS / length_km / DENSITY


def merged_pipes() -> list[tuple[str, str, float]]:
    """Parallel arcs merged: ``C_eq = sum C_k``; returns (from, to, K).

    ``K = 1 / C_eq^2`` in bar^2/(Mm3/d)^2.
    """
    c_sum: dict[tuple[str, str], float] = {}
    for _, a, b, d, length, _ in ARCS:
        c_sum[(a, b)] = c_sum.get((a, b), 0.0) + math.sqrt(pipe_constant(d, length))
    return [(a, b, 1.0 / c**2) for (a, b), c in c_sum.items()]


def merit_order_bound() -> tuple[float, dict[str, float]]:
    """Cheapest supply mix ignoring the network (a lower bound)."""
    demand = -sum(lo for lo, hi, *_ in NODES.values() if hi < 0)
    supply = {n: lo for n, (lo, hi, *_) in NODES.items() if hi > 0}
    rest = demand - sum(supply.values())
    order = sorted(
        (n for n, (lo, hi, *_) in NODES.items() if hi > 0),
        key=lambda n: NODES[n][4],
    )
    for n in order:
        add = min(NODES[n][1] - supply[n], rest)
        supply[n] += add
        rest -= add
    cost = sum(NODES[n][4] * s for n, s in supply.items())
    return cost, supply


def tree_flows(injection: dict[str, float]) -> dict[str, float]:
    """Flows [Mm3/d] on the merged arcs of the tree for nodal injections.

    Leaf elimination: a node with one unsolved arc sends its net
    injection through it.  ``injection`` is supply minus demand.
    """
    arcs = [(a, b) for a, b, _ in merged_pipes()]
    net = {n: injection.get(n, 0.0) for n in NODES}
    flows: dict[str, float] = {}
    left = list(arcs)
    while left:
        for a, b in left:
            deg_a = sum(1 for x in left if a in x)
            deg_b = sum(1 for x in left if b in x)
            if deg_a == 1:
                flows[f"{a}-{b}"] = net[a]
                net[b] += net[a]
            elif deg_b == 1:
                flows[f"{a}-{b}"] = -net[b]
                net[a] += net[b]
            else:
                continue
            left.remove((a, b))
            break
    return flows


def _injection(fixed: bool) -> dict[str, float]:
    if fixed:
        inj = dict(FIXED_SUPPLY)
        for n, d in FIXED_DEMAND.items():
            inj[n] = inj.get(n, 0.0) - d
        return inj
    _, supply = merit_order_bound()
    inj = dict(supply)
    for n, (lo, hi, *_) in NODES.items():
        if hi < 0:
            inj[n] = lo
    return inj


def exact_pressures() -> dict[str, float]:
    """Exact Weymouth pressures of the published flows (Table 2).

    The tree splits at the two stations into three parts, each anchored
    at its binding bound in the published solution: Voeren 50 bar
    (upper bound of Table 5), Blaregnies 50 bar and Petange 25 bar
    (lower bounds).
    """
    drops = []
    for a, b, k in merged_pipes():
        f = PUBLISHED_FLOWS[f"{a}-{b}"]
        a_node = f"{a}_out" if a in STATIONS else a
        drops.append((a_node, b, k * f * abs(f)))
    pi = {"Voeren": 50.0**2, "Blaregnies": 50.0**2, "Petange": 25.0**2}
    changed = True
    while changed:
        changed = False
        for a, b, d in drops:
            if a in pi and b not in pi:
                pi[b] = pi[a] - d
                changed = True
            elif b in pi and a not in pi:
                pi[a] = pi[b] + d
                changed = True
    return {n: math.sqrt(v) for n, v in pi.items()}


def _lng_terminal(stock: bool) -> dict:
    """Zeebrugge as an LNG tank feeding its gas node (pending coupling).

    The paper's Zeebrugge supply (2.28 $/MBTU, send-out 8.870-11.594
    Mm3/d) becomes a terminal whose gas is bought as a continuous spot
    purchase at the same price per m3 of gas, so the cost optimum is
    unchanged.  ``stock``: a delivered (sunk-cost) cargo of
    ``LNG_STOCK`` m3 is in the tank and is burnt first.
    """
    terminal = {
        "uid": 1,
        "name": "Zeebrugge_LNG",
        "gas_node": "Zeebrugge",
        "regas_factor": REGAS_FACTOR,
        "emin": 0.0,
        "emax": LNG_TANK,
        "eini": 0.0,
        "sendout_min": ZEEBRUGGE_SENDOUT[0] * 1e6 / (REGAS_FACTOR * 1e3) / 24.0,
        "sendout_max": ZEEBRUGGE_SENDOUT[1] * 1e6 / (REGAS_FACTOR * 1e3) / 24.0,
        "spot_cargo_volume": LNG_SPOT_VOLUME,
        "spot_cargo_max": 1,
        "spot_cost": NODES["Zeebrugge"][4] / 1000.0 * REGAS_FACTOR,
        "spot_integer": False,
    }
    if stock:
        terminal["delivery"] = LNG_STOCK
    return terminal


def _system(variant: str) -> dict:
    fixed = variant == "fixed"
    lng = variant.startswith("lng")
    nodes: list[dict] = []
    supplies: list[dict] = []
    demands: list[dict] = []
    names = list(NODES) + [f"{s}_out" for s in STATIONS]
    for uid, name in enumerate(names, start=1):
        if name.endswith("_out"):
            pmin, pmax = 0.0, PMAX_OUT
        else:
            _, _, pmin, pmax, _ = NODES[name]
        if fixed and name == "Voeren":
            pmin = pmax = 50.0  # Bakhouya & De Wolf, Table 5
        node = {"uid": uid, "name": name, "pmin": pmin, "pmax": pmax}
        if fixed and name.endswith("_out"):
            station = name.removesuffix("_out")
            node["pressure_cost"] = COMPRESSION_WEIGHT * _station_flow(station)
        elif fixed and name in STATIONS:
            node["pressure_cost"] = -COMPRESSION_WEIGHT * _station_flow(name)
        nodes.append(node)
    for name, (lo, hi, _, _, cost) in NODES.items():
        if fixed:
            if name in FIXED_SUPPLY:
                lo = hi = FIXED_SUPPLY[name]
            elif hi > 0:
                lo = hi = 0.0
        if hi > 0 and not (lng and name == "Zeebrugge"):
            supplies.append(
                {
                    "uid": len(supplies) + 1,
                    "name": f"S_{name}",
                    "gas_node": name,
                    "fmin": lo * Q,
                    "fmax": hi * Q,
                    "cost": cost / 1000.0,
                }
            )
    dem = (
        FIXED_DEMAND
        if fixed
        else {n: -lo for n, (lo, hi, *_) in NODES.items() if hi < 0}
    )
    for name, load in dem.items():
        demands.append(
            {
                "uid": len(demands) + 1,
                "name": f"D_{name}",
                "gas_node": name,
                "load": load * Q,
                "fail_cost": FAIL_COST,
            }
        )
    pipes = []
    f0 = tree_flows(_injection(fixed))
    for uid, (a, b, k) in enumerate(merged_pipes(), start=1):
        pipes.append(
            {
                "uid": uid,
                "name": f"{a}-{b}",
                "gas_node_a": f"{a}_out" if a in STATIONS else a,
                "gas_node_b": b,
                "weymouth_k": k / Q**2,
                "fmax": FMAX * Q,
                "weymouth_mode": "linearized",
                "linearization": "tangent",
                "reference_flow": f0[f"{a}-{b}"] * Q,
            }
        )
    compressors = [
        {
            "uid": uid,
            "name": f"C_{s}",
            "gas_node_in": s,
            "gas_node_out": f"{s}_out",
            "fmax": FMAX * Q,
            "max_ratio": MAX_RATIO,
            "fuel_model": "none",
            "allow_bypass": False,
        }
        for uid, s in enumerate(STATIONS, start=1)
    ]
    system = {
        "name": f"dewolf_belgium_{variant}",
        "bus_array": [{"uid": 1, "name": "B"}],
        "gas_node_array": nodes,
        "gas_supply_array": supplies,
        "gas_demand_array": demands,
        "gas_pipe_array": pipes,
        "gas_compressor_array": compressors,
    }
    if lng:
        system["lng_terminal_array"] = [_lng_terminal(variant == "lng_stock")]
    return system


def _station_flow(station: str) -> float:
    return PUBLISHED_FLOWS["Voeren-Berneau" if station == "Berneau" else "Wanze-Sinsin"]


def planning(variant: str) -> dict:
    """The gtopt planning (one 24-h block)."""
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {"use_single_bus": True, "scale_objective": 1},
            "gas_options": {
                "slp_iterations": 100,
                "slp_tolerance": 1e-7,
                "slp_damping": 0.5,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 24}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": _system(variant),
    }


def expected() -> dict:
    """Published values and this script's independent references."""
    bound, supply = merit_order_bound()
    exact = exact_pressures()
    compression = sum(
        COMPRESSION_WEIGHT
        * _station_flow(s)
        * 24.0
        * (exact[f"{s}_out"] ** 2 - exact[s] ** 2)
        for s in STATIONS
    )
    return {
        "published": {
            "objective": PUBLISHED_OBJECTIVE,
            "fixed_flows": PUBLISHED_FLOWS,
            "fixed_pressures": PUBLISHED_PRESSURES,
            "fixed_ratios": PUBLISHED_RATIOS,
        },
        "merit_order": {"objective": bound, "supply": supply},
        "lng": {
            "objective": bound,
            "objective_stock": bound
            - NODES["Zeebrugge"][4] * LNG_STOCK * REGAS_FACTOR / 1000.0,
            "stock_gas_mm3": LNG_STOCK * REGAS_FACTOR / 1000.0,
        },
        "fixed_tree_flows": tree_flows(_injection(True)),
        "fixed_exact": {
            "pressures": exact,
            "ratios": {s: exact[f"{s}_out"] / exact[s] for s in STATIONS},
            "compression_objective": compression,
            "objective": compression
            + sum(NODES[n][4] * f for n, f in FIXED_SUPPLY.items()),
        },
        "units": {
            "flow": "Mm3/d (gtopt km3/h = Mm3/d * 1000/24)",
            "pressure": "bar",
            "objective": "$/MBTU x Mm3/d (paper units)",
        },
    }


def main() -> None:
    for variant, path in VARIANTS.items():
        path.write_text(json.dumps(planning(variant), indent=1) + "\n")
    exp = expected()
    (HERE / "expected.json").write_text(json.dumps(exp, indent=1) + "\n")
    print("merit-order bound", exp["merit_order"]["objective"])
    print("published        ", PUBLISHED_OBJECTIVE)


if __name__ == "__main__":
    main()
