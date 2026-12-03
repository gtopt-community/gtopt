# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Sequential LP to AC feasibility with OpenDSS as the AC oracle (``ac_slp``).

LinDistFlow drops three terms of the full DistFlow branch equations.
Per line (series ``z = r + jx`` [ohm] at its voltage ``V`` [kV]) and
block, with ``P, Q`` the flow at the sending end and
``l = sum_ph |I_ph|^2`` [kA^2] the branch current::

    w_b = w_a/t^2 - 2(rP + xQ)/V^2 + (r^2 + x^2) l / V^2   (voltage)
    P_recv = P - r l,   Q_recv = Q - x l                    (losses)

and a shunt capacitor injects ``q n |V|^2``, not ``q n vmin^2``.  One
iteration solves gtopt, writes the dispatch (and plan) to OpenDSS, runs
the AC power flow per block, evaluates the dropped terms at the AC
point and feeds them back as constants of the next LP (the ``Line``
fields ``ldf_drop_offset``, ``ldf_ploss_{a,b}``, ``ldf_qloss_{a,b}`` and
``Capacitor.ldf_vsq``)::

    k = 0:  plain LinDistFlow (LP or MIP)
    k >= 1: LinDistFlow + AC terms of iterate k-1, until
            max_b |V_ldf - V_ac| < tol_v  and  |dobj| <= tol_obj |obj|

At a fixed point the LP rows hold the AC solution exactly, so the LP
voltages are the AC voltages of its own decisions.  With expansion
candidates (a MIP) the first solve picks the plan; later iterations by
default fix it (built candidates become existing elements, the rest
are dropped) and iterate on the LP; ``resolve_mip`` re-solves the MIP
every iteration instead.

