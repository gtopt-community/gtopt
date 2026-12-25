# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Decomposed VAD study: solve, read the head equivalents, iterate.

Methods (all on the cases of :mod:`opendss2gtopt.vad_decomp`):

``monolithic``
    every feeder and the substation in one gtopt case (the reference).
``two-pass``
    pass A: each feeder alone, energy at the HV price ``pi`` at its head
    (OLTC set point); its head profile ``(P_t, Q_t)`` becomes a fixed
    withdrawal of the upstream case, which sizes the substation.  With
    ``price_iters > 0`` the feeders are re-solved with the MV-bus price
    of the upstream solution (``Bus.balance_dual`` of ``sub_mv``) and
    the upstream re-sized, keeping the best total.
``benders``
    master = upstream + one value-function variable ``alpha_f`` per
    feeder bounded by cuts in the head imports ``P_ft``; subproblem =
    feeder with the head import capped at the master's ``P_ft`` and free
    energy (the master pays it).  A box trust region around the best
    point (box-step method) keeps the master from jumping to the corners
    of its cut model; a master whose box is not binding gives a valid
    lower bound.  Stops at relative gap ``tol`` or ``max_iter``.  With
    ``mip`` the master is integer, the cuts come from the feeders' LP
    relaxations (valid lower bounds) and the final plan re-solves each
    feeder as a MIP at the master's head profile.

Reading the duals (:func:`read_feeder`): gtopt writes
``Bus/balance_dual`` in USD/MWh, already divided by the block duration
``d_t``, the scenario probability and the stage discount factor and
multiplied by ``scale_objective`` (see :mod:`gtopt_shared.results_reader`).
The slope of the feeder objective in the head import of block ``t`` is
therefore ``dV/dP_t = -lambda_t * w_t`` with ``w_t = d_t * prob * delta_t``
(:func:`block_weights`; ``delta_t`` the stage discount factor).
``Bus/qbalance_dual`` (USD/MVArh) and ``Line/vdrop_dual`` of the
``head_link`` (the price of the head squared voltage ``w``) are read the
same way; :func:`w_slope` gives ``dV/dw_t``.  The signs are checked
against finite differences in ``tests/test_vad_decomp_gtopt.py``.
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import subprocess
import sys
import time
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.results_reader import GtoptResults
from gtopt_shared.check_options import parse_args_checked

from .dss_parser import DssParser, parse_dss
from .feeders import FEEDERS, feeder_path, synthetic_feeder_dss
from .network import build_network
from .vad_decomp import (
    LOAD_SHAPES,
    SOURCE,
    UP_MV,
    UPSTREAM_MODELS,
    Cut,
    DecompOptions,
    FeederCase,
    FeederSpec,
    HeadProfile,
    UpstreamNet,
    alpha_name,
    build_feeder_case,
    build_lagrangian,
    build_monolithic,
    build_upstream,
    dn_name,
    set_capped,
    set_priced,
    substation_net,
    up_name,
)
from .vad_layers import (
    load_upstream,
    meshed_example_spec,
    network_planning,
    select_heads,
    split_planning,
)
from .vad_time import TIME_MODES, load_days_csv, load_shapes_csv, stage_years

logger = logging.getLogger(__name__)

METHODS = ("monolithic", "two-pass", "benders")
HOURS_PER_YEAR = 8760.0


# ── solving ─────────────────────────────────────────────────────────────


@dataclass
class Solved:
    """One solved gtopt case (objective, wall time, result streams)."""

    planning: dict[str, Any]
    out: Path
    obj: float
    seconds: float
    status: str = "optimal"

    def __post_init__(self) -> None:
        """Bind the result reader to the case's time grid."""
        self._res = GtoptResults(self.out, TimeGrid.from_planning(self.planning))

    def block(self, cls: str, fld: str, uid: int) -> list[float]:
        """Per-block values of one element (scenario 1, all blocks)."""
        return [float(v) for v in self._res.block_of(cls, fld, uid)[0]]

    def stages(self, cls: str, fld: str, uid: int) -> list[float]:
        """Per-stage values of one element (scenario 1)."""
        return [float(v) for v in self._res.stage_of(cls, fld, uid)[0]]

    def first(self, cls: str, fld: str, uid: int) -> float:
        """First value written for one element (a phase-scope column)."""
        df = self._res.table(cls, fld)
        if df is None or df.empty:
            return 0.0
        sub = df[df["uid"] == uid]
        return float(sub["value"].iloc[0]) if not sub.empty else 0.0

    def blocks_all(self, cls: str, fld: str) -> dict[int, list[float]]:
        """``uid -> per-block values`` of every element of a stream."""
        return {
            u: [float(v) for v in a[0]] for u, a in self._res.blocks(cls, fld).items()
        }

    def has(self, cls: str, fld: str) -> bool:
        """Whether the stream exists."""
        return self._res.has(cls, fld)


def read_solution(planning: dict[str, Any], out: Path, seconds: float) -> Solved:
    """Read ``solution.csv`` of a gtopt output directory."""
    with (out / "solution.csv").open(newline="", encoding="utf-8") as fh:
        row = next(csv.DictReader(fh))
    status = row.get("status_name") or "optimal"
    return Solved(
        planning=planning,
        out=out,
        obj=float(row["obj_value"]),
        seconds=seconds,
        status=status,
    )


SolveFn = Callable[[dict[str, Any], str, bool], Solved]


