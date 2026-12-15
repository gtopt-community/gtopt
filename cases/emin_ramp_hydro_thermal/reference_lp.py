#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent reference LP of the emin_ramp_hydro_thermal case.

    python reference_lp.py > reference.json

Written from the equations of README.md, not from gtopt (scipy/HiGHS):

    x_t = x_{t-1} + w_t - g_t - s_t           x_{-1} = eini
    g_t + th_t = D                            (g_t: hydro, th_t: thermal)
    floor_t <= x_t <= emax
    min  sum_t c_t th_t

with the analytic ramp floor of each variant:

    rate   : floor_t = min(emin, eini + rate * (t + 1))      (1-h stages)
    inflow : floor_t = min(emin, eini + sum_{k<=t} min_w w)   until it
             reaches emin, emin afterwards
    noramp : floor_t = emin  (infeasible in every hydrology: eini + w_0 < emin
             for w_0 in {1, 3})

Solved per hydrology (dry / mid / wet, = the monolithic JSON) and on the
stagewise-independent tree with hazard-decision, conditional on the
first-stage inflow (= the per-scene SDDP lower bound of the *_sddp JSON).
"""

from __future__ import annotations

import json
import sys

import numpy as np
from scipy.optimize import linprog

W = [1.0, 3.0, 10.0]
D = 7.5
C = [1.0, 2.0, 3.0]
EINI, EMIN, EMAX = 2.0, 5.0, 15.0
RATE = 0.5


def floors(variant: str) -> list[float]:
    """Analytic ramp floor of each stage (1-h stages)."""
    if variant == "noramp":
        return [EMIN] * 3
    out, level, done = [], EINI, False
    for _t in range(3):
        level += RATE if variant == "rate" else min(W)
        done = done or level >= EMIN
        out.append(EMIN if done else min(EMIN, level))
    return out


def solve(nodes: list, xmin: list[float]) -> tuple[float | None, list | None]:
    """nodes: (parent index or None, stage, inflow, probability)."""
    nv = 4  # x, th, g, s
    n = len(nodes)
    c = np.zeros(nv * n)
    a_eq, b_eq, bounds = [], [], []
    for i, (par, t, q, p) in enumerate(nodes):
        o = nv * i
        c[o + 1] = p * C[t]
        row = np.zeros(nv * n)
        row[o] = row[o + 2] = row[o + 3] = 1.0
        rhs = q + (EINI if par is None else 0.0)
        if par is not None:
            row[nv * par] = -1.0
        a_eq.append(row)
        b_eq.append(rhs)
        row = np.zeros(nv * n)
        row[o + 1] = row[o + 2] = 1.0
        a_eq.append(row)
        b_eq.append(D)
        bounds += [(xmin[t], EMAX), (0, 100), (0, 50), (0, None)]
    r = linprog(c, A_eq=np.array(a_eq), b_eq=b_eq, bounds=bounds, method="highs")
    if r.status != 0:
        return None, None
    return float(r.fun), r.x.reshape(n, nv).tolist()


def main() -> None:
    out: dict = {}
    for v in ("noramp", "rate", "inflow"):
        xmin = floors(v)
        res: dict = {"floor": xmin}
        costs = []
        for name, k in (("dry", 0), ("mid", 1), ("wet", 2)):
            nodes = [(None if t == 0 else t - 1, t, W[k], 1.0) for t in range(3)]
            f, x = solve(nodes, xmin)
            res[name] = (
                None
                if f is None
                else {
                    "cost": f,
                    "volume": [row[0] for row in x],
                }
            )
            costs.append(f)
        res["expected_3"] = None if None in costs else sum(costs) / 3
        cond = []
        for k1 in range(3):
            nodes = [(None, 0, W[k1], 1.0)]
            for k2 in range(3):
                i2 = len(nodes)
                nodes.append((0, 1, W[k2], 1 / 3))
                for k3 in range(3):
                    nodes.append((i2, 2, W[k3], 1 / 9))
            fc, _ = solve(nodes, xmin)
            cond.append(fc)
        res["tree_hd_by_first_stage"] = cond
        out[v] = res
    json.dump(out, sys.stdout, indent=1)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