Losses: ``loss_mode = "ac"`` (default) turns gtopt's loss model off from
k = 1 and books the AC ``r l`` at the receiving end; ``"model"`` keeps the
loss PWL (its marginal loss cost stays in the LP) and books only the
difference ``r l - loss_LP``.  The reactive loss ``x l`` is always booked
(``q_loss``).  ``damping`` < 1 under-relaxes the terms between
iterations (``c_k = damping c_ac + (1 - damping) c_k-1``).
"""

from __future__ import annotations

import copy
import json
import logging
import math
import subprocess
import time
from collections.abc import Callable, Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from . import ac
from .convert import _dss_name, _sched, planning_to_dss, read_dispatch

_log = logging.getLogger(__name__)

#: Investment / expansion fields removed from a candidate that is fixed.
_EXPANSION_FIELDS = (
    "expcap",
    "expmod",
    "capmax",
    "integer_expmod",
    "annual_capcost",
    "annual_derating",
    "overnight_capcost",
    "economic_life",
    "wacc",
    "fixed_om_cost",
)

#: ``(class, array)`` of the elements with expansion candidates.
_EXPANDABLE = (
    ("Line", "line_array"),
    ("Battery", "battery_array"),
    ("Generator", "generator_array"),
    ("Capacitor", "capacitor_array"),
)

LOSS_MODES = ("ac", "model")
OPERATIONAL_MODES = ("relax", "keep")


@dataclass
class SlpOptions:  # pylint: disable=too-many-instance-attributes
    """Knobs of the AC sequential-LP loop."""

    max_iter: int = 8
    tol_v: float = 1e-4  # max |V_ldf - V_ac| [p.u.]
    tol_obj: float = 1e-4  # relative objective change
    blocks: str | Sequence[int] = "all"  # "all", "peak" or 0-based blocks
    loss_mode: str = "ac"
    q_loss: bool = True
    drop_offset: bool = True
    capacitor_vsq: bool = True
    damping: float = 1.0
    resolve_mip: bool = False
    operational: str = "relax"  # fixed plan: relax / keep tap, cap, switch ints
    frequency: float = 60.0

    def validate(self) -> None:
        """Raise ``ValueError`` on an inconsistent option."""
        if self.loss_mode not in LOSS_MODES:
            raise ValueError(f"loss_mode must be one of {LOSS_MODES}")
        if self.operational not in OPERATIONAL_MODES:
            raise ValueError(f"operational must be one of {OPERATIONAL_MODES}")
        if not 0.0 < self.damping <= 1.0:
            raise ValueError("damping must be in (0, 1]")
        if self.max_iter < 0:
            raise ValueError("max_iter must be >= 0")


@dataclass
class SolveResult:
    """Outcome of one gtopt run."""

    ok: bool
    obj: float = math.nan
    out: Path | None = None
    seconds: float = 0.0
    message: str = ""


#: ``solve(planning, tag) -> SolveResult``
SolveFn = Callable[[dict[str, Any], str], SolveResult]


@dataclass
class IterationRecord:  # pylint: disable=too-many-instance-attributes
    """One SLP iteration as reported."""

    k: int
    obj: float
    max_dv: float
    mean_dv: float
    worst_bus: str
    worst_block: int
    vmin_ac: float
    ac_converged: bool
    solve_s: float
    ac_s: float
    plan: dict[str, float] = field(default_factory=dict)


@dataclass
class SlpResult:
    """Iterations, the final planning and whether the loop converged."""

    converged: bool
    iterations: list[IterationRecord]
    planning: dict[str, Any]
    out: Path | None
    plan0: dict[str, float]
    plan_final: dict[str, float]

    @property
    def plan_changed(self) -> bool:
        """Whether the final plan differs from the plain-LinDistFlow one."""
        return _plan_differs(self.plan0, self.plan_final)

    def to_json(self) -> dict[str, Any]:
        """JSON-ready summary (no planning)."""
        return {
            "converged": self.converged,
            "plan_changed": self.plan_changed,
            "plan0": self.plan0,
            "plan_final": self.plan_final,
            "iterations": [asdict(r) for r in self.iterations],
        }


# ── gtopt runner ─────────────────────────────────────────────────────


def gtopt_solver(
    gtopt: str | Path,
    workdir: str | Path,
    extra_args: Sequence[str] = (),
) -> SolveFn:
    """A :data:`SolveFn` running the ``gtopt`` binary in ``workdir/<tag>``."""
    root = Path(workdir)

    def solve(planning: dict[str, Any], tag: str) -> SolveResult:
        d = root / tag
        d.mkdir(parents=True, exist_ok=True)
        case = d / "case.json"
        case.write_text(json.dumps(planning), encoding="utf-8")
        out = d / "out"
        cmd = [str(gtopt), str(case), "-d", str(out), *extra_args]
        t0 = time.monotonic()
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            cmd, capture_output=True, text=True, check=False
        )
        dt = time.monotonic() - t0
        (d / "log.txt").write_text(proc.stdout + proc.stderr, encoding="utf-8")
        if proc.returncode != 0:
            return SolveResult(
                ok=False,
                seconds=dt,
                message=(proc.stderr or proc.stdout)[-400:],
            )
        return SolveResult(ok=True, obj=read_objective(out), out=out, seconds=dt)

    return solve


def read_objective(out: Path) -> float:
    """``obj_value`` of a gtopt ``solution.csv``."""
    lines = (out / "solution.csv").read_text(encoding="utf-8").splitlines()
    hdr = [h.strip().strip('"') for h in lines[0].split(",")]
    row = lines[1].split(",")
    return float(row[hdr.index("obj_value")])


# ── plan fixing ──────────────────────────────────────────────────────


def _is_candidate(elem: dict[str, Any]) -> bool:
    return "expcap" in elem


def has_integers(planning: dict[str, Any]) -> bool:
    """Whether the planning has integer expansion or operation variables."""
    system = planning["system"]
    for _, arr in _EXPANDABLE:
        for e in system.get(arr, []):
            if e.get("integer_expmod") and _is_candidate(e):
                return True
    for ln in system.get("line_array", []):
        if ln.get("tap_steps") or ln.get("switchable"):
            return True
    return any(
        c.get("switched") and c.get("integer_steps", True)
        for c in system.get("capacitor_array", [])
    )


def built_plan(planning: dict[str, Any], results_dir: Path) -> dict[str, float]:
    """``name -> installed capacity`` of every expandable element (max over
    stages) and ``name -> 0/1`` of every switchable line."""
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415
    from gtopt_shared.results_reader import GtoptResults  # noqa: PLC0415

    res = GtoptResults(results_dir, TimeGrid.from_planning(planning))
    out: dict[str, float] = {}
    system = planning["system"]
    for cls, arr in _EXPANDABLE:
        has = res.has(cls, "capainst_sol")
        for e in system.get(arr, []):
            if not _is_candidate(e):
                continue
            v = (
                float(res.stage_of(cls, "capainst_sol", e.get("uid")).max())
                if has
                else 0.0
            )
            out[str(e["name"])] = round(v, 9)
    if res.has("Line", "switch_sol"):
        for ln in system.get("line_array", []):
            if ln.get("switchable"):
                v = float(res.stage_of("Line", "switch_sol", ln.get("uid")).min())
                out[f"switch:{ln['name']}"] = round(v)
    return out


def _plan_differs(a: dict[str, float], b: dict[str, float], tol: float = 1e-6) -> bool:
    keys = a.keys() | b.keys()
    return any(abs(a.get(k, 0.0) - b.get(k, 0.0)) > tol for k in keys)


def fix_plan(
    planning: dict[str, Any],
    plan: dict[str, float],
    *,
    operational: str = "relax",
    tol: float = 1e-6,
) -> dict[str, Any]:
    """Copy of *planning* with the expansion plan *plan* fixed.

    A built candidate becomes an existing element of the built capacity
    (lines also get it as ``tmax_ab`` / ``tmax_ba``) and loses its
    investment fields; an unbuilt one (installed capacity 0) is dropped,
    and a built alternative drops the line it ``replaces``.  A switch
    closed in every stage becomes a plain line, one open in every stage
    is dropped.  ``operational = "relax"`` turns discrete taps
    (``tap_steps``) and integer capacitor steps continuous, so the
    fixed planning is an LP.
    """
    fixed = copy.deepcopy(planning)
    system = fixed["system"]
    dropped: set[str] = set()
    for _, arr in _EXPANDABLE:
        keep: list[dict[str, Any]] = []
        for e in system.get(arr, []):
            name = str(e["name"])
            if not _is_candidate(e):
                keep.append(e)
                continue
            cap = plan.get(name, 0.0)
            if cap <= tol:
                dropped.add(name)
                continue
            for f in _EXPANSION_FIELDS:
                e.pop(f, None)
            e["capacity"] = round(cap, 9)
            if arr == "line_array":
                e["tmax_ab"] = e["tmax_ba"] = round(cap, 9)
                if e.get("type") == "candidate":
                    e["type"] = "line"
            keep.append(e)
        if arr in system:
            system[arr] = keep
    lines = system.get("line_array", [])
    uid_name = {str(ln.get("uid")): str(ln["name"]) for ln in lines}
    replaced = set()
    for ln in lines:
        rep = ln.pop("replaces", None)
        if rep is not None:
            replaced.add(uid_name.get(str(rep), str(rep)))
    out_lines = []
    for ln in lines:
        name = str(ln["name"])
        if name in replaced:
            continue
        if ln.get("switchable") and operational == "relax":
            state = plan.get(f"switch:{name}")
            if state is not None:
                if state < 0.5:
                    continue
                ln.pop("switchable")
        if operational == "relax":
            ln.pop("tap_steps", None)
        out_lines.append(ln)
    system["line_array"] = out_lines
    if operational == "relax":
        for cap in system.get("capacitor_array", []):
            if cap.get("switched"):
                cap["integer_steps"] = False
    _log.info(
        "fixed plan: %d candidates dropped, %d lines replaced",
        len(dropped),
        len(replaced),
    )
    return fixed


# ── AC evaluation ────────────────────────────────────────────────────


@dataclass
class BlockAc:
    """AC solution of one block next to the LinDistFlow voltages."""

    block: int
    sol: ac.AcSolution
    vpu_ldf: dict[str, float]
    max_dv: float
    mean_dv: float
    worst_bus: str


def block_loads(planning: dict[str, Any]) -> list[float]:
    """Total ``lmax`` per flat block."""
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415

    n = TimeGrid.from_planning(planning).n_blocks
    tot = [0.0] * n
    for d in planning["system"].get("demand_array", []):
        for b in range(n):
            tot[b] += float(_sched(d.get("lmax"), b) or 0.0)
    return tot


def select_blocks(planning: dict[str, Any], blocks: str | Sequence[int]) -> list[int]:
    """Flat 0-based blocks the AC power flow is run on."""
    loads = block_loads(planning)
    if blocks == "all":
        return list(range(len(loads)))
    if blocks == "peak":
        return [max(range(len(loads)), key=lambda b: loads[b])]
    if isinstance(blocks, str):
        raise ValueError(f"unknown block selection '{blocks}'")
    picked = sorted({int(b) for b in blocks})
    bad = [b for b in picked if not 0 <= b < len(loads)]
    if bad:
        raise ValueError(f"blocks out of range: {bad}")
    return picked


def _slack_names(planning: dict[str, Any]) -> set[str]:
    buses = planning["system"].get("bus_array", [])
    out = {str(b["name"]) for b in buses if b.get("reference_voltage") is not None}
    if not out:
        out = {str(b["name"]) for b in buses if b.get("reference_theta") is not None}
    return out or ({str(buses[0]["name"])} if buses else set())


def ac_check(
    planning: dict[str, Any],
    out: Path,
    blocks: Sequence[int],
    *,
    engine: Any = None,
    frequency: float = 60.0,
) -> list[BlockAc]:
    """AC power flow of the solved dispatch in *blocks*."""
    from .main import gtopt_vsq  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    slack = _slack_names(planning)
    res: list[BlockAc] = []
    for b in blocks:
        disp = read_dispatch(planning, out, b)
        script = planning_to_dss(planning, block=b, dispatch=disp, frequency=frequency)
        sol = ac.solve_text(script, engine)
        vpu = ac.vpu_from_vsq(gtopt_vsq(planning, out, b))
        if vpu:
            cmp = ac.compare_voltages(vpu, sol, skip=slack)
            res.append(
                BlockAc(b, sol, vpu, cmp.max_abs_dv, cmp.mean_abs_dv, cmp.worst_bus)
            )
        else:
            res.append(BlockAc(b, sol, vpu, math.nan, math.nan, ""))
    return res


# ── correction terms ─────────────────────────────────────────────────

_LINE_FIELDS = (
    "ldf_drop_offset",
    "ldf_ploss_a",
    "ldf_ploss_b",
    "ldf_qloss_a",
    "ldf_qloss_b",
)


@dataclass
class Corrections:
    """Per-element, per-flat-block AC correction terms."""

    line: dict[str, dict[str, list[float]]] = field(default_factory=dict)
    capacitor_vsq: dict[str, list[float]] = field(default_factory=dict)


def _line_params(
    ln: dict[str, Any], kv: dict[str, float], by_uid: dict[int, str]
) -> tuple[float, float, float]:
    r = float(_sched(ln.get("resistance"), 0) or 0.0)
    x = float(_sched(ln.get("reactance"), 0) or 0.0)
    v = _sched(ln.get("voltage"), 0)
    if not v:
        b = ln["bus_b"]
        v = kv.get(by_uid[b] if isinstance(b, int) else str(b), 1.0)
    return r, x, float(v)


def _model_losses(planning: dict[str, Any], out: Path | None) -> dict[str, list[float]]:
    """Per-line ``loss_sol`` [MW] of a gtopt run (empty when absent)."""
    if out is None:
        return {}
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415
    from gtopt_shared.results_reader import GtoptResults  # noqa: PLC0415

    res = GtoptResults(out, TimeGrid.from_planning(planning))
    if not res.has("Line", "loss_sol"):
        return {}
    return {
        str(ln["name"]): [
            float(v) for v in res.block_of("Line", "loss_sol", ln.get("uid"))[0]
        ]
        for ln in planning["system"].get("line_array", [])
    }


def compute_corrections(  # pylint: disable=too-many-locals,too-many-arguments
    planning: dict[str, Any],
    acs: Sequence[BlockAc],
    *,
    n_blocks: int,
    options: SlpOptions,
    model_loss: dict[str, list[float]] | None = None,
    previous: Corrections | None = None,
) -> Corrections:
    """AC correction terms of every line / capacitor and block.

    Blocks without an AC solution take the terms of the solved block of
    the closest total load, scaled by the squared load ratio (losses and
    the current-driven offset grow with the square of the flow).
    """
    system = planning["system"]
    buses = system.get("bus_array", [])
    by_uid = {int(b["uid"]): str(b["name"]) for b in buses}
    kv = {str(b["name"]): float(b.get("voltage", 1.0) or 1.0) for b in buses}
    loads = block_loads(planning)
    by_block = {a.block: a for a in acs}
    solved = sorted(by_block)
    if not solved:
        raise ValueError("no AC-solved block")

    def source(b: int) -> tuple[BlockAc, float]:
        if b in by_block:
            return by_block[b], 1.0
        ref = min(solved, key=lambda s: abs(loads[s] - loads[b]))
        scale = (loads[b] / loads[ref]) ** 2 if loads[ref] > 0 else 1.0
        return by_block[ref], scale

    corr = Corrections()
    for ln in system.get("line_array", []):
        name = str(ln["name"])
        dss = _dss_name(name).lower()
        r, x, v = _line_params(ln, kv, by_uid)
        vals = {f: [0.0] * n_blocks for f in _LINE_FIELDS}
        any_flow = False
        for b in range(n_blocks):
            blk, scale = source(b)
            br = blk.sol.branches.get(f"line.{dss}") or blk.sol.branches.get(
                f"transformer.{dss}"
            )
            if br is None:
                continue  # not in the AC circuit (unbuilt / replaced / open)
            any_flow = True
            isq = br.isq * scale
            recv = "b" if br.p_a >= 0.0 else "a"
            sign = 1.0 if recv == "b" else -1.0
            if options.drop_offset:
                vals["ldf_drop_offset"][b] = sign * (r * r + x * x) * isq / (v * v)
            ploss = r * isq
            if options.loss_mode == "model":
                ploss -= (model_loss or {}).get(name, [0.0] * n_blocks)[b]
            vals[f"ldf_ploss_{recv}"][b] = ploss
            if options.q_loss:
                vals[f"ldf_qloss_{recv}"][b] = x * isq
        if any_flow:
            corr.line[name] = vals
    if options.capacitor_vsq:
        for cap in system.get("capacitor_array", []):
            bus = cap["bus"]
            bname = (by_uid[bus] if isinstance(bus, int) else str(bus)).lower()
            row = []
            for b in range(n_blocks):
                blk, _ = source(b)
                vac = blk.sol.vpu.get(bname)
                row.append(vac * vac if vac is not None else math.nan)
            if all(math.isfinite(w) for w in row):
                corr.capacitor_vsq[str(cap["name"])] = row
    if previous is not None and options.damping < 1.0:
        _damp(corr, previous, options.damping)
    return corr


def _damp(corr: Corrections, prev: Corrections, beta: float) -> None:
    for name, vals in corr.line.items():
        old = prev.line.get(name)
        for f, row in vals.items():
            base = old[f] if old else [0.0] * len(row)
            vals[f] = [beta * c + (1.0 - beta) * o for c, o in zip(row, base)]
    for name, row in corr.capacitor_vsq.items():
        cbase = prev.capacitor_vsq.get(name)
        if cbase:
            corr.capacitor_vsq[name] = [
                beta * c + (1.0 - beta) * o for c, o in zip(row, cbase)
            ]


def _tb_sched(planning: dict[str, Any], flat: Sequence[float]) -> list[list[float]]:
    """Flat per-block values as a per-stage, per-block field schedule."""
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415

    grid = TimeGrid.from_planning(planning)
    return [
        [
            round(float(v), 12)
            for v in flat[st.first_block : st.first_block + st.count_block]
        ]
        for st in grid.stages
    ]


def apply_corrections(
    planning: dict[str, Any], corr: Corrections, *, loss_mode: str = "ac"
) -> dict[str, Any]:
    """Copy of *planning* carrying the correction terms *corr*."""
    out = copy.deepcopy(planning)
    system = out["system"]
    for ln in system.get("line_array", []):
        for f in _LINE_FIELDS:
            ln.pop(f, None)
        vals = corr.line.get(str(ln["name"]))
        if vals is None:
            continue
        for f, row in vals.items():
            if any(abs(v) > 0.0 for v in row):
                ln[f] = _tb_sched(out, row)
    for cap in system.get("capacitor_array", []):
        cap.pop("ldf_vsq", None)
        crow = corr.capacitor_vsq.get(str(cap["name"]))
        if crow is not None:
            cap["ldf_vsq"] = _tb_sched(out, crow)
    if loss_mode == "ac":
        mo = out.setdefault("options", {}).setdefault("model_options", {})
        mo["line_losses_mode"] = "none"
        mo.pop("use_line_losses", None)
        for ln in system.get("line_array", []):
            ln.pop("line_losses_mode", None)
            ln.pop("use_line_losses", None)
    return out


# ── the loop ─────────────────────────────────────────────────────────


def _record(
    k: int,
    sol: SolveResult,
    acs: Sequence[BlockAc],
    ac_s: float,
    plan: dict[str, float],
) -> IterationRecord:
    worst = max(acs, key=lambda a: a.max_dv if math.isfinite(a.max_dv) else -1.0)
    vmins = [min(a.sol.vpu.values(), default=math.nan) for a in acs]
    return IterationRecord(
        k=k,
        obj=sol.obj,
        max_dv=worst.max_dv,
        mean_dv=sum(a.mean_dv for a in acs) / len(acs),
        worst_bus=worst.worst_bus,
        worst_block=worst.block,
        vmin_ac=min(vmins),
        ac_converged=all(a.sol.converged for a in acs),
        solve_s=round(sol.seconds, 3),
        ac_s=round(ac_s, 3),
        plan=plan,
    )


def run_slp(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    solve: SolveFn,
    options: SlpOptions | None = None,
    *,
    engine: Any = None,
    on_iteration: Callable[[IterationRecord], None] | None = None,
) -> SlpResult:
    """Iterate LinDistFlow + AC terms to a fixed point (see module doc)."""
    opts = options or SlpOptions()
    opts.validate()
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415

    n_blocks = TimeGrid.from_planning(planning).n_blocks
    blocks = select_blocks(planning, opts.blocks)
    base = planning
    integers = has_integers(planning)
    records: list[IterationRecord] = []
    corr: Corrections | None = None
    current = planning
    plan0: dict[str, float] = {}
    plan: dict[str, float] = {}
    inv_offset = 0.0
    last: SolveResult | None = None
    converged = False
    for k in range(opts.max_iter + 1):
        sol = solve(current, f"it{k}")
        if not sol.ok or sol.out is None:
            raise RuntimeError(f"gtopt failed at iteration {k}: {sol.message}")
        if k == 0 or opts.resolve_mip:
            plan = built_plan(current, sol.out)
        if k == 0:
            plan0 = dict(plan)
        t0 = time.monotonic()
        acs = ac_check(
            current, sol.out, blocks, engine=engine, frequency=opts.frequency
        )
        rec = _record(k, sol, acs, time.monotonic() - t0, plan)
        rec.obj = sol.obj + inv_offset
        records.append(rec)
        if on_iteration is not None:
            on_iteration(rec)
        obj_ok = (
            k > 0
            and math.isfinite(records[-2].obj)
            and abs(rec.obj - records[-2].obj) <= opts.tol_obj * max(1.0, abs(rec.obj))
        )
        last = sol
        if rec.max_dv < opts.tol_v and (k == 0 or obj_ok):
            converged = True
            break
        if k == opts.max_iter:
            break
        if k == 0 and integers and not opts.resolve_mip:
            base = fix_plan(planning, plan, operational=opts.operational)
            # the fixed planning has no investment cost: carry the MIP's
            # investment + fixed cost as a constant (fixed plan, no AC
            # terms, same dispatch as the MIP up to the relaxed ints)
            ref = solve(base, "fixed_ref")
            if ref.ok:
                inv_offset = sol.obj - ref.obj
        model_loss = (
            _model_losses(current, sol.out) if opts.loss_mode == "model" else None
        )
        corr = compute_corrections(
            base if k == 0 else current,
            acs,
            n_blocks=n_blocks,
            options=opts,
            model_loss=model_loss,
            previous=corr,
        )
        current = apply_corrections(base, corr, loss_mode=opts.loss_mode)
    return SlpResult(
        converged=converged,
        iterations=records,
        planning=current,
        out=last.out if last else None,
        plan0=plan0,
        plan_final=plan,
    )