@dataclass
class GtoptRunner:
    """Run the gtopt binary on a planning dict (one sub-directory per tag).

    ``solver=""`` passes no ``--solver``: gtopt picks its own backend
    (``GTOPT_SOLVER`` or the auto-detect priority).
    """

    binary: str
    workdir: Path
    solver: str = "highs"
    threads: int = 1
    mip_gap: float = 1e-3
    lp_algorithm: str | None = None
    extra: tuple[str, ...] = ()

    def command(self, case: Path, out: Path, mip: bool) -> list[str]:
        """The gtopt command line of one solve."""
        cmd = [self.binary, str(case), "-d", str(out)]
        if self.solver:
            cmd += ["--solver", self.solver]
        cmd += ["--set", f"solver_options.threads={self.threads}"]
        if mip:
            cmd += ["--mip-gap", str(self.mip_gap)]
        else:
            cmd += ["--no-mip"]
            if self.lp_algorithm:
                cmd += ["-a", self.lp_algorithm]
        return cmd + list(self.extra)

    def __call__(self, planning: dict[str, Any], tag: str, mip: bool) -> Solved:
        """Solve *planning*; ``mip=False`` relaxes every integer column."""
        d = self.workdir / tag
        d.mkdir(parents=True, exist_ok=True)
        case = d / "case.json"
        case.write_text(json.dumps(planning), encoding="utf-8")
        out = d / "out"
        t0 = time.perf_counter()
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            self.command(case, out, mip), capture_output=True, text=True, check=False
        )
        dt = time.perf_counter() - t0
        (d / "log.txt").write_text(proc.stdout + proc.stderr, encoding="utf-8")
        if proc.returncode != 0:
            raise RuntimeError(
                f"gtopt failed on '{tag}' (rc {proc.returncode}): {proc.stderr[-800:]}"
            )
        sol = read_solution(planning, out, dt)
        if sol.status != "optimal":
            raise RuntimeError(f"gtopt '{tag}': status {sol.status}")
        return sol


# ── reading ─────────────────────────────────────────────────────────────


def _uid(planning: dict[str, Any], array: str, name: str) -> int:
    for el in planning["system"].get(array, []):
        if str(el["name"]) == name:
            return int(el["uid"])
    raise KeyError(f"{array}: '{name}'")


def block_weights(planning: dict[str, Any]) -> list[float]:
    """Objective weight ``d_t * prob * delta_t`` of every block.

    ``delta_t`` is gtopt's stage discount factor: ``(1+r)^(-t0/8760)``
    of the stage start hour ``t0`` times the stage ``discount_factor``.
    """
    sim = planning["simulation"]
    scen = sim.get("scenario_array") or [{}]
    if len(scen) != 1:
        raise ValueError("the decomposed VAD needs one scenario")
    prob = float(scen[0].get("probability_factor", 1.0))
    rate = sim.get("annual_discount_rate")
    if rate is None:
        rate = planning.get("options", {}).get("annual_discount_rate", 0.0)
    rate = float(rate or 0.0)
    blocks = sim["block_array"]
    stages = sim.get("stage_array") or [{"first_block": 0, "count_block": len(blocks)}]
    out = [0.0] * len(blocks)
    t0 = 0.0
    for st in stages:
        f, n = int(st.get("first_block", 0)), int(st.get("count_block", len(blocks)))
        df = (1.0 + rate) ** (-t0 / HOURS_PER_YEAR) * float(
            st.get("discount_factor", 1.0)
        )
        for b in range(f, f + n):
            dur = float(blocks[b].get("duration", 1.0))
            out[b] = dur * prob * df
            t0 += dur
    return out


def flat_profile(value: Any, nb: int) -> list[float]:
    """A scalar or ``[stage][block]`` schedule as one list over all blocks."""
    if isinstance(value, list):
        flat: list[float] = []
        for row in value:
            if isinstance(row, list):
                flat.extend(float(v) for v in row)
            else:
                flat.append(float(row))
        return flat
    return [float(value)] * nb


def built_plan(sol: Solved, prefix: str = "") -> dict[str, float]:
    """Expansion installed at the horizon end, per expandable element."""
    out: dict[str, float] = {}
    system = sol.planning["system"]
    for cls, arr in (
        ("Line", "line_array"),
        ("Battery", "battery_array"),
        ("Generator", "generator_array"),
    ):
        if not sol.has(cls, "capainst_sol"):
            continue
        for e in system.get(arr, []):
            if "expcap" not in e or not str(e["name"]).startswith(prefix):
                continue
            v = sol.stages(cls, "capainst_sol", int(e["uid"]))[-1] - float(
                e.get("capacity") or 0
            )
            if v > 1e-6:
                out[str(e["name"])] = round(v, 4)
    return out


def build_years(sol: Solved, prefix: str = "") -> dict[str, int]:
    """First horizon year (1-based) each built element is installed in."""
    years = stage_years(sol.planning)
    out: dict[str, int] = {}
    system = sol.planning["system"]
    for cls, arr in (("Line", "line_array"), ("Battery", "battery_array")):
        if not sol.has(cls, "capainst_sol"):
            continue
        for e in system.get(arr, []):
            if "expcap" not in e or not str(e["name"]).startswith(prefix):
                continue
            cap = float(e.get("capacity") or 0)
            for k, v in enumerate(sol.stages(cls, "capainst_sol", int(e["uid"]))):
                if v - cap > 1e-6:
                    out[str(e["name"])] = years[k] + 1
                    break
    return out


def losses_mwh(sol: Solved, n_years: int = 1) -> float:
    """Line losses over the represented time, per year [MWh]."""
    dur = [
        float(b.get("duration", 1.0)) for b in sol.planning["simulation"]["block_array"]
    ]
    total = 0.0
    for vals in sol.blocks_all("Line", "loss_sol").values():
        total += sum(v * d for v, d in zip(vals, dur))
    return total / max(n_years, 1)


