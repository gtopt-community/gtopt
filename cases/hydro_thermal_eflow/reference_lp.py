"""Independent extensive-form reference LP for the eflow_hydro_thermal case.

Hydro_thermal (SDDP.jl docs example, finite 3-stage variant) + environmental
minimum release on the total river release r = turbine + spill:
  fixed  : r >= F                     (Tennant 1976, % of mean annual flow)
  rule   : r >= clamp(a + k*Q_t, lo, hi)  (Richter et al. 2012 % of natural flow)
Solved (a) per scenario path (wait-and-see, = gtopt monolithic) and
(b) on the stagewise-independent scenario tree with hazard-decision
(= converged SDDP with apertures).
"""

import itertools
import json
import sys

import numpy as np
from scipy.optimize import linprog

W = [0.0, 3.0, 10.0]  # inflow realisations (SDDP.jl w_i)
D = 7.5  # constant demand
C = [1.0, 2.0, 3.0]  # thermal cost per stage (SDDP.jl t)
X0, XMIN, XMAX = 10.0, 5.0, 15.0
MAF = sum(W) / 3.0  # mean annual flow = 13/3
TENNANT = 0.4 * MAF  # Tennant "good" Apr-Sep: 40 % of MAF = 26/15


def fmin_of(variant, q):
    if variant == "none":
        return 0.0
    if variant in ("fixed", "fixed_soft"):
        return TENNANT
    if variant == "rule":  # min(Tennant, 80 % of natural flow)
        return min(max(0.8 * q, 0.0), TENNANT)
    if variant == "richter":  # 80 % of natural flow, uncapped
        return 0.8 * q
    raise ValueError(variant)


def solve(nodes, variant, penalty=1000.0):
    """nodes: list of (parent_idx or None, stage, inflow, prob)."""
    nv = 5  # x, gt, gh, sp, u
    n = len(nodes)
    c = np.zeros(nv * n)
    A_eq, b_eq, A_ub, b_ub, bounds = [], [], [], [], []
    soft = variant == "fixed_soft"
    for i, (par, t, q, p) in enumerate(nodes):
        o = nv * i
        c[o + 1] = p * C[t]
        c[o + 4] = p * penalty if soft else 0.0
        row = np.zeros(nv * n)  # x - x_par + gh + sp = q
        row[o] = 1.0
        row[o + 2] = 1.0
        row[o + 3] = 1.0
        rhs = q
        if par is None:
            rhs += X0
        else:
            row[nv * par] = -1.0
        A_eq.append(row)
        b_eq.append(rhs)
        row = np.zeros(nv * n)
        row[o + 1] = 1.0
        row[o + 2] = 1.0
        A_eq.append(row)
        b_eq.append(D)
        row = np.zeros(nv * n)  # -(gh + sp + u) <= -fmin
        row[o + 2] = row[o + 3] = row[o + 4] = -1.0
        A_ub.append(row)
        b_ub.append(-fmin_of(variant, q))
        bounds += [(XMIN, XMAX), (0, 100), (0, 50), (0, None), (0, None if soft else 0)]
    r = linprog(
        c,
        A_ub=np.array(A_ub),
        b_ub=b_ub,
        A_eq=np.array(A_eq),
        b_eq=b_eq,
        bounds=bounds,
        method="highs",
    )
    if r.status != 0:
        return None, None
    return r.fun, r.x.reshape(n, nv)


def path_nodes(path, prob):
    return [(None if t == 0 else t - 1, t, W[path[t]], prob) for t in range(3)]


def tree_nodes():
    nodes = []
    for k1 in range(3):
        i1 = len(nodes)
        nodes.append((None, 0, W[k1], 1 / 3))
        for k2 in range(3):
            i2 = len(nodes)
            nodes.append((i1, 1, W[k2], 1 / 9))
            for k3 in range(3):
                nodes.append((i2, 2, W[k3], 1 / 27))
    return nodes


out = {"tennant_fmin": TENNANT}
for v in ("none", "fixed", "fixed_soft", "rule", "richter"):
    res = {}
    # three constant hydrologies (monolithic JSON): dry / mid / wet
    for name, k in (("dry", 0), ("mid", 1), ("wet", 2)):
        f, x = solve(path_nodes((k, k, k), 1.0), v)
        res[name] = (
            None
            if f is None
            else {
                "cost": f,
                "release": [float(x[t, 2] + x[t, 3]) for t in range(3)],
                "turbine": [float(x[t, 2]) for t in range(3)],
                "volume": [float(x[t, 0]) for t in range(3)],
                "shortfall": [float(x[t, 4]) for t in range(3)],
            }
        )
    ok = [res[s]["cost"] for s in ("dry", "mid", "wet") if res[s]]
    res["expected_3"] = sum(ok) / 3 if len(ok) == 3 else None
    # wait-and-see over all 27 paths
    tot, feas = 0.0, True
    for path in itertools.product(range(3), repeat=3):
        f, _ = solve(path_nodes(path, 1.0), v)
        if f is None:
            feas = False
            break
        tot += f / 27
    res["ws_27"] = tot if feas else None
    f, _ = solve(tree_nodes(), v)
    res["tree_hd"] = f
    # tree value conditional on the first-stage inflow (= per-scene SDDP
    # lower bound of the eflow_*_sddp.json scenes first_dry/mid/wet)
    cond = []
    for k1 in range(3):
        nodes = [(None, 0, W[k1], 1.0)]
        for k2 in range(3):
            i2 = len(nodes)
            nodes.append((0, 1, W[k2], 1 / 3))
            for k3 in range(3):
                nodes.append((i2, 2, W[k3], 1 / 9))
        fc, _ = solve(nodes, v)
        cond.append(fc)
    res["tree_hd_by_first_stage"] = cond
    out[v] = res
json.dump(out, sys.stdout, indent=1)
