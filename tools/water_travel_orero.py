#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Orero & Irving 4-reservoir cascade with water travel times (LP form).

Literature test system for ``Waterway.travel_time``: Orero, S.O. & Irving,
M.R. (1998), IEEE Trans. Power Syst. 13(2):501-518,
doi:10.1109/59.667375; data as reproduced by Sindhu & Chandrasekharan
(NPSC 2002, Tables I-IV) and cross-checked against Duan & Jiang, Energies
15:4633 (2022) and Akram et al., Sustainability 14:11673 (2022).  The
cascade is 1 -> 3 (2 h), 2 -> 3 (3 h), 3 -> 4 (4 h), 4 -> sea; 24 hourly
periods; one equivalent thermal unit.

The paper model is nonlinear (P = f(V, Q), quadratic fuel cost).  This
script builds its LINEAR counterpart, identical in gtopt and in an
independent reference LP written straight from the paper's balance
(Sindhu eq. 7)::

    V(i,t) = V(i,t-1) + I(i,t) - Q(i,t) - S(i,t)
             + sum_{m upstream} [Q(m, t - tau_m) + S(m, t - tau_m)]

* production factor of each plant fixed at P(Vmid, Qmid) / Qmid;
* thermal cost linearised at 19.2 + 2 * 0.002 * 1500 = 25.2 $/MWh
  (the 5000 $/h fixed term is dropped: it is a constant);
* V(i,24) >= Vend, spill free and unbounded;
* lagged flows before t = 1 are 0 (papers) or a steady Q0 on the
  turbined path (variant ``q0``);
* variant ``periodic``: the 24 h are ONE periodic stage (a typical day,
  ``Stage.periodic``) and the lag wraps around the day,
  ``Q(m, (t - tau_m) mod 24)`` (gtopt ``model_options.
  periodic_water_travel = true``).

Units: the paper uses 10^4 m^3 and 10^4 m^3/h; gtopt gets hm^3 (x 0.01)
and m^3/s (x 1e4 / 3600).  The reference LP (scipy HiGHS) works in paper
units; its objective [$] is unit-free and must equal gtopt's.

Usage::

    python3 tools/water_travel_orero.py [--out cases/water_travel_orero]

writes ``orero_lag.json``, ``orero_lag_q0.json``, ``orero_nodelay.json``,
the ``orero_outlet*`` and ``orero_periodic*`` variants and
``expected.json`` (reference objectives) into ``--out``.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Any

import numpy as np
from scipy.optimize import linprog

T = 24
#: 10^4 m^3/h -> m^3/s
Q_TO_M3S = 1.0e4 / 3600.0
#: 10^4 m^3 -> hm^3
V_TO_HM3 = 0.01
THERMAL_COST = 19.2 + 2.0 * 0.002 * 1500.0
THERMAL_PMIN = 500.0
THERMAL_PMAX = 2500.0