def w_slope(mu: list[float], weights: list[float]) -> list[float]:
    """``dV/dw_t`` of the head squared voltage from the link vdrop dual.

    The link row is ``w_src - w_head - z = 0`` with ``w_src`` fixed at
    ``head_pu^2``; raising ``w_src`` by ``dw`` moves the row's constant,
    so the objective moves by ``-mu_t * w_t * dw``.
    """
    return [-m * w for m, w in zip(mu, weights)]


@dataclass
class FeederResult:
    """A solved feeder head equivalent."""

    tag: str
    obj: float
    cost: float  # obj without the head energy purchase: V
    energy: float
    point: list[float]  # head import the cut is taken at (cap or import)
    p: list[float]
    q: list[float]
    lam_p: list[float]
    lam_q: list[float]
    mu_w: list[float]
    slope: list[float]
    wslope: list[float]
    seconds: float
    losses: float = 0.0
    built: dict[str, float] = field(default_factory=dict)

    def cut(self) -> Cut:
        """The Benders cut ``V(P) >= cost + sum slope_t (P_t - point_t)``."""
        return Cut(value=self.cost, p=list(self.point), slope=list(self.slope))


def n_years(planning: dict[str, Any]) -> int:
    """Number of horizon years of a case (1 unless multi-year)."""
    return max(stage_years(planning), default=0) + 1


def read_feeder(case: FeederCase, sol: Solved) -> FeederResult:
    """Head flows, cost without energy, and head duals of a feeder solve."""
    pl = sol.planning
    w = block_weights(pl)
    nb = len(w)
    src = next(g for g in pl["system"]["generator_array"] if g["name"] == SOURCE)
    gcost = flat_profile(src.get("gcost", 0.0), nb)
    pmax = src.get("pmax")
    p = sol.block("Generator", "generation_sol", case.src_gen_uid)
    if case.export_uid is not None:  # signed head: net import
        ex = sol.block("Demand", "load_sol", case.export_uid)
        p = [a - b for a, b in zip(p, ex)]
    q = sol.block("Generator", "qgen_sol", case.src_gen_uid)
    lam_p = sol.block("Bus", "balance_dual", case.src_bus_uid)
    lam_q = sol.block("Bus", "qbalance_dual", case.src_bus_uid)
    mu_w = sol.block("Line", "vdrop_dual", case.link_uid)
    energy = sum(c * x * wt for c, x, wt in zip(gcost, p, w))
    capped = isinstance(pmax, list)
    return FeederResult(
        tag=case.tag,
        obj=sol.obj,
        cost=sol.obj - energy,
        energy=energy,
        point=flat_profile(pmax, nb) if capped else list(p),
        p=p,
        q=q,
        lam_p=lam_p,
        lam_q=lam_q,
        mu_w=mu_w,
        slope=[-lam * wt for lam, wt in zip(lam_p, w)],
        wslope=w_slope(mu_w, w),
        seconds=sol.seconds,
        losses=losses_mwh(sol, n_years(pl)),
        built=built_plan(sol),
    )


@dataclass
class UpstreamResult:
    """A solved upstream (fixed profiles) or Benders master case."""

    obj: float
    upstream: float  # obj without the alpha variables
    alpha: dict[str, float]
    p_head: dict[str, list[float]]
    lam_mv: list[float]  # price at the default attachment bus
    seconds: float
    built: dict[str, float]
    losses: float = 0.0
    lam: dict[str, list[float]] = field(default_factory=dict)  # per feeder


def read_upstream(
    sol: Solved,
    heads: list[HeadProfile],
    master: bool,
    net: UpstreamNet | None = None,
) -> UpstreamResult:
    """Upstream cost, head-bus prices, alpha values and head imports."""
    pl = sol.planning
    default_bus = net.default_bus if net is not None else substation_bus()
    alpha: dict[str, float] = {}
    p_head: dict[str, list[float]] = {}
    for h in heads:
        p_head[h.tag] = list(h.p)
        if master:
            a_uid = _uid(pl, "decision_variable_array", alpha_name(h.tag))
            alpha[h.tag] = sol.first("DecisionVariable", "value_sol", a_uid)
            g = sol.block(
                "Generator",
                "generation_sol",
                _uid(pl, "generator_array", dn_name(h.tag)),
            )
            u = sol.block(
                "Demand", "load_sol", _uid(pl, "demand_array", up_name(h.tag))
            )
            # P < 0 only under signed_head (g <= p otherwise): keep the sign
            p_head[h.tag] = [
                v if v < -1e-7 else max(v, 0.0)
                for v in (pt + ut - gt for pt, ut, gt in zip(h.p, u, g))
            ]
    lam = {
        h.tag: sol.block(
            "Bus",
            "balance_dual",
            _uid(pl, "bus_array", net.bus_of(h.tag) if net else default_bus),
        )
        for h in heads
    }
    return UpstreamResult(
        obj=sol.obj,
        upstream=sol.obj - sum(alpha.values()),
        alpha=alpha,
        p_head=p_head,
        lam_mv=sol.block("Bus", "balance_dual", _uid(pl, "bus_array", default_bus)),
        seconds=sol.seconds,
        built=built_plan(sol),
        losses=losses_mwh(sol, n_years(pl)),
        lam=lam,
    )


def substation_bus() -> str:
    """Attachment bus of the default single-substation upstream."""
    return UP_MV


# ── algorithms ──────────────────────────────────────────────────────────


@dataclass
class StudyResult:
    """Outcome of one method (objective in the case's units, seconds)."""

    method: str
    mip: bool
    total: float
    upstream: float
    feeders: dict[str, float]
    built: dict[str, float]
    solve_seconds: float
    wall_seconds: float
    iterations: list[dict[str, Any]] = field(default_factory=list)
    lower_bound: float | None = None
    losses_mwh: float = 0.0
    build_years: dict[str, int] = field(default_factory=dict)


