# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""T&D decomposition of a mixed gtopt planning: the algorithm and CLI.

Resource-directed Benders on the split of :mod:`opendss2gtopt.td_decomp`:

1. **Seed cuts** from *priced* subproblem solves (head energy at the
   master's marginal costs, investments free in their bounds): each is
   a valid lower bound of the subproblem value (a Lagrangian cut).
2. **Iterate**: the master (DC transmission, its investments, the head
   flows ``P``, ``alpha`` per subproblem or per subproblem and scenario
   group) gives the lower bound and a trial point; a box trust region
   around the incumbent stabilises the trial; every subproblem is solved
   at the trial with its head flows pinned (``P`` signed); the cuts
   ``alpha >= V + s.(P - P^) + r.(y - y^)`` go back to the master; the
   upper bound is the master's transmission cost plus the subproblem
   values.  Stop at ``(UB - LB) / UB <= tol``.
3. **Integer distribution investments** (``d_invest = "sub"``): the
   cuts come from the LP relaxation (``integer_cuts = "lp"``) or are
   strengthened with the MIP intercept of the priced subproblem
   (``"strengthened"``, Zou-Ahmed-Sun); the bound is then the master's.
   The **final MIP** solves each subproblem as a MIP at the final master
   point, fixes its plan and re-runs the loop on the head flows only;
   the gap is reported against the bound.  ``--lagrangian`` adds the
   Lagrangian dual at the incumbent's head prices as a certificate.
   With ``d_invest = "master"`` the investments are master columns and
   the loop is exact for integer plans (subproblems are LPs).

``opendss2gtopt-td-decomp CASE.json --gtopt BIN`` runs the monolithic
case and/or the decomposition and writes ``td_result.json``.
"""

from __future__ import annotations

import argparse
import copy
import json
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any
from gtopt_shared.check_options import parse_args_checked

from .td_decomp import (
    EXP,
    IMP,
    D_INVEST,
    GROUP_BY,
    CUT_FORMS,
    Cut,
    Split,
    Sub,
    TdOptions,
    alpha_name,
    build_master,
    nogood_row,
    pin_row,
    pin_sub,
    priced_sub,
    has_radiality,
    radial_plan,
    replicate_distribution,
    resource_name,
    size_of,
    split,
)
from .vad_decomp_run import GtoptRunner, Solved, read_solution

INTEGER_CUTS = ("lp", "strengthened")


# ── solving ─────────────────────────────────────────────────────────────


@dataclass
class Runner(GtoptRunner):
    """:class:`GtoptRunner` that records wall time and peak RSS per solve."""

    stats: dict[str, tuple[float, int]] = field(default_factory=dict)

    def __call__(self, planning: dict[str, Any], tag: str, mip: bool) -> Solved:
        d = self.workdir / tag
        d.mkdir(parents=True, exist_ok=True)
        case = d / "case.json"
        case.write_text(json.dumps(planning), encoding="utf-8")
        out = d / "out"
        t0 = time.perf_counter()
        with (d / "log.txt").open("w", encoding="utf-8") as log:
            with subprocess.Popen(  # noqa: S603 - argument list, no shell
                self.command(case, out, mip), stdout=log, stderr=subprocess.STDOUT
            ) as proc:
                _, status, usage = os.wait4(proc.pid, 0)
                proc.returncode = os.waitstatus_to_exitcode(status)
        dt = time.perf_counter() - t0
        self.stats[tag] = (dt, int(usage.ru_maxrss))
        if proc.returncode != 0:
            tail = (d / "log.txt").read_text(encoding="utf-8")[-800:]
            raise RuntimeError(
                f"gtopt failed on '{tag}' (rc {proc.returncode}): {tail}"
            )
        sol = read_solution(planning, out, dt)
        if sol.status != "optimal":
            raise RuntimeError(f"gtopt '{tag}': status {sol.status}")
        return sol


def _uid(pl: dict[str, Any], array: str, name: str) -> int | None:
    for el in pl["system"].get(array, []):
        if str(el["name"]) == name:
            return int(el["uid"])
    return None


def _dv(sol: Solved, name: str) -> float:
    uid = _uid(sol.planning, "decision_variable_array", name)
    return 0.0 if uid is None else sol.first("DecisionVariable", "value_sol", uid)


def _uc_dual(sol: Solved, name: str) -> float:
    uid = _uid(sol.planning, "user_constraint_array", name)
    if uid is None:
        raise KeyError(name)
    return sol.first("UserConstraint", "constraint_dual", uid)


@dataclass
class MasterPoint:
    """A solved master: objective, transmission cost, head flows, columns."""

    obj: float
    alpha: dict[tuple[str, int], float]
    p: dict[str, list[float]]  # "<sub>/<bus>" -> per block
    y: dict[str, float]  # resources and candidate copies
    lam: dict[str, list[float]]  # port bus -> balance dual [$/MWh]
    seconds: float
    built: dict[str, float] = field(default_factory=dict)
    #: price of the coupling rows (budget) in the master [$ per $]
    rprice: dict[str, float] = field(default_factory=dict)

    @property
    def upstream(self) -> float:
        """Master objective without the value-function columns."""
        return self.obj - sum(self.alpha.values())


def read_master(sp: Split, sol: Solved) -> MasterPoint:
    """Head flows, alphas, coupling columns and head prices of a master."""
    pl = sol.planning
    p: dict[str, list[float]] = {}
    lam: dict[str, list[float]] = {}
    for s in sp.subs:
        for port in s.ports:
            imp = sol.block(
                "Demand", "load_sol", _uid(pl, "demand_array", port.imp(s.name)) or 0
            )
            ex_uid = _uid(pl, "generator_array", port.exp(s.name))
            ex = (
                sol.block("Generator", "generation_sol", ex_uid)
                if ex_uid is not None
                else [0.0] * len(imp)
            )
            p[f"{s.name}/{port.bus}"] = [a - b for a, b in zip(imp, ex)]
            bus_uid = _uid(pl, "bus_array", port.bus)
            lam[port.bus] = sol.block("Bus", "balance_dual", bus_uid or 0)
    ng = len(sp.groups)
    alpha = {
        (s.name, g): _dv(sol, alpha_name(s.name, g, ng))
        for s in sp.subs
        for g in range(ng)
    }
    y = {}
    for s in sp.subs:
        for row in s.resources:
            y[resource_name(s.name, row)] = _dv(sol, resource_name(s.name, row))
        for c in s.candidates:
            if _uid(pl, "decision_variable_array", c.dv) is not None:
                y[c.dv] = _dv(sol, c.dv)
    built = {}
    for arr, cls in (("line_array", "Line"), ("generator_array", "Generator")):
        for el in pl["system"].get(arr, []):
            if "expcap" in el:
                v = sol.first(cls, "capainst_sol", int(el["uid"]))
                if v > 1e-6:
                    built[str(el["name"])] = v
    rprice = {}
    for row in sp.master_budget_rows:
        if _uid(pl, "user_constraint_array", row) is not None:
            rprice[row] = abs(_uc_dual(sol, row))
    return MasterPoint(
        obj=sol.obj,
        alpha=alpha,
        p=p,
        y=y,
        lam=lam,
        seconds=sol.seconds,
        built=built,
        rprice=rprice,
    )


@dataclass
class SubEval:
    """A subproblem solved at a master point (one scenario group)."""

    sub: str
    group: int
    value: float
    cut: Cut | None
    seconds: float
    feasible: bool = True
    built: dict[str, float] = field(default_factory=dict)


def _sub_built(sub: Sub, sol: Solved) -> dict[str, float]:
    out = {}
    pl = sol.planning
    for c in sub.candidates:
        cls = "Line" if c.kind == "line" else "Generator"
        arr = "line_array" if c.kind == "line" else "generator_array"
        uid = _uid(pl, arr, c.name)
        v = sol.first(cls, "capainst_sol", uid) if uid is not None else 0.0
        if v > 1e-6:
            out[c.name] = v
    return out


def eval_sub(  # pylint: disable=too-many-arguments,too-many-locals
    sp: Split,
    sub: Sub,
    group: int,
    pt: MasterPoint,
    runner: Runner,
    tag: str,
    *,
    mip: bool = False,
    fixed_plan: bool = False,
) -> SubEval:
    """Solve *sub* (scenario group *group*) pinned at master point *pt*
    and build its cut."""
    p_hat = {port.bus: pt.p[f"{sub.name}/{port.bus}"] for port in sub.ports}
    x_hat = None
    if any(c.dv in pt.y for c in sub.candidates) and not fixed_plan:
        x_hat = {c.dv: pt.y[c.dv] for c in sub.candidates}
        built = {c.name: x_hat[c.dv] for c in sub.candidates}
        if has_radiality(sub) and not radial_plan(sp, sub, built):
            return SubEval(sub.name, group, float("inf"), None, 0.0, feasible=False)
    pl = pin_sub(sp, sub, p_hat, group=group, resources=pt.y, x_hat=x_hat)
    sol = runner(pl, tag, mip)
    idx = sp.groups[group]
    w = sp.weights
    slope: dict[str, list[float]] = {}
    point: dict[str, list[float]] = {}
    for port in sub.ports:
        lam = sol.block("Bus", "balance_dual", _uid(pl, "bus_array", port.bus) or 0)
        s = [0.0] * sp.nblocks
        pp = [0.0] * sp.nblocks
        for k, i in enumerate(idx):
            s[i] = -lam[k] * w[i]
            pp[i] = p_hat[port.bus][i]
        slope[port.bus] = s
        point[port.bus] = pp
    rslope: dict[str, float] = {}
    rpoint: dict[str, float] = {}
    if not mip:
        for row in sub.resources:
            rn = resource_name(sub.name, row)
            rslope[rn] = _uc_dual(sol, row)
            rpoint[rn] = pt.y[rn]
        if x_hat is not None:
            for c in sub.candidates:
                rslope[c.dv] = _uc_dual(sol, pin_row(c)) * c.expcap
                rpoint[c.dv] = x_hat[c.dv]
    cut = Cut(value=sol.obj, point=point, slope=slope, rpoint=rpoint, rslope=rslope)
    return SubEval(
        sub.name,
        group,
        sol.obj,
        None if mip else cut,
        sol.seconds,
        built=_sub_built(sub, sol),
    )


def priced_cut(  # pylint: disable=too-many-arguments
    sp: Split,
    sub: Sub,
    prices: dict[str, list[float]],
    runner: Runner,
    tag: str,
    *,
    mip: bool,
    group: int = 0,
    rprices: dict[str, float] | None = None,
    x_hat: dict[str, float] | None = None,
) -> tuple[Cut, float, Response]:
    """Lagrangian cut of *sub* at head *prices* [$/MWh] and resource
    prices *rprices* (cost per unit of ``B``): ``alpha >= L + s.P + r.B``
    with ``s_t = -price_t w_t``, ``r = -rprice``.  Valid for the MIP
    value function when *mip*.  Returns the cut, ``L`` and the response."""
    pl = priced_sub(sp, sub, prices, group=group, resource_prices=rprices, x_hat=x_hat)
    sol = runner(pl, tag, mip)
    w = sp.weights
    idx = set(sp.groups[group])
    slope = {
        port.bus: [
            -pr * wt if i in idx else 0.0
            for i, (pr, wt) in enumerate(zip(prices[port.bus], w))
        ]
        for port in sub.ports
    }
    point = {port.bus: [0.0] * sp.nblocks for port in sub.ports}
    rslope = {k: -v for k, v in (rprices or {}).items()}
    rpoint = {k: 0.0 for k in rslope}
    if x_hat is not None and not mip:
        for c in sub.candidates:
            rslope[c.dv] = _uc_dual(sol, pin_row(c)) * c.expcap
            rpoint[c.dv] = x_hat[c.dv]
    # the subproblem's response: head flows, budget shares and V there
    resp_p: dict[str, list[float]] = {}
    energy = 0.0
    order = sp.groups[group]
    for port in sub.ports:
        imp = sol.block(
            "Generator",
            "generation_sol",
            _uid(pl, "generator_array", f"{IMP}_{port.bus}") or 0,
        )
        exp = sol.block(
            "Demand", "load_sol", _uid(pl, "demand_array", f"{EXP}_{port.bus}") or 0
        )
        full = [0.0] * sp.nblocks
        for k, i in enumerate(order):
            full[i] = imp[k] - exp[k]
            energy += prices[port.bus][i] * w[i] * full[i]
        resp_p[port.bus] = full
    resp_y = {k: _dv(sol, k) for k in (rprices or {})}
    value = sol.obj - energy - sum(v * resp_y[k] for k, v in (rprices or {}).items())
    cut = Cut(value=sol.obj, point=point, slope=slope, rpoint=rpoint, rslope=rslope)
    return cut, sol.obj, Response(p=resp_p, y=resp_y, value=value)


@dataclass
class Response:
    """A priced subproblem's primal answer: head flows, shares, V there."""

    p: dict[str, list[float]]
    y: dict[str, float]
    value: float


# ── the loop ────────────────────────────────────────────────────────────


@dataclass
class Algo:  # pylint: disable=too-many-instance-attributes
    """Algorithm options."""

    max_iter: int = 60
    tol: float = 1e-6
    trust: bool = True
    trust_frac: float = 0.5
    integer_cuts: str = "lp"
    final_mip: bool = True
    lagrangian: bool = False
    jobs: int = 1
    seed_prices: tuple[float, ...] | None = None
    #: each iteration also add the priced (Lagrangian) cut of every
    #: subproblem at the master's head prices
    price_cuts: bool = True


@dataclass
class TdResult:  # pylint: disable=too-many-instance-attributes
    """Outcome of a decomposed run."""

    lb: float
    ub: float
    gap: float
    iterations: int
    history: list[dict[str, Any]]
    plan_t: dict[str, float]
    plan_d: dict[str, dict[str, float]]
    seconds: float
    master_size: dict[str, int]
    lp_bound: float | None = None
    lagrangian_bound: float | None = None
    final: dict[str, Any] | None = None
    peak_rss_kb: int = 0
    solves: int = 0


def _seed_prices(sp: Split, given: tuple[float, ...] | None) -> list[float]:
    if given:
        return list(given)
    costs = sorted(
        {
            float(g["gcost"])
            for g in sp.master.get("system", {}).get("generator_array", [])
            if isinstance(g.get("gcost"), (int, float)) and float(g["gcost"]) > 0.0
        }
    )
    return costs or [0.0]


def _box(
    sp: Split, inc: MasterPoint, frac: float
) -> dict[str, tuple[list[float], list[float]]]:
    out = {}
    for key, p in inc.p.items():
        peak = max((abs(v) for v in p), default=0.0)
        half = [frac * max(abs(v), 0.05 * peak, 1e-2) for v in p]
        out[key] = ([v - h for v, h in zip(p, half)], [v + h for v, h in zip(p, half)])
    return out


def _inside(pt: MasterPoint, box: dict[str, tuple[list[float], list[float]]]) -> bool:
    tol = 1e-6
    return all(
        lo - tol <= v <= hi + tol
        for key, p in pt.p.items()
        for v, lo, hi in zip(p, *box[key])
    )


def _binding(pt: MasterPoint, box: dict[str, tuple[list[float], list[float]]]) -> bool:
    tol = 1e-6
    return any(
        abs(v - lo) <= tol or abs(v - hi) <= tol
        for key, p in pt.p.items()
        for v, lo, hi in zip(p, *box[key])
    )


def two_pass_point(  # pylint: disable=too-many-arguments,too-many-locals
    sp: Split,
    opt: TdOptions,
    free: MasterPoint,
    responses: list[tuple[Sub, int, Response]],
    mrunner: Runner,
    tag: str,
) -> tuple[float, MasterPoint] | None:
    """Upper bound at the priced subproblems' responses: the master with
    its head flows (and budget shares) fixed there, plus their values
    (the price-directed, two-pass point).  None when the master cannot
    take that point."""
    p: dict[str, list[float]] = {}
    y = dict(free.y)
    total_v = 0.0
    for s, _, resp in responses:
        for port in s.ports:
            key = f"{s.name}/{port.bus}"
            cur = p.setdefault(key, [0.0] * sp.nblocks)
            p[key] = [a + b for a, b in zip(cur, resp.p[port.bus])]
        y.update(resp.y)
        total_v += resp.value
    pl = build_master(sp, opt, {}, box={k: (v, v) for k, v in p.items()})
    for d in pl["system"].get("decision_variable_array", []):
        if d["name"] in y:
            d["lower_bound"] = d["upper_bound"] = y[d["name"]]
    try:
        sol = mrunner(pl, f"{tag}_twopass", True)
    except RuntimeError:
        return None
    pt = read_master(sp, sol)
    pt.p = p
    pt.y = y
    return pt.upstream + total_v, pt


def benders(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements,too-many-arguments
    sp: Split,
    opt: TdOptions,
    alg: Algo,
    runner: Runner,
    mrunner: Runner,
    *,
    tag: str = "td",
    cuts: dict[tuple[str, int], list[Cut]] | None = None,
    fixed_plan: bool = False,
) -> tuple[TdResult, MasterPoint, dict[tuple[str, int], list[Cut]]]:
    """The Benders loop; returns the result, the incumbent and the cuts."""
    t_start = time.perf_counter()
    cuts = cuts if cuts is not None else {}
    nogoods: list[dict[str, Any]] = []
    ng = len(sp.groups)
    keys = [(s, g) for s in sp.subs for g in range(ng)]
    pool = ThreadPoolExecutor(max_workers=max(alg.jobs, 1))
    history: list[dict[str, Any]] = []
    solves = 0
    mip_sub = False

    def master(box: Any, name: str) -> MasterPoint:
        pl = build_master(sp, opt, cuts, box=box)
        ucs = pl["system"].setdefault("user_constraint_array", [])
        for k, row in enumerate(nogoods):
            r = dict(row)
            r["uid"] = max((int(u["uid"]) for u in ucs), default=0) + 1 + k
            ucs.append(r)
        return read_master(sp, mrunner(pl, name, True))

    if not cuts:  # seed: priced (Lagrangian) cuts, valid for LP and MIP alike
        jobs = []
        for k, price in enumerate(_seed_prices(sp, alg.seed_prices)):
            for s, g in keys:
                prices = {port.bus: [price] * sp.nblocks for port in s.ports}
                fut = pool.submit(
                    priced_cut,
                    sp,
                    s,
                    prices,
                    runner,
                    f"{tag}/seed{k}_{s.name}_g{g}",
                    mip=False,
                    group=g,
                )
                jobs.append((s, g, fut))
        for s, g, fut in jobs:
            c, _, _ = fut.result()
            solves += 1
            cuts.setdefault((s.name, g), []).append(c)
    inc: MasterPoint | None = None
    ub = float("inf")
    lb = -float("inf")
    frac = alg.trust_frac
    it = 0
    # after a null step inside the box the next trial is the free master
    # point (its cuts are what lifts the lower bound; with an integer
    # master a box that does not bind can still change the point)
    drop_box = False
    for it in range(1, alg.max_iter + 1):
        t0 = time.perf_counter()
        free = master(None, f"{tag}/it{it}_master")
        solves += 1
        lb = max(lb, free.obj)
        trial = free
        boxed = False
        if alg.trust and inc is not None and not drop_box:
            box = _box(sp, inc, frac)
            if not _inside(free, box):
                trial = master(box, f"{tag}/it{it}_boxed")
                solves += 1
                boxed = _binding(trial, box)
        evals = [
            pool.submit(
                eval_sub,
                sp,
                s,
                g,
                trial,
                runner,
                f"{tag}/it{it}_{s.name}_g{g}",
                mip=mip_sub,
                fixed_plan=fixed_plan,
            )
            for s, g in keys
        ]
        res = [e.result() for e in evals]
        solves += sum(1 for r in res if r.feasible)
        feasible = all(r.feasible for r in res)
        for (s, g), r in zip(keys, res):
            if not r.feasible:
                x_hat = {c.dv: trial.y[c.dv] for c in s.candidates}
                nogoods.append(nogood_row(s, x_hat, len(nogoods) + 1))
                continue
            if r.cut is not None:
                cuts.setdefault((s.name, g), []).append(r.cut)
        if alg.price_cuts:
            pjobs = []
            for s, g in keys:
                prices = {port.bus: free.lam[port.bus] for port in s.ports}
                xh = None
                if any(c.dv in free.y for c in s.candidates) and not fixed_plan:
                    xh = {c.dv: free.y[c.dv] for c in s.candidates}
                    plan = {c.name: xh[c.dv] for c in s.candidates}
                    if has_radiality(s) and not radial_plan(sp, s, plan):
                        continue
                rpr = {
                    resource_name(s.name, row): free.rprice.get(row, 0.0)
                    for row in s.resources
                }
                pjobs.append(
                    (
                        s,
                        g,
                        pool.submit(
                            priced_cut,
                            sp,
                            s,
                            prices,
                            runner,
                            f"{tag}/it{it}_{s.name}_g{g}_priced",
                            mip=False,
                            group=g,
                            rprices=rpr or None,
                            x_hat=xh,
                        ),
                    )
                )
            responses = []
            for s, g, fut in pjobs:
                c, _, resp = fut.result()
                solves += 1
                cuts.setdefault((s.name, g), []).append(c)
                responses.append((s, g, resp))
            if len(responses) == len(keys):
                cand = two_pass_point(
                    sp, opt, free, responses, mrunner, f"{tag}/it{it}"
                )
                solves += 1
                if cand is not None and cand[0] < ub - 1e-9 * max(abs(ub), 1.0):
                    ub, inc = cand
        if alg.integer_cuts == "strengthened" and not fixed_plan and feasible:
            strong = []
            for s in sp.subs:
                if not s.candidates or opt.d_invest != "sub":
                    continue
                lpcut = next(r.cut for (ss, _), r in zip(keys, res) if ss is s)
                if lpcut is None:
                    continue
                prices = {
                    b: [-v / wt if wt else 0.0 for v, wt in zip(sl, sp.weights)]
                    for b, sl in lpcut.slope.items()
                }
                rpr = {k: -v for k, v in lpcut.rslope.items()}
                strong.append(
                    (
                        s,
                        pool.submit(
                            priced_cut,
                            sp,
                            s,
                            prices,
                            runner,
                            f"{tag}/it{it}_{s.name}_strong",
                            mip=True,
                            rprices=rpr,
                        ),
                    )
                )
            for s, fut in strong:
                c, _, _ = fut.result()
                solves += 1
                cuts.setdefault((s.name, 0), []).append(c)
        value = trial.upstream + sum(r.value for r in res) if feasible else float("inf")
        serious = (
            value < ub - 1e-9 * max(abs(ub), 1.0) if ub < float("inf") else feasible
        )
        if serious:
            ub = value
            inc = trial
            if boxed:
                frac = min(frac * 2.0, 1e3)
        elif alg.trust and inc is not None:
            frac = max(frac * 0.5, 1e-4)
        drop_box = trial is not free and not serious
        gap = (ub - lb) / max(abs(ub), 1.0) if ub < float("inf") else float("inf")
        history.append(
            {
                "iter": it,
                "lb": lb,
                "ub": ub,
                "trial": value,
                "gap": gap,
                "boxed": boxed,
                "trust_frac": frac,
                "cuts": sum(len(v) for v in cuts.values()),
                "nogoods": len(nogoods),
                "seconds": time.perf_counter() - t0,
                "master_s": free.seconds,
                "subs_s": sum(r.seconds for r in res),
            }
        )
        if gap <= alg.tol:
            break
    pool.shutdown()
    if inc is None:
        raise RuntimeError("no feasible master point found")
    plan_d: dict[str, dict[str, float]] = {}
    if opt.d_invest == "master":
        for s in sp.subs:
            plan_d[s.name] = {
                c.name: inc.y.get(c.dv, 0.0) * c.expcap
                for c in s.candidates
                if inc.y.get(c.dv, 0.0) > 1e-6
            }
    msize = size_of(build_master(sp, opt, cuts))
    result = TdResult(
        lb=lb,
        ub=ub,
        gap=(ub - lb) / max(abs(ub), 1.0),
        iterations=it,
        history=history,
        plan_t=dict(inc.built),
        plan_d=plan_d,
        seconds=time.perf_counter() - t_start,
        master_size=msize,
        solves=solves,
    )
    return result, inc, cuts


def fix_plan(sp: Split, opt: TdOptions, plans: dict[str, dict[str, float]]) -> Split:
    """Copy of *sp* whose distribution plans are fixed at *plans*
    (candidate -> capacity): capacity pinned by raw rows, capacity cost
    moved to a constant ``fixed_capex`` decision variable, resources
    pinned at the plan's spend."""
    out = copy.deepcopy(sp)
    mdvs = out.master["system"].setdefault("decision_variable_array", [])
    for s in out.subs:
        plan = plans.get(s.name, {})
        sys_ = s.planning["system"]
        ucs = sys_.setdefault("user_constraint_array", [])
        for c in s.candidates:
            ucs.append(
                {
                    "uid": max((int(u["uid"]) for u in ucs), default=0) + 1,
                    "name": pin_row(c),
                    "constraint_type": "raw",
                    "expression": f"{c.kind}('{c.name}').capainst = "
                    f"{plan.get(c.name, 0.0):.9f}, for(stage = 1, block = 1)",
                }
            )
        for row in s.resources:
            uc = next(u for u in ucs if u["name"] == row)
            spend = _row_spend(str(uc["expression"]), plan)
            ucs.remove(uc)
            dv = next(d for d in mdvs if d["name"] == resource_name(s.name, row))
            dv["lower_bound"] = spend
            dv["upper_bound"] = spend
        s.resources = []
    del opt
    return out


def _row_spend(expr: str, plan: dict[str, float]) -> float:
    # pylint: disable=import-outside-toplevel
    from .td_decomp import _parse_uc

    parsed = _parse_uc({"expression": expr})
    if parsed is None:
        raise ValueError(f"cannot read the budget share '{expr}'")
    return sum(
        coef * plan.get(name, 0.0)
        for coef, _, name, attr in parsed.terms
        if attr == "capainst"
    )


def decompose(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    opt: TdOptions,
    alg: Algo,
    runner: Runner,
    mrunner: Runner,
    *,
    base_dir: Path | None = None,
) -> TdResult:
    """Split *planning* and run the decomposition (with the final MIP)."""
    t0 = time.perf_counter()
    sp = split(planning, opt, base_dir=base_dir)
    integer_sub = opt.d_invest == "sub" and any(
        c.integer for s in sp.subs for c in s.candidates
    )
    res, inc, _ = benders(sp, opt, alg, runner, mrunner, tag="td")
    if integer_sub:
        res.lp_bound = res.lb
        if alg.lagrangian:
            res.lagrangian_bound = lagrangian_bound(sp, opt, inc, runner, mrunner)
        if alg.final_mip:
            plans: dict[str, dict[str, float]] = {}
            for s in sp.subs:
                ev = eval_sub(sp, s, 0, inc, runner, f"final/{s.name}_mip", mip=True)
                plans[s.name] = ev.built
            fsp = fix_plan(sp, opt, plans)
            fres, _, _ = benders(
                fsp, opt, alg, runner, mrunner, tag="final", fixed_plan=True
            )
            res.final = {
                "ub": fres.ub,
                "lb_fixed_plan": fres.lb,
                "iterations": fres.iterations,
                "history": fres.history,
                "plan_t": fres.plan_t,
            }
            res.plan_d = plans
            res.plan_t = fres.plan_t
            res.ub = fres.ub
            res.gap = (res.ub - res.lb) / max(abs(res.ub), 1.0)
            res.solves += fres.solves + len(sp.subs)
    res.seconds = time.perf_counter() - t0
    res.peak_rss_kb = max(
        (v[1] for r in (runner, mrunner) for v in r.stats.values()), default=0
    )
    return res


def lagrangian_bound(
    sp: Split, opt: TdOptions, pt: MasterPoint, runner: Runner, mrunner: Runner
) -> float | None:
    """Lagrangian dual at the head prices of master point *pt*: the
    priced MIP subproblems plus the master without cuts with its head
    flows sold/bought at the same prices.  A valid MIP lower bound.
    None when a coupling row (budget share) is split: its price is not
    part of the certificate yet."""
    if any(s.resources for s in sp.subs):
        return None
    total = 0.0
    for s in sp.subs:
        prices = {port.bus: pt.lam[port.bus] for port in s.ports}
        _, val, _ = priced_cut(sp, s, prices, runner, f"lag/{s.name}", mip=True)
        total += val
    pl = build_master(sp, opt, {})
    msys = pl["system"]
    for s in sp.subs:
        for port in s.ports:
            pr = [[round(v, 9) for v in pt.lam[port.bus]]]
            for d in msys["demand_array"]:
                if d["name"] == port.imp(s.name):
                    d["sink_price"] = pr
            for g in msys["generator_array"]:
                if g["name"] == port.exp(s.name):
                    g["gcost"] = pr
    sol = mrunner(pl, "lag/master", True)
    return total + sol.obj


# ── CLI ─────────────────────────────────────────────────────────────────


def make_parser() -> argparse.ArgumentParser:
    """The ``opendss2gtopt-td-decomp`` argument parser."""
    p = argparse.ArgumentParser(prog="opendss2gtopt-td-decomp", description=__doc__)
    p.add_argument("case", type=Path, help="mixed DC/LinDistFlow planning JSON")
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=Path("td_out"),
        help="output directory (td_result.json, work/ with every solve)",
    )
    p.add_argument(
        "--gtopt",
        default=os.environ.get("GTOPT_BIN"),
        required="GTOPT_BIN" not in os.environ,
        help="gtopt binary of a build tree (default: $GTOPT_BIN)",
    )
    p.add_argument("--solver", default="", help="gtopt solver plugin")
    p.add_argument("--threads", type=int, default=1, help="solver threads per solve")
    p.add_argument("--jobs", type=int, default=1, help="parallel subproblem solves")
    p.add_argument("--mip-gap", type=float, default=1e-9, help="relative MIP gap")
    p.add_argument(
        "--methods",
        default="monolithic,decomposed",
        help="comma list of monolithic, decomposed",
    )
    p.add_argument("--lp", action="store_true", help="relax every integer column")
    p.add_argument(
        "--replicate",
        type=int,
        default=1,
        help="scaling study: every distribution element K times at its head, "
        "each copy at 1/K the power and K times the impedance (same optimum)",
    )
    p.add_argument(
        "--unsigned-head",
        action="store_true",
        help="head flow is an import only (P >= 0); default signed (exports)",
    )
    p.add_argument(
        "--group-by",
        choices=GROUP_BY,
        default="head",
        help="one subproblem per transmission head bus, or per connected "
        "distribution component",
    )
    p.add_argument(
        "--d-invest",
        choices=D_INVEST,
        default="sub",
        help="distribution investments in the subproblems (budget share as a "
        "master column) or as master columns pinned in the subproblems "
        "(exact for integer plans)",
    )
    p.add_argument(
        "--scenario-blocks",
        type=int,
        default=None,
        help="blocks per scenario group: one alpha per (subproblem, group), "
        "a multicut (needs --d-invest master)",
    )
    p.add_argument(
        "--cut-form",
        choices=CUT_FORMS,
        default="compact",
        help="one stage-scope row per cut, or a per-block running sum",
    )
    p.add_argument(
        "--integer-cuts",
        choices=INTEGER_CUTS,
        default="lp",
        help="integer subproblems: LP-relaxation cuts, or strengthened with "
        "the MIP intercept of the priced subproblem",
    )
    p.add_argument(
        "--no-final-mip",
        action="store_true",
        help="stop at the LP-cut bound (no integer subproblem solve)",
    )
    p.add_argument(
        "--lagrangian",
        action="store_true",
        help="report the Lagrangian dual bound at the incumbent's head prices",
    )
    p.add_argument("--no-trust", action="store_true", help="no box trust region")
    p.add_argument(
        "--trust-frac",
        type=float,
        default=0.5,
        help="initial box half-width (share of the head flow range)",
    )
    p.add_argument("--max-iter", type=int, default=60, help="iteration limit")
    p.add_argument("--tol", type=float, default=1e-6, help="relative LB/UB gap")
    p.add_argument(
        "--spill-cost",
        type=float,
        default=None,
        help="subproblem recourse: spilled head energy [USD/MWh] "
        "(default demand_fail_cost)",
    )
    p.add_argument(
        "--deficit-cost",
        type=float,
        default=None,
        help="subproblem recourse: missing head energy [USD/MWh] "
        "(default demand_fail_cost)",
    )
    p.add_argument(
        "--budget-penalty",
        type=float,
        default=1.0e3,
        help="elastic budget share in a subproblem [USD per USD over]",
    )
    p.add_argument(
        "--no-price-cuts",
        action="store_true",
        help="no priced (Lagrangian) cut at the master head prices per iteration",
    )
    p.add_argument(
        "--no-radiality",
        action="store_true",
        help="drop ldf_radiality (an LP comparison: the monolithic LP has one "
        "radiality count row for every feeder together, the subproblems one each)",
    )
    return p