#: plant -> (downstream plant or None, tau [h])
DOWNSTREAM = {1: (3, 2.0), 2: (3, 3.0), 3: (4, 4.0), 4: (None, 0.0)}
#: plant -> (Vmin, Vmax, Vini, Vend, Qmin, Qmax)
LIMITS = {
    1: (80.0, 150.0, 100.0, 120.0, 5.0, 15.0),
    2: (60.0, 120.0, 80.0, 70.0, 6.0, 15.0),
    3: (100.0, 240.0, 170.0, 170.0, 10.0, 30.0),
    4: (70.0, 160.0, 120.0, 140.0, 13.0, 25.0),
}
#: hydro power coefficients C1..C6
COEF = {
    1: (-0.0042, -0.42, 0.030, 0.90, 10.0, -50.0),
    2: (-0.0040, -0.30, 0.015, 1.14, 9.5, -70.0),
    3: (-0.0016, -0.30, 0.014, 0.55, 5.5, -40.0),
    4: (-0.0030, -0.31, 0.027, 1.44, 14.0, -90.0),
}
INFLOW: dict[int, list[float]] = {
    1: [
        10,
        9,
        8,
        7,
        6,
        7,
        8,
        9,
        10,
        11,
        12,
        10,
        11,
        12,
        11,
        10,
        9,
        8,
        7,
        6,
        7,
        8,
        9,
        10,
    ],
    2: [8, 8, 9, 9, 8, 7, 6, 7, 8, 9, 9, 8, 8, 9, 9, 8, 7, 6, 7, 8, 9, 9, 8, 8],
    3: [8.1, 8.2, 4, 2, 3, 4, 3, 2, 1, 1, 1, 2, 4, 3, 3, 2, 2, 2, 1, 1, 2, 2, 1, 0],
    4: [2.8, 2.4, 1.6] + [0.0] * 21,
}
DEMAND = [
    1370, 1390, 1360, 1290, 1290, 1410, 1650, 2000, 2240, 2320, 2230, 2310,
    2230, 2200, 2130, 2070, 2130, 2140, 2240, 2280, 2240, 2120, 1850, 1590,
]  # fmt: skip
PLANTS = (1, 2, 3, 4)


def production_factor(i: int) -> float:
    """MW per (10^4 m^3/h): P(Vmid, Qmid) / Qmid."""
    c1, c2, c3, c4, c5, c6 = COEF[i]
    vmin, vmax, _, _, qmin, qmax = LIMITS[i]
    v, q = 0.5 * (vmin + vmax), 0.5 * (qmin + qmax)
    return (c1 * v * v + c2 * q * q + c3 * v * q + c4 * v + c5 * q + c6) / q


def reference_lp(delays: bool, q0: dict[int, float], periodic: bool = False) -> float:
    """Solve the linear Orero-Irving cascade directly; return the cost [$].

    ``periodic``: the lag wraps around the day, ``src = (t - tau) mod T``
    (no history before t = 1).
    """
    # variables: Q(i,t), S(i,t), V(i,t) for each plant, then Ps(t)
    nv = 3 * len(PLANTS) * T + T

    def qi(i: int, t: int) -> int:
        return (i - 1) * 3 * T + t

    def si(i: int, t: int) -> int:
        return (i - 1) * 3 * T + T + t

    def vi(i: int, t: int) -> int:
        return (i - 1) * 3 * T + 2 * T + t

    def pi(t: int) -> int:
        return 3 * len(PLANTS) * T + t

    cost = np.zeros(nv)
    bounds: list[tuple[float | None, float | None]] = [(0.0, None)] * nv
    for i in PLANTS:
        vmin, vmax, _, vend, qmin, qmax = LIMITS[i]
        for t in range(T):
            bounds[qi(i, t)] = (qmin, qmax)
            bounds[si(i, t)] = (0.0, None)
            bounds[vi(i, t)] = (vend if t == T - 1 else vmin, vmax)
    for t in range(T):
        cost[pi(t)] = THERMAL_COST
        bounds[pi(t)] = (THERMAL_PMIN, THERMAL_PMAX)

    a_eq: list[np.ndarray] = []
    b_eq: list[float] = []
    for i in PLANTS:
        vini = LIMITS[i][2]
        ups = [m for m in PLANTS if DOWNSTREAM[m][0] == i]
        for t in range(T):
            row = np.zeros(nv)
            rhs = INFLOW[i][t]
            row[vi(i, t)] = 1.0
            if t > 0:
                row[vi(i, t - 1)] = -1.0
            else:
                rhs += vini
            row[qi(i, t)] += 1.0
            row[si(i, t)] += 1.0
            for m in ups:
                lag = int(DOWNSTREAM[m][1]) if delays else 0
                src = (t - lag) % T if periodic else t - lag
                if src >= 0:
                    row[qi(m, src)] -= 1.0
                    row[si(m, src)] -= 1.0
                else:
                    rhs += q0.get(m, 0.0)
            a_eq.append(row)
            b_eq.append(rhs)
    for t in range(T):
        row = np.zeros(nv)
        row[pi(t)] = 1.0
        for i in PLANTS:
            row[qi(i, t)] = production_factor(i)
        a_eq.append(row)
        b_eq.append(DEMAND[t])
    res = linprog(
        cost, A_eq=np.array(a_eq), b_eq=np.array(b_eq), bounds=bounds, method="highs"
    )
    if res.status != 0:
        raise RuntimeError(f"reference LP failed: {res.message}")
    return float(res.fun)