def solve_feeders(
    cases: list[FeederCase],
    solve: SolveFn,
    *,
    mip: bool,
    label: str,
    prices: dict[str, float | list[float]] | None = None,
    caps: dict[str, list[float]] | None = None,
    jobs: int = 1,
) -> dict[str, FeederResult]:
    """Solve every feeder (priced or capped head), *jobs* at a time."""

    def one(fc: FeederCase) -> FeederResult:
        if caps is not None:
            pl = set_capped(fc, caps[fc.tag])
        else:
            pl = set_priced(fc, (prices or {}).get(fc.tag, 0.0))
        return read_feeder(fc, solve(pl, f"{label}_{fc.tag}", mip))

    with ThreadPoolExecutor(max_workers=max(1, jobs)) as ex:
        res = list(ex.map(one, cases))
    return {r.tag: r for r in res}


def _heads(
    cases: list[FeederCase],
    q: dict[str, list[float]],
    p: dict[str, list[float]],
) -> list[HeadProfile]:
    return [
        HeadProfile(tag=fc.tag, p=list(p[fc.tag]), q=list(q[fc.tag])) for fc in cases
    ]


def _merge_built(up: UpstreamResult, fres: dict[str, FeederResult]) -> dict[str, float]:
    built = dict(up.built)
    for r in fres.values():
        built.update({f"{r.tag}_{k}": v for k, v in r.built.items()})
    return built


def monolithic(
    cases: list[FeederCase],
    opt: DecompOptions,
    solve: SolveFn,
    *,
    mip: bool,
    net: UpstreamNet | None = None,
) -> StudyResult:
    """All feeders and the upstream network in one case."""
    t0 = time.perf_counter()
    pl = build_monolithic(opt, cases, net)
    sol = solve(pl, f"mono_{'mip' if mip else 'lp'}", mip)
    up = read_upstream(sol, [], master=False, net=net)
    return StudyResult(
        method="monolithic",
        mip=mip,
        total=sol.obj,
        upstream=float("nan"),
        feeders={},
        built=built_plan(sol),
        solve_seconds=sol.seconds,
        wall_seconds=time.perf_counter() - t0,
        iterations=[{"lam_max": max(up.lam_mv, default=0.0)}],
        losses_mwh=up.losses,
        build_years=build_years(sol),
    )


def two_pass(
    cases: list[FeederCase],
    opt: DecompOptions,
    solve: SolveFn,
    *,
    mip: bool,
    price_iters: int = 0,
    jobs: int = 1,
    net: UpstreamNet | None = None,
) -> tuple[StudyResult, dict[str, FeederResult]]:
    """Feeders at the head price, then the upstream with fixed profiles.

    Returns the best round and the pass-A feeder results (their cuts
    seed :func:`benders`).
    """
    t0 = time.perf_counter()
    tag = "mip" if mip else "lp"
    prices: dict[str, float | list[float]] = {fc.tag: opt.price() for fc in cases}
    best: StudyResult | None = None
    first: dict[str, FeederResult] = {}
    secs = 0.0
    iters: list[dict[str, Any]] = []
    for it in range(price_iters + 1):
        fres = solve_feeders(
            cases, solve, mip=mip, label=f"tp{it}_{tag}", prices=prices, jobs=jobs
        )
        if it == 0:
            first = fres
        heads = _heads(
            cases, {t: r.q for t, r in fres.items()}, {t: r.p for t, r in fres.items()}
        )
        sol = solve(
            build_upstream(opt, cases[0].planning, heads, net=net),
            f"tp{it}_{tag}_up",
            mip,
        )
        up = read_upstream(sol, heads, master=False, net=net)
        secs += up.seconds + sum(r.seconds for r in fres.values())
        total = up.obj + sum(r.cost for r in fres.values())
        iters.append(
            {
                "iter": it,
                "total": total,
                "upstream": up.obj,
                "lam_max": max(
                    (max(v, default=0.0) for v in up.lam.values()), default=0.0
                ),
            }
        )
        logger.info("two-pass round %d: total %.2f (upstream %.2f)", it, total, up.obj)
        if best is None or total < best.total:
            best = StudyResult(
                method="two-pass" if price_iters == 0 else f"two-pass+{price_iters}",
                mip=mip,
                total=total,
                upstream=up.obj,
                feeders={r.tag: r.cost for r in fres.values()},
                built=_merge_built(up, fres),
                solve_seconds=0.0,
                wall_seconds=0.0,
                losses_mwh=up.losses + sum(r.losses for r in fres.values()),
            )
        prices = {fc.tag: list(up.lam[fc.tag]) for fc in cases}
    if best is None:
        raise RuntimeError("two-pass loop finished without a plan")
    best.solve_seconds = secs
    best.wall_seconds = time.perf_counter() - t0
    best.iterations = iters
    return best, first