def relax(planning: dict[str, Any]) -> dict[str, Any]:
    """Copy with every integer expansion relaxed (LP study)."""
    pl = copy.deepcopy(planning)
    for arr in pl["system"].values():
        if isinstance(arr, list):
            for el in arr:
                if el.get("integer_expmod"):
                    el["integer_expmod"] = False
    return pl


def main(argv: list[str] | None = None) -> int:  # pylint: disable=too-many-locals
    """CLI entry point."""
    args = parse_args_checked(make_parser(), argv)
    planning = json.loads(args.case.read_text(encoding="utf-8"))
    if args.replicate > 1:
        planning = replicate_distribution(planning, args.replicate)
    if args.lp:
        planning = relax(planning)
    if args.no_radiality:
        planning["options"]["model_options"]["ldf_radiality"] = False
    args.output.mkdir(parents=True, exist_ok=True)
    work = args.output / "work"

    def mk(gap: float) -> Runner:
        return Runner(
            binary=args.gtopt,
            workdir=work,
            solver=args.solver,
            threads=args.threads,
            mip_gap=gap,
        )

    out: dict[str, Any] = {"case": str(args.case), "jobs": args.jobs}
    methods = [m for m in args.methods.split(",") if m]
    if "monolithic" in methods:
        r = mk(args.mip_gap)
        if args.case.parent != Path("."):
            planning_m = copy.deepcopy(planning)
            idir = planning_m.get("options", {}).get("input_directory")
            if idir and not Path(idir).is_absolute():
                planning_m["options"]["input_directory"] = str(
                    (args.case.parent / idir).resolve()
                )
        else:
            planning_m = planning
        sol = r(planning_m, "monolithic", True)
        out["monolithic"] = {
            "obj": sol.obj,
            "seconds": sol.seconds,
            "peak_rss_kb": r.stats["monolithic"][1],
        }
        print(f"monolithic: {sol.obj:.3f} in {sol.seconds:.1f} s")
    if "decomposed" in methods:
        opt = TdOptions(
            signed_head=not args.unsigned_head,
            group_by=args.group_by,
            d_invest=args.d_invest,
            scenario_blocks=args.scenario_blocks,
            cut_form=args.cut_form,
            spill_cost=args.spill_cost,
            deficit_cost=args.deficit_cost,
            budget_penalty=args.budget_penalty,
        )
        alg = Algo(
            max_iter=args.max_iter,
            tol=args.tol,
            trust=not args.no_trust,
            trust_frac=args.trust_frac,
            integer_cuts=args.integer_cuts,
            final_mip=not args.no_final_mip,
            lagrangian=args.lagrangian,
            jobs=args.jobs,
            price_cuts=not args.no_price_cuts,
        )
        res = decompose(
            planning,
            opt,
            alg,
            mk(args.mip_gap),
            mk(args.mip_gap),
            base_dir=args.case.parent,
        )
        out["decomposed"] = asdict(res)
        out["options"] = asdict(opt)
        print(
            f"decomposed: LB {res.lb:.3f} UB {res.ub:.3f} gap {res.gap:.2e} "
            f"in {res.iterations} iterations, {res.seconds:.1f} s"
        )
        if "monolithic" in out:
            mono = out["monolithic"]["obj"]
            out["rel_diff_ub"] = (res.ub - mono) / abs(mono)
            out["rel_diff_lb"] = (res.lb - mono) / abs(mono)
            print(
                f"vs monolithic: UB {out['rel_diff_ub']:+.2e}, "
                f"LB {out['rel_diff_lb']:+.2e}"
            )
    (args.output / "td_result.json").write_text(
        json.dumps(out, indent=1) + "\n", encoding="utf-8"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