def gtopt_case(
    name: str,
    delays: bool,
    q0: dict[int, float],
    outlets: bool = False,
    periodic: bool = False,
) -> dict[str, Any]:
    """gtopt planning of the same linear cascade.

    ``outlets = False``: one turbine waterway and one spill waterway per
    plant, both carrying the delay.  ``outlets = True``: the same LP
    through the other two delayed links, a built-in-waterway turbine
    (``Turbine.junction_b`` + ``travel_time``; Qmin as the generator
    ``pmin``, Qmax as the turbine ``capacity``) and the reservoir spill
    (``spill_junction`` + ``spill_travel_time``).  ``periodic = True``:
    one periodic stage of 24 hourly blocks (``Stage.periodic``) instead of
    24 one-block stages, so the delays wrap around the day.
    """
    junctions: list[dict[str, Any]] = [{"uid": i, "name": f"j{i}"} for i in PLANTS] + [
        {"uid": 9, "name": "sea", "drain": True}
    ]
    waterways: list[dict[str, Any]] = []
    turbines: list[dict[str, Any]] = []
    generators: list[dict[str, Any]] = []
    reservoirs: list[dict[str, Any]] = []
    flows: list[dict[str, Any]] = []
    for i in PLANTS:
        vmin, vmax, vini, vend, qmin, qmax = LIMITS[i]
        down, tau = DOWNSTREAM[i]
        jb = down if down is not None else 9
        lag: dict[str, Any] = {}
        if delays and tau > 0.0:
            lag = {"travel_time": tau, "travel_mode": "lag"}
        generators.append(
            {
                "uid": i,
                "name": f"h{i}",
                "bus": 1,
                "gcost": 0.0,
                **({"pmin": production_factor(i) * qmin} if outlets else {}),
                "capacity": 500.0,
            }
        )
        if outlets:
            tur: dict[str, Any] = {
                "uid": i,
                "name": f"tur{i}",
                "junction_a": i,
                "generator": i,
                "production_factor": production_factor(i) / Q_TO_M3S,
                "capacity": qmax * Q_TO_M3S,
            }
            if down is not None:
                tur["junction_b"] = down
                tur.update(lag)
                if lag and q0.get(i, 0.0) > 0.0:
                    tur["initial_transit_flow"] = q0[i] * Q_TO_M3S
            turbines.append(tur)
        else:
            gen_ww = {
                "uid": 10 + i,
                "name": f"gen{i}",
                "junction_a": i,
                "junction_b": jb,
                "fmin": qmin * Q_TO_M3S,
                "fmax": qmax * Q_TO_M3S,
                **lag,
            }
            if lag and q0.get(i, 0.0) > 0.0:
                gen_ww["initial_transit_flow"] = q0[i] * Q_TO_M3S
            waterways.append(gen_ww)
            waterways.append(
                {
                    "uid": 20 + i,
                    "name": f"spill{i}",
                    "junction_a": i,
                    "junction_b": jb,
                    "fmin": 0.0,
                    **lag,
                }
            )
            turbines.append(
                {
                    "uid": i,
                    "name": f"tur{i}",
                    "waterway": 10 + i,
                    "generator": i,
                    "production_factor": production_factor(i) / Q_TO_M3S,
                }
            )
        spill: dict[str, Any] = {}
        if outlets:
            spill = {"spillway_cost": 0.0}
            if down is not None:
                spill["spill_junction"] = down
                spill.update({f"spill_{k}": v for k, v in lag.items()})
        reservoirs.append(
            {
                "uid": i,
                "name": f"r{i}",
                "junction": i,
                "capacity": vmax * V_TO_HM3,
                "emin": vmin * V_TO_HM3,
                "emax": vmax * V_TO_HM3,
                "eini": vini * V_TO_HM3,
                "efin": vend * V_TO_HM3,
                "flow_conversion_rate": 0.0036,
                **spill,
            }
        )
        flows.append(
            {
                "uid": i,
                "name": f"inflow{i}",
                "direction": 1,
                "junction": i,
                "discharge": (
                    [[[x * Q_TO_M3S for x in INFLOW[i]]]]
                    if periodic
                    else [[[x * Q_TO_M3S] for x in INFLOW[i]]]
                ),
            }
        )
    generators.append(
        {
            "uid": 9,
            "name": "thermal",
            "bus": 1,
            "gcost": THERMAL_COST,
            "pmin": THERMAL_PMIN,
            "capacity": THERMAL_PMAX,
        }
    )
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1,
                "demand_fail_cost": 10000,
                **({"use_water_travel_time": True} if delays else {}),
                **({"periodic_water_travel": True} if periodic else {}),
            },
        },
        "simulation": {
            "block_array": [{"uid": t + 1, "duration": 1.0} for t in range(T)],
            "stage_array": (
                [{"uid": 1, "first_block": 0, "count_block": T, "periodic": True}]
                if periodic
                else [
                    {"uid": t + 1, "first_block": t, "count_block": 1} for t in range(T)
                ]
            ),
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": name,
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [
                (
                    {"uid": 1, "name": "load", "bus": 1, "lmax": [list(DEMAND)]}
                    if periodic
                    else {"uid": 1, "name": "load", "bus": 1, "capacity": list(DEMAND)}
                )
            ],
            "generator_array": generators,
            "junction_array": junctions,
            "waterway_array": waterways,
            "turbine_array": turbines,
            "reservoir_array": reservoirs,
            "flow_array": flows,
        },
    }