def lagrangian_bound(
    cases: list[FeederCase],
    opt: DecompOptions,
    solve: SolveFn,
    heads: list[HeadProfile],
    lam: dict[str, list[float]],
    *,
    label: str,
    jobs: int = 1,
    net: UpstreamNet | None = None,
) -> tuple[float | None, dict[str, FeederResult], float]:
    """Lagrangian lower bound at head prices *lam* (LP relaxation).

    ``L(lam) = sum_f min_P [V_f(P) + lam.P] + min_P [U(P) - lam.P]``:
    the feeders priced at *lam* (their objectives) plus the upstream
    case of :func:`~opendss2gtopt.vad_decomp.build_lagrangian`.  The head
    adjustment is boxed at ``room = 2 x`` the feeder's peak import; when
    the upstream fills the box the bound is not certified (``None``).
    Returns the bound, the priced feeder results (their cuts are valid)
    and the solve seconds.
    """
    tmpl = cases[0].planning
    w = block_weights(tmpl)
    room = {h.tag: [max(2.0 * max(h.p, default=0.0), 1e-3)] * len(h.p) for h in heads}
    fres = solve_feeders(
        cases,
        solve,
        mip=False,
        label=f"{label}_f",
        prices={t: list(v) for t, v in lam.items()},
        jobs=jobs,
    )
    sol = solve(
        build_lagrangian(opt, tmpl, heads, lam, room, net=net), f"{label}_up", False
    )
    const = sum(
        lt * wt * (rt + pt)
        for h in heads
        for lt, wt, rt, pt in zip(lam[h.tag], w, room[h.tag], h.p)
    )
    secs = sol.seconds + sum(r.seconds for r in fres.values())
    for h in heads:
        u = sol.block(
            "Demand", "load_sol", _uid(sol.planning, "demand_array", up_name(h.tag))
        )
        if any(a >= 0.999 * b for a, b in zip(u, room[h.tag])):
            logger.warning(
                "Lagrangian bound: head adjustment of '%s' at its box", h.tag
            )
            return None, fres, secs
    return sol.obj - const + sum(r.obj for r in fres.values()), fres, secs


@dataclass
class TrustRegion:
    """Box trust region ``|P_t - P^_t| <= frac * scale_t`` (box-step)."""

    frac: float = 0.1
    grow: float = 2.0
    shrink: float = 0.5
    min_frac: float = 1e-3

    def box(self, p_hat: list[float]) -> list[float]:
        """Per-block half width around the incumbent."""
        peak = max(p_hat, default=0.0)
        return [self.frac * max(v, 0.05 * peak, 1e-3) for v in p_hat]


def benders(
    cases: list[FeederCase],
    opt: DecompOptions,
    solve: SolveFn,
    *,
    mip: bool,
    tol: float = 1e-3,
    max_iter: int = 30,
    jobs: int = 1,
    init: dict[str, FeederResult] | None = None,
    trust: TrustRegion | None = None,
    net: UpstreamNet | None = None,
    lagrange: bool = True,
) -> StudyResult:
    """Benders on the head imports with a box trust region (module doc).

    With *lagrange* the bound also takes the Lagrangian bound at the
    incumbent's upstream head prices (:func:`lagrangian_bound`), and
    again after every serious step.
    """
    t0 = time.perf_counter()
    tag = "mip" if mip else "lp"
    tr = trust or TrustRegion()
    secs = 0.0
    if init is None:
        init = solve_feeders(
            cases,
            solve,
            mip=False,
            label=f"bd_init_{tag}",
            prices={fc.tag: opt.price() for fc in cases},
            jobs=jobs,
        )
        secs += sum(r.seconds for r in init.values())
    cuts: dict[str, list[Cut]] = {t: [r.cut()] for t, r in init.items()}
    # incumbent: the pass-A head profiles; its upstream cost from a
    # master with a zero box (P fixed at the incumbent)
    p_hat = {t: list(r.p) for t, r in init.items()}
    q_hat = {t: list(r.q) for t, r in init.items()}
    heads = _heads(cases, q_hat, p_hat)
    zero = {t: [0.0] * len(v) for t, v in p_hat.items()}
    sol = solve(
        build_upstream(opt, cases[0].planning, heads, cuts=cuts, trust=zero, net=net),
        f"bd0_{tag}_master",
        mip,
    )
    up0 = read_upstream(sol, heads, master=True, net=net)
    secs += up0.seconds
    ub = up0.upstream + sum(r.cost for r in init.values())
    best: tuple[UpstreamResult, dict[str, FeederResult]] = (up0, init)
    lb = -float("inf")
    lagr = None
    if lagrange:
        lagr, pres, s_l = lagrangian_bound(
            cases,
            opt,
            solve,
            heads,
            up0.lam,
            label=f"bd0_{tag}_lagr",
            jobs=jobs,
            net=net,
        )
        secs += s_l
        for t, r in pres.items():
            cuts[t].append(r.cut())
        if lagr is not None:
            lb = lagr
        logger.info(
            "benders 0: UB %.2f Lagrangian LB %s",
            ub,
            "n/a" if lagr is None else f"{lagr:.2f}",
        )
    iters: list[dict[str, Any]] = [
        {
            "iter": 0,
            "lb": lagr,
            "ub": ub,
            "best_ub": ub,
            "frac": 0.0,
            "gap": (ub - lb) / max(abs(ub), 1.0),
        }
    ]
    full = False
    for it in range(1, max_iter + 1):
        if (ub - lb) / max(abs(ub), 1.0) < tol:
            break
        heads = _heads(cases, q_hat, p_hat)
        box = None if full else {t: tr.box(v) for t, v in p_hat.items()}
        sol = solve(
            build_upstream(
                opt, cases[0].planning, heads, cuts=cuts, trust=box, net=net
            ),
            f"bd{it}_{tag}_master",
            mip,
        )
        up = read_upstream(sol, heads, master=True, net=net)
        active = box is not None and any(
            abs(a - b) >= 0.999 * d
            for t in p_hat
            for a, b, d in zip(up.p_head[t], p_hat[t], box[t])
            if d > 0.0
        )
        if not active:
            lb = max(lb, up.obj)
        subs = solve_feeders(
            cases, solve, mip=False, label=f"bd{it}_{tag}", caps=up.p_head, jobs=jobs
        )
        secs += up.seconds + sum(r.seconds for r in subs.values())
        total = up.upstream + sum(r.cost for r in subs.values())
        for t, r in subs.items():
            cuts[t].append(r.cut())
        pred = ub - up.obj
        if total < ub - 1e-9 * max(abs(ub), 1.0):
            if ub - total >= 0.1 * pred and active:
                tr.frac *= tr.grow
            ub = total
            best = (up, subs)
            p_hat = {t: list(v) for t, v in up.p_head.items()}
            q_hat = {t: list(r.q) for t, r in subs.items()}
            if lagrange:
                lg, pres, s_l = lagrangian_bound(
                    cases,
                    opt,
                    solve,
                    _heads(cases, q_hat, p_hat),
                    up.lam,
                    label=f"bd{it}_{tag}_lagr",
                    jobs=jobs,
                    net=net,
                )
                secs += s_l
                for t, r in pres.items():
                    cuts[t].append(r.cut())
                if lg is not None:
                    lb = max(lb, lg)
        elif active:
            tr.frac = max(tr.frac * tr.shrink, tr.min_frac)
        gap = (ub - lb) / max(abs(ub), 1.0)
        local = (ub - up.obj) / max(abs(ub), 1.0)
        iters.append(
            {
                "iter": it,
                "lb": up.obj,
                "ub": total,
                "best_ub": ub,
                "gap": gap,
                "box_active": active,
                "frac": 0.0 if full else tr.frac,
                "alpha": sum(up.alpha.values()),
                "v": sum(r.cost for r in subs.values()),
            }
        )
        logger.info(
            "benders %d: master %.2f UB %.2f LB %.2f gap %.2e box %s",
            it,
            up.obj,
            ub,
            lb,
            gap,
            "on" if active else "off",
        )
        if gap < tol:
            break
        # once the boxed model is within tol of the incumbent, check the
        # bound with a master without box (it is also a trial point)
        full = local < tol and box is not None
    up, subs = best
    total = ub
    if mip:
        # integer feeders at the master's head imports (capped) and at its
        # head prices (priced); each is then priced exactly by an upstream
        # MIP at the imports the feeder MIPs really take.  The cheaper wins.
        finals: list[tuple[float, UpstreamResult, dict[str, FeederResult]]] = []
        variants: list[tuple[str, dict[str, Any]]] = [
            ("cap", {"caps": up.p_head}),
            ("price", {"prices": {t: list(v) for t, v in up.lam.items()}}),
        ]
        for kind, kw in variants:
            fm = solve_feeders(
                cases, solve, mip=True, label=f"bd_final_{kind}_{tag}", jobs=jobs, **kw
            )
            hm = _heads(
                cases, {t: r.q for t, r in fm.items()}, {t: r.p for t, r in fm.items()}
            )
            sol = solve(
                build_upstream(opt, cases[0].planning, hm, net=net),
                f"bd_final_{kind}_{tag}_up",
                mip,
            )
            um = read_upstream(sol, hm, master=False, net=net)
            secs += um.seconds + sum(r.seconds for r in fm.values())
            finals.append((um.obj + sum(r.cost for r in fm.values()), um, fm))
        total, up, subs = min(finals, key=lambda x: x[0])
        up.upstream = up.obj
    return StudyResult(
        method="benders",
        mip=mip,
        total=total,
        upstream=up.upstream,
        feeders={r.tag: r.cost for r in subs.values()},
        built=_merge_built(up, subs),
        solve_seconds=secs,
        wall_seconds=time.perf_counter() - t0,
        iterations=iters,
        lower_bound=lb,
        losses_mwh=up.losses + sum(r.losses for r in subs.values()),
    )


