# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent nonlinear reference of the Cicconet & Almeida (2019) model.

Solves the medium-term hydrothermal dispatch of an 8pp1-dq41 system with
the source's NONLINEAR production function

    p = produt * (cv0 + cv1 * (v_ini + v_fin) / 2 - cq0 - cq1 * (q + u)) * q

and its quadratic thermal cost c0 + c1 P + c2 P^2 (P in p.u. of 100 MVA),
by sequential linear programming (first-order Taylor rows of p, a trust
region on q, u, v, and 64 secant segments of the quadratic), with scipy's
HiGHS.  It is a local optimum of the nonconvex problem (the paper's
Moment-SOS relaxation certifies a global one).  Every reported cost is
re-evaluated with the exact functions: the hydro power of the final flows
and volumes, the thermal power that closes the load, its exact quadratic.

Structures (``--structure``):

* ``two-stage`` (the paper's): month 1 decisions shared by all historical
  years (here-and-now), months 2-12 recourse per year;
* ``wait-and-see``: every year solved with perfect foresight.

It also evaluates a gtopt run (``--gtopt-out DIR --case JSON``): the
turbined and spilled flows and the volumes of gtopt's solution are put
through the exact head function, and the thermal power that closes the
load is priced with the exact quadratic.

Usage (from ``scripts/``, the almeida2gtopt reader is reused for parsing)::

    python ../cases/bra_hydro_sse2/reference_nlp.py DIR/SSE2.txt \\
        --structure two-stage [--gtopt-out out --case bra_hydro_sse2.json]
"""

from __future__ import annotations

import argparse
import csv
import json
import statistics
import sys
from pathlib import Path

import numpy as np
from almeida2gtopt.convert import (
    hydrological_years,
    incremental_inflows,
    stage_hours,
    total_mean_flow,
)
from almeida2gtopt.reader import HM3_PER_M3S_HOUR, read_inflows, read_system
from scipy.optimize import linprog
from scipy.sparse import lil_matrix

BASE = 100.0
SEGMENTS = 64  # secants of the quadratic (8 with --head fixed, as gtopt)


def thermal_cost(system, p_mw: float, hours: float) -> float:
    """Exact cost c1 P + c2 P^2 [$] of p_mw during hours (P in p.u. of 100 MVA).

    The constant c0 (paid every hour whatever the dispatch) is left out, as
    in the gtopt LP; it is reported apart (``c0_constant_usd``).
    """
    pu = p_mw / BASE
    return hours * (system.c1 * pu + system.c2 * pu * pu)


class Model:
    """Index bookkeeping of the SLP."""

    def __init__(  # pylint: disable=too-many-arguments
        self,
        system,
        years,
        hours,
        structure,
        tailrace_ref=None,
        fixed_kappa=None,
        segments=SEGMENTS,
    ):
        self.sys = system
        # {plant index: kappa [MW/(m3/s)]}: linear p = kappa q (the LP of
        # almeida2gtopt --head-model fixed); None: nonlinear head
        self.fixed_kappa = fixed_kappa
        self.segments = segments
        # None: exact afterbay cq0 + cq1 (q + u); else {plant index: fixed
        # outflow [m3/s]} (the simplification gtopt's production factor makes)
        self.tailrace_ref = tailrace_ref
        self.years = years
        self.hours = hours
        self.ns = len(years)
        self.nh = len(system.plants)
        self.prob = 1.0 / self.ns
        self.loads = [system.pd * f for f in system.factors]
        self.pmax = max(self.loads)
        self.structure = structure
        self.idx: dict[tuple, int] = {}
        n = 0
        for s in range(self.ns):
            for t in range(12):
                key_s = 0 if (structure == "two-stage" and t == 0) else s
                for i in range(self.nh):
                    for var in ("q", "u", "v", "g"):
                        k = (var, key_s, t, i)
                        if k not in self.idx:
                            self.idx[k] = n
                            n += 1
                for seg in range(self.segments):
                    k = ("p", key_s, t, seg)
                    if k not in self.idx:
                        self.idx[k] = n
                        n += 1
        self.n = n

    def key(self, s, t):
        return 0 if (self.structure == "two-stage" and t == 0) else s

    def col(self, var, s, t, i):
        return self.idx[(var, self.key(s, t), t, i)]


def first_stage_mean(years, nh):
    return [statistics.fmean(y[0][j] for y in years) for j in range(nh)]


def solve(model: Model, max_iter: int = 60, tol: float = 1e-7):
    """SLP with trust region; returns (x, history)."""
    sysm = model.sys
    plants = sysm.plants
    nh, ns = model.nh, model.ns
    first = first_stage_mean(model.years, nh)
    inflow = [
        [
            [first[i] if t == 0 else model.years[s][t][i] for i in range(nh)]
            for t in range(12)
        ]
        for s in range(ns)
    ]
    # start: half-full turbining, volumes at v0
    x = np.zeros(model.n)
    for s in range(ns):
        for t in range(12):
            for i, p in enumerate(plants):
                x[model.col("v", s, t, i)] = p.v0
                x[model.col("q", s, t, i)] = 0.5 * p.qmax
    width = model.pmax / model.segments
    seg_cost = [
        (sysm.c1 / BASE + sysm.c2 * (2 * k + 1) * width / BASE**2)
        for k in range(model.segments)
    ]
    radius = {
        "q": [p.qmax for p in plants],
        "v": [(p.vmax - p.vmin) + 1.0 for p in plants],
    }
    history = []
    best = None
    for it in range(max_iter):
        c = np.zeros(model.n)
        bounds = [(0.0, None)] * model.n
        a_eq = lil_matrix((0, model.n))
        eq_entries: list[dict[int, float]] = []
        eq_rhs: list[float] = []
        seen_first = set()
        for s in range(ns):
            for t in range(12):
                k = model.key(s, t)
                w = (
                    model.prob
                    if not (model.structure == "two-stage" and t == 0)
                    else 1.0
                )
                if (k, t) in seen_first:
                    continue
                seen_first.add((k, t))
                h = model.hours[t]
                # thermal
                for seg in range(model.segments):
                    j = model.idx[("p", k, t, seg)]
                    c[j] = w * h * seg_cost[seg]
                    bounds[j] = (0.0, width)
                # demand
                row = {
                    model.idx[("p", k, t, seg)]: 1.0 for seg in range(model.segments)
                }
                for i in range(nh):
                    row[model.col("g", s, t, i)] = 1.0
                eq_entries.append(row)
                eq_rhs.append(model.loads[t])
                for i, p in enumerate(plants):
                    jq, ju, jv, jg = (
                        model.col(v, s, t, i) for v in ("q", "u", "v", "g")
                    )
                    q0, u0, v0e = x[jq], x[ju], x[jv]
                    vprev0 = p.v0 if t == 0 else x[model.col("v", s, t - 1, i)]
                    rq, rv = radius["q"][i], radius["v"][i]
                    bounds[jq] = (max(0.0, q0 - rq), min(p.qmax, q0 + rq))
                    bounds[ju] = (max(0.0, u0 - 2 * rq), u0 + 2 * rq)
                    bounds[jv] = (max(p.vmin, v0e - rv), min(p.vmax, v0e + rv))
                    bounds[jg] = (0.0, p.capacity)
                    # water balance: v - vprev + k*(q+u) - k*sum_up(q+u) = k*inflow
                    kf = h * HM3_PER_M3S_HOUR
                    row = {jv: 1.0, jq: kf, ju: kf}
                    rhs = kf * inflow[s][t][i]
                    if t == 0:
                        rhs += p.v0
                    else:
                        row[model.col("v", s, t - 1, i)] = (
                            row.get(model.col("v", s, t - 1, i), 0.0) - 1.0
                        )
                    for up in sysm.upstream(p.index):
                        ui = up - 1
                        for var in ("q", "u"):
                            jj = model.col(var, s, t, ui)
                            row[jj] = row.get(jj, 0.0) - kf
                    eq_entries.append(row)
                    eq_rhs.append(rhs)
                    # g = f(q,u,vprev,v) linearised: g - dq q - du u - dv v - dvp vp = f0 - grad.x0
                    out0 = (
                        q0 + u0
                        if model.tailrace_ref is None
                        else model.tailrace_ref[p.index]
                    )
                    head0 = p.head(0.5 * (vprev0 + v0e), out0)
                    f0 = p.produt * head0 * q0
                    exact = model.tailrace_ref is None
                    dq = p.produt * (head0 - (p.cq1 * q0 if exact else 0.0))
                    du = -p.produt * p.cq1 * q0 if exact else 0.0
                    dvh = p.produt * 0.5 * p.cv1 * q0
                    if model.fixed_kappa is not None:
                        dq, du, dvh = model.fixed_kappa[p.index], 0.0, 0.0
                        f0 = dq * q0
                    row = {jg: 1.0, jq: -dq, ju: -du, jv: -dvh}
                    rhs = f0 - dq * q0 - du * u0 - dvh * v0e - dvh * vprev0
                    if t == 0:
                        rhs += dvh * p.v0
                    else:
                        jvp = model.col("v", s, t - 1, i)
                        row[jvp] = row.get(jvp, 0.0) - dvh
                    eq_entries.append(row)
                    eq_rhs.append(rhs)
        a_eq = lil_matrix((len(eq_entries), model.n))
        for r, row in enumerate(eq_entries):
            for j, v in row.items():
                a_eq[r, j] += v
        res = linprog(
            c, A_eq=a_eq.tocsr(), b_eq=np.array(eq_rhs), bounds=bounds, method="highs"
        )
        if res.status != 0:
            for key, rad in radius.items():
                radius[key] = [r * 0.5 for r in rad]
            history.append((it, None, "lp-fail"))
            continue
        cand = res.x
        true = evaluate(model, cand, inflow, own=True)
        cur = evaluate(model, x, inflow, own=True) if it else float("inf")
        if true <= cur + 1e-9:
            x = cand
            best = true
            history.append((it, true, "accept"))
            if cur - true < tol * max(1.0, abs(true)) and it > 3:
                break
        else:
            for key, rad in radius.items():
                radius[key] = [r * 0.5 for r in rad]
            history.append((it, true, "reject"))
    return x, history, best, inflow


def lp_objective(model: Model, x) -> float:
    """Expected thermal cost of *x* with the secant segments [$]."""
    sysm = model.sys
    width = model.pmax / model.segments
    total = 0.0
    for s in range(model.ns):
        for t in range(12):
            for seg in range(model.segments):
                cost = sysm.c1 / BASE + sysm.c2 * (2 * seg + 1) * width / BASE**2
                total += (
                    model.prob
                    * model.hours[t]
                    * cost
                    * x[model.idx[("p", model.key(s, t), t, seg)]]
                )
    return total


def evaluate(
    model: Model, x, inflow, energy: list | None = None, own: bool = False
) -> float:
    """Exact expected cost [$]: exact hydro power, thermal closes the load.

    With *energy* (a list) the expected hydro energy [MWh] is appended.
    """
    sysm = model.sys
    total = 0.0
    hydro_mwh = 0.0
    for s in range(model.ns):
        for t in range(12):
            hydro = 0.0
            for i, p in enumerate(sysm.plants):
                q = x[model.col("q", s, t, i)]
                u = x[model.col("u", s, t, i)]
                v = x[model.col("v", s, t, i)]
                vp = p.v0 if t == 0 else x[model.col("v", s, t - 1, i)]
                out = (
                    q + u
                    if not own or model.tailrace_ref is None
                    else model.tailrace_ref[p.index]
                )
                if own and model.fixed_kappa is not None:
                    hydro += min(p.capacity, model.fixed_kappa[p.index] * q)
                else:
                    hydro += min(
                        p.capacity, max(0.0, p.produt * p.head(0.5 * (vp + v), out) * q)
                    )
            pt = max(0.0, model.loads[t] - hydro)
            total += model.prob * thermal_cost(sysm, pt, model.hours[t])
            hydro_mwh += model.prob * hydro * model.hours[t]
    if energy is not None:
        energy.append(hydro_mwh)
    return total


def evaluate_gtopt(system, case_json: Path, out_dir: Path) -> dict:
    """Exact cost of a gtopt solution (see the module docstring)."""
    case = json.loads(case_json.read_text(encoding="utf-8"))
    hours = {b["uid"]: b["duration"] for b in case["simulation"]["block_array"]}
    prob = {
        s["uid"]: s["probability_factor"] for s in case["simulation"]["scenario_array"]
    }
    loads = [v[0] for v in case["system"]["demand_array"][0]["lmax"]]
    names = {p.name: p for p in system.plants}
    tb = {t["uid"]: t["name"][3:] for t in case["system"]["turbine_array"]}
    rs = {r["uid"]: r["name"][3:] for r in case["system"].get("reservoir_array", [])}
    ww = {w["uid"]: w["name"][3:] for w in case["system"].get("waterway_array", [])}
    jn = {j["uid"]: j["name"][2:] for j in case["system"]["junction_array"]}

    def read(kind: str, field: str) -> dict:
        data: dict = {}
        for f in sorted((out_dir / kind).glob(f"{field}_s*.csv")):
            with f.open(encoding="utf-8") as fh:
                for r in csv.DictReader(fh):
                    data[(int(r["scenario"]), int(r["stage"]), int(r["uid"]))] = float(
                        r["value"]
                    )
        return data

    q = read("Turbine", "flow_sol")
    spill = read("Waterway", "flow_sol")
    drain = read("Junction", "drain_sol")
    efin = read("Reservoir", "efin_sol")
    gen = read("Generator", "generation_sol")
    scen = sorted({k[0] for k in q})
    total = total_lp_hydro = total_true_hydro = 0.0
    for s in scen:
        vol = {p.name: p.v0 for p in system.plants}
        for t in range(1, 13):
            hydro_true = 0.0
            for uid, name in tb.items():
                p = names[name]
                qq = q.get((s, t, uid), 0.0)
                uu = sum(
                    v
                    for (ss, tt, w), v in spill.items()
                    if ss == s and tt == t and ww[w] == name
                )
                uu += sum(
                    v
                    for (ss, tt, j), v in drain.items()
                    if ss == s and tt == t and jn[j] == name
                )
                ruid = next((k for k, n in rs.items() if n == name), None)
                vend = efin.get((s, t, ruid), p.v0) if ruid is not None else p.v0
                vhat = 0.5 * (vol[name] + vend)
                vol[name] = vend
                hydro_true += min(
                    p.capacity, max(0.0, p.produt * p.head(vhat, qq + uu) * qq)
                )
            lp_hydro = sum(
                gen.get((s, t, g), 0.0) for g in range(1, len(system.plants) + 1)
            )
            pt = max(0.0, loads[t - 1] - hydro_true)
            total += prob[s] * thermal_cost(system, pt, hours[t])
            total_lp_hydro += prob[s] * lp_hydro * hours[t]
            total_true_hydro += prob[s] * hydro_true * hours[t]
    return {
        "exact_expected_cost_usd": total,
        "c0_constant_usd": system.c0 * sum(hours.values()),
        "lp_hydro_energy_mwh": total_lp_hydro,
        "exact_hydro_energy_mwh": total_true_hydro,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("system_file", type=Path)
    ap.add_argument("--inflows", type=Path, default=None)
    ap.add_argument(
        "--structure", choices=("two-stage", "wait-and-see"), default="two-stage"
    )
    ap.add_argument(
        "--head",
        choices=("nonlinear", "fixed"),
        default="nonlinear",
        help="fixed: the linear model of almeida2gtopt --head-model fixed "
        "(kappa at v0 and the mean natural flow, 8 thermal secants), solved "
        "as one extensive-form LP; its own cost is reported as lp_cost_usd",
    )
    ap.add_argument(
        "--tailrace",
        choices=("exact", "mean"),
        default="exact",
        help="exact afterbay of q + u (default) or fixed at the mean natural "
        "flow, as almeida2gtopt --tailrace-flow mean (the reported cost is "
        "always the exact one)",
    )
    ap.add_argument("--max-scenarios", type=int, default=None)
    ap.add_argument("--gtopt-out", type=Path, default=None)
    ap.add_argument("--case", type=Path, default=None)
    ap.add_argument("--json", type=Path, default=None, help="write the results here")
    args = ap.parse_args()
    system = read_system(args.system_file)
    stem = args.system_file.stem
    inflow_file = args.inflows or args.system_file.with_name(
        f"inflows_{ {'SSE2': 'SS2'}.get(stem, stem) }.txt"
    )
    history = read_inflows(inflow_file)
    offset = (5 - (history.first_month or 5)) % 12
    incr, _neg = incremental_inflows(system, history, "natural", "conserve", offset)
    years, _labels = hydrological_years(history, incr, 5)
    if args.max_scenarios:
        years = years[: args.max_scenarios]
    hours = stage_hours(5)
    result: dict = {"system": system.name, "scenarios": len(years)}
    if args.gtopt_out is not None:
        result["gtopt"] = evaluate_gtopt(system, args.case, args.gtopt_out)
    else:
        tref = None
        if args.tailrace == "mean":
            tref = total_mean_flow(system, incr)
        kappa = None
        if args.head == "fixed":
            tref = total_mean_flow(system, incr)
            kappa = {
                p.index: p.production_factor(p.v0, tref[p.index]) for p in system.plants
            }
        model = Model(
            system,
            years,
            hours,
            args.structure,
            tref,
            kappa,
            segments=8 if kappa is not None else SEGMENTS,
        )
        x, hist, own_cost, inflow = solve(model, max_iter=2 if kappa else 60)
        if kappa is not None:
            # objective of the extensive-form LP (thermal secants), the
            # quantity gtopt minimises; own_cost prices the same dispatch
            # with the exact quadratic
            result["lp_cost_usd"] = lp_objective(model, x)
            result["lp_dispatch_quadratic_cost_usd"] = own_cost
        energy: list = []
        best = evaluate(model, x, inflow, energy)
        constant = system.c0 * sum(hours)
        result.update(
            {
                "structure": args.structure,
                "tailrace": args.tailrace,
                "iterations": len(hist),
                "exact_expected_cost_usd": best,
                "exact_hydro_energy_mwh": energy[0],
                "c0_constant_usd": constant,
            }
        )
    text = json.dumps(result, indent=2)
    print(text)
    if args.json:
        args.json.write_text(text + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