def main(argv: list[str] | None = None) -> int:
    """Write the gtopt cases and the reference objectives."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--out",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "cases" / "water_travel_orero",
    )
    args = parser.parse_args(argv)
    args.out.mkdir(parents=True, exist_ok=True)
    q0 = {i: LIMITS[i][4] for i in PLANTS}  # steady Qmin before t = 1
    variants = {
        "orero_lag": (True, {}, False, False, "travel times 2/3/4 h, empty channels"),
        "orero_lag_q0": (
            True,
            q0,
            False,
            False,
            "travel times, steady Qmin in transit",
        ),
        "orero_nodelay": (False, {}, False, False, "instantaneous waterways"),
        "orero_outlet": (
            True,
            {},
            True,
            False,
            "delays on turbine outlets and reservoir spills, empty channels",
        ),
        "orero_outlet_q0": (
            True,
            q0,
            True,
            False,
            "delays on turbine outlets and spills, steady Qmin in transit",
        ),
        "orero_periodic": (
            True,
            {},
            False,
            True,
            "one periodic day, travel times wrapped around the day",
        ),
        "orero_periodic_outlet": (
            True,
            {},
            True,
            True,
            "one periodic day, delays on turbine outlets and spills wrapped",
        ),
    }
    expected: dict[str, Any] = {}
    for name, (delays, hist, outlets, periodic, desc) in variants.items():
        case = gtopt_case(name, delays, hist, outlets, periodic)
        path = args.out / f"{name}.json"
        path.write_text(json.dumps(case, indent=2) + "\n", encoding="utf-8")
        obj = reference_lp(delays, hist, periodic)
        expected[name] = {
            "description": f"Orero-Irving linear cascade: {desc}",
            "objective": obj,
            "rtol": 1e-6,
        }
        print(f"{name}: reference objective {obj:.4f} $")
    (args.out / "expected.json").write_text(
        json.dumps(expected, indent=2) + "\n", encoding="utf-8"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