# ── CLI ─────────────────────────────────────────────────────────────────


def parse_feeder(text: str) -> FeederSpec:
    """``name[@seed][:shape]`` -> spec (``synthN`` = synthetic N-bus feeder)."""
    name, _, shape = text.partition(":")
    name, _, seed = name.partition("@")
    tag = name + (f"s{seed}" if seed else "")
    if name.startswith("synth") and name[5:].isdigit():
        dss = synthetic_feeder_dss(int(name[5:]), seed=int(seed or 1))
        net = build_network(DssParser().parse_text(dss))
    elif name in FEEDERS:
        path = feeder_path(name)
        if path is None:
            raise FileNotFoundError(
                f"feeder '{name}' not available (GTOPT_OPENDSS_FEEDERS)"
            )
        net = build_network(parse_dss(path))
    else:
        fpath = Path(name)
        if not fpath.is_file():
            raise FileNotFoundError(name)
        net = build_network(parse_dss(fpath))
        tag = fpath.stem
    return FeederSpec(tag=tag, net=net, shape=shape or "flat")


def _attach_map(text: str | None) -> dict[str, str]:
    out: dict[str, str] = {}
    for item in (text or "").split(","):
        if not item.strip():
            continue
        tag, sep, bus = item.partition("=")
        if not sep or not tag.strip() or not bus.strip():
            raise ValueError(f"bad --attach item '{item}' (want tag=bus)")
        out[tag.strip()] = bus.strip()
    return out


def build_layers(
    args: argparse.Namespace, opt: DecompOptions
) -> tuple[list[FeederCase], UpstreamNet | None]:
    """Feeder cases and upstream network from the layering options."""
    model = args.upstream_model
    if args.network is not None:
        if args.network == "mesh-example":
            planning = network_planning(meshed_example_spec(), opt)
        elif args.network.endswith(".json"):
            planning = json.loads(Path(args.network).read_text(encoding="utf-8"))
        else:
            path = Path(args.network)
            if not path.is_file():
                raise FileNotFoundError(args.network)
            spec = FeederSpec(
                tag=path.stem,
                net=build_network(parse_dss(path)),
                shape=args.network_shape,
            )
            planning = network_planning(spec, opt)
        system = planning["system"]
        heads = select_heads(
            system,
            heads=args.split_at.split(",") if args.split_at else None,
            max_kv=args.split_kv,
        )
        if not heads:
            raise ValueError("no radial subtree to decompose")
        net, cases = split_planning(
            planning,
            opt,
            heads,
            model=model or "kirchhoff",
            fix_head_voltage=args.fix_head_voltage,
        )
        if args.feeders:
            raise ValueError("give either feeders or --network, not both")
        return cases, net
    if not args.feeders:
        raise ValueError("no feeders (give feeder specs or --network)")
    cases = [build_feeder_case(parse_feeder(f), opt) for f in args.feeders]
    if args.upstream is not None:
        attach = _attach_map(args.attach)
        tags = {fc.tag for fc in cases}
        if set(attach) != tags:
            raise ValueError(
                f"--attach must name every feeder: {', '.join(sorted(tags))}"
            )
        net = load_upstream(
            args.upstream,
            attach,
            model=model or "kirchhoff",
            fix_head_voltage=args.fix_head_voltage,
        )
        return cases, net
    if model not in (None, "lindistflow"):
        return cases, UpstreamNet(**{**asdict(substation_net(opt)), "model": model})
    return cases, None


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of ``opendss2gtopt-vad-decomp``."""
    p = argparse.ArgumentParser(
        prog="opendss2gtopt-vad-decomp",
        description="Decomposed VAD study: feeders, substation, monolithic "
        "reference, two-pass and Benders (see docs/methods/"
        "distribution-expansion.md).",
    )
    p.add_argument(
        "feeders",
        nargs="*",
        help="feeder specs name[@seed][:shape]: ieee123, ieee34, "
        "synth251@2, or a .dss path; shapes: " + ", ".join(LOAD_SHAPES),
    )
    p.add_argument("-w", "--workdir", type=Path, required=True)
    p.add_argument(
        "--gtopt", default=None, help="gtopt binary (default: GTOPT_BIN or PATH)"
    )
    p.add_argument("--solver", default="highs")
    p.add_argument("--threads", type=int, default=1)
    p.add_argument("--jobs", type=int, default=1, help="feeder solves in parallel")
    p.add_argument("--lp-algorithm", default=None)
    p.add_argument("--methods", default=",".join(METHODS))
    p.add_argument("--mip", action="store_true", help="integer candidates (MIP)")
    p.add_argument("--mip-gap", type=float, default=1e-3)
    p.add_argument("--tol", type=float, default=1e-3, help="Benders relative gap")
    p.add_argument("--max-iter", type=int, default=30)
    p.add_argument(
        "--trust",
        type=float,
        default=0.1,
        help="initial Benders box half-width (share of the head import)",
    )
    p.add_argument(
        "--price-iters",
        type=int,
        default=0,
        help="extra two-pass rounds at the upstream MV price",
    )
    p.add_argument("--growth", type=float, default=1.6)
    p.add_argument("--band", type=float, default=0.06)
    p.add_argument("--head-pu", type=float, default=1.03, help="OLTC set point")
    p.add_argument(
        "--mv-kv",
        type=float,
        default=13.2,
        help="common MV level (0 = keep each feeder's own kV)",
    )
    p.add_argument("--sub-capacity", type=float, default=16.0, help="existing MVA")
    p.add_argument("--sub-module", type=float, default=16.0, help="module MVA")
    p.add_argument("--sub-modules", type=int, default=3)
    p.add_argument("--energy-price", type=float, default=None)
    p.add_argument(
        "--time-mode",
        choices=TIME_MODES,
        default="peak",
        help="peak day (USD/day), typical days (USD/yr) or multiyear (PV)",
    )
    p.add_argument("--years", type=int, default=4, help="multiyear horizon")
    p.add_argument(
        "--growth-rate",
        type=float,
        default=None,
        help="multiyear yearly growth (default: growth^(1/years)-1)",
    )
    p.add_argument(
        "--typical-days",
        type=Path,
        default=None,
        help="CSV name,weight,load,flatten,pv (weights sum to 365)",
    )
    p.add_argument(
        "--class-shapes",
        type=Path,
        default=None,
        help="CSV class,h1..h24 of customer-class load shapes",
    )
    lay = p.add_argument_group(
        "layering (which part is decomposed; default: every feeder below one "
        "HV/MV substation)"
    )
    lay.add_argument(
        "--network",
        default=None,
        help="whole network to split: an OpenDSS .dss, a gtopt planning "
        ".json (already prepared) or 'mesh-example'; the radial subtrees "
        "become the subproblems, the (meshed) rest the upstream",
    )
    lay.add_argument(
        "--network-shape",
        default="residential",
        help="class load shape of an OpenDSS --network",
    )
    lay.add_argument(
        "--split-at",
        default=None,
        help="comma-separated head buses of the decomposed subtrees",
    )
    lay.add_argument(
        "--split-kv",
        type=float,
        default=1.0,
        help="without --split-at: decompose every topmost radial subtree "
        "at or below this kV (default 1.0 = the LV feeders)",
    )
    lay.add_argument(
        "--upstream",
        type=Path,
        default=None,
        help="stand-alone upstream network (.json / .dss) the feeders "
        "attach to (needs --attach)",
    )
    lay.add_argument(
        "--attach",
        default=None,
        help="feeder attachment buses tag=bus,... (with --upstream)",
    )
    lay.add_argument(
        "--upstream-model",
        choices=UPSTREAM_MODELS,
        default=None,
        help="upstream network model (default: lindistflow for the "
        "substation, kirchhoff for --network / --upstream)",
    )
    lay.add_argument(
        "--fix-head-voltage",
        action="store_true",
        help="lindistflow upstream: hold the attachment buses at "
        "--head-pu (always on for the default substation)",
    )
    p.add_argument(
        "--write-only",
        action="store_true",
        help="write the monolithic and feeder cases, do not solve",
    )
    p.add_argument("--json", type=Path, default=None, help="results JSON")
    p.add_argument(
        "--signed-head",
        action="store_true",
        help="the head may export (P < 0): an export sink at head_src and "
        "a signed head adjustment in the Benders master",
    )
    p.add_argument(
        "--cut-form",
        choices=("accumulator", "compact"),
        default="accumulator",
        help="Benders cut rows: per-block running sum (default) or one "
        "stage-scope row per cut (single-stage cases)",
    )
    return p


def options_from_args(args: argparse.Namespace) -> DecompOptions:
    """:class:`DecompOptions` from the parsed CLI."""
    opt = DecompOptions(
        growth=args.growth,
        band=args.band,
        head_pu=args.head_pu,
        mv_kv=args.mv_kv or None,
        integer=args.mip,
        sub_capacity_mva=args.sub_capacity,
        sub_module_mva=args.sub_module,
        sub_modules=args.sub_modules,
        energy_price=args.energy_price,
        time_mode=args.time_mode,
        years=args.years,
        growth_rate=args.growth_rate,
        signed_head=args.signed_head,
        cut_form=args.cut_form,
    )
    if args.typical_days is not None:
        opt.days = tuple(load_days_csv(args.typical_days))
    return opt


def run_study(
    cases: list[FeederCase],
    opt: DecompOptions,
    solve: SolveFn,
    *,
    methods: list[str],
    mip: bool,
    tol: float = 1e-3,
    max_iter: int = 30,
    price_iters: int = 0,
    jobs: int = 1,
    trust: float = 0.1,
    net: UpstreamNet | None = None,
) -> list[StudyResult]:
    """Run the selected methods; two-pass pass A seeds Benders (LP)."""
    out: list[StudyResult] = []
    init: dict[str, FeederResult] | None = None
    for m in methods:
        if m == "monolithic":
            out.append(monolithic(cases, opt, solve, mip=mip, net=net))
        elif m == "two-pass":
            res, first = two_pass(
                cases, opt, solve, mip=mip, price_iters=price_iters, jobs=jobs, net=net
            )
            out.append(res)
            if not mip:
                init = first
        elif m == "benders":
            out.append(
                benders(
                    cases,
                    opt,
                    solve,
                    mip=mip,
                    tol=tol,
                    max_iter=max_iter,
                    jobs=jobs,
                    init=init,
                    trust=TrustRegion(frac=trust),
                    net=net,
                )
            )
        else:
            raise ValueError(f"unknown method '{m}' (known: {', '.join(METHODS)})")
    return out


def format_table(results: list[StudyResult]) -> str:
    """Plain-text summary table."""
    rows = [
        "method          mip  objective      upstream   losses[MWh] solve[s] wall[s] iters"
    ]
    for r in results:
        rows.append(
            f"{r.method:<15} {'yes' if r.mip else 'no ':<4} {r.total:>12.2f} "
            f"{r.upstream:>12.2f} {r.losses_mwh:>11.1f} {r.solve_seconds:>8.1f} "
            f"{r.wall_seconds:>7.1f} {len(r.iterations):>5}"
        )
    return "\n".join(rows)


def main(argv: list[str] | None = None) -> int:
    """Entry point of ``opendss2gtopt-vad-decomp``."""
    logging.basicConfig(level=logging.INFO, format="%(message)s")
    args = parse_args_checked(make_parser(), argv)
    opt = options_from_args(args)
    if args.class_shapes is not None:
        LOAD_SHAPES.update(load_shapes_csv(args.class_shapes))
    try:
        cases, net = build_layers(args, opt)
    except (FileNotFoundError, KeyError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    args.workdir.mkdir(parents=True, exist_ok=True)
    if args.write_only:
        (args.workdir / "monolithic.json").write_text(
            json.dumps(build_monolithic(opt, cases, net), indent=1), encoding="utf-8"
        )
        if net is not None:
            (args.workdir / "upstream_network.json").write_text(
                json.dumps(net.system, indent=1), encoding="utf-8"
            )
        for fc in cases:
            (args.workdir / f"feeder_{fc.tag}.json").write_text(
                json.dumps(set_priced(fc, opt.price()), indent=1), encoding="utf-8"
            )
        print(f"wrote {len(cases) + 1} cases to {args.workdir}")
        return 0
    from gtopt_shared.testing.roundtrip import (  # pylint: disable=import-outside-toplevel
        gtopt_binary,
    )

    binary = args.gtopt or gtopt_binary()
    if not binary:
        print("error: gtopt binary not found (--gtopt or GTOPT_BIN)", file=sys.stderr)
        return 2
    runner = GtoptRunner(
        binary=binary,
        workdir=args.workdir,
        solver=args.solver,
        threads=args.threads,
        mip_gap=args.mip_gap,
        lp_algorithm=args.lp_algorithm,
    )
    methods = [m.strip() for m in args.methods.split(",") if m.strip()]
    results = run_study(
        cases,
        opt,
        runner,
        methods=methods,
        mip=args.mip,
        tol=args.tol,
        max_iter=args.max_iter,
        price_iters=args.price_iters,
        jobs=args.jobs,
        trust=args.trust,
        net=net,
    )
    print(format_table(results))
    if args.json:
        args.json.write_text(
            json.dumps([asdict(r) for r in results], indent=1), encoding="utf-8"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
