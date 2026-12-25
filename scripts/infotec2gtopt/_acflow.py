# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""AC power flow of every block with pandapower (independent check).

For each stage network (``network_stage_<uid>.json`` + ``ac_extras.json``)
a pandapower net is built once (π lines with their charging, transformers
with the off-nominal ratio, rated power and phase shift, fixed shunts,
every unit as a PV generator); every (scenario, block) of the operating
point tables then sets unit P / set points and bus loads and runs
``pandapower.runpp(distributed_slack=True)``: the AC-vs-DC loss
difference is shared by the committed units by ``slack_weight`` (headroom
``pmax - p`` or ``pmax``), not absorbed by one unit.  The reference
(``ext_grid``) sits at the slack unit's bus with zero weight.

Per block: converged, iterations, min / max V, line and transformer
overloads [MVA], reactive-limit violations, AC and DC losses, time; per
unit: the redistributed MW and units pushed past 0 / Pmax.  Only the main
island (largest by buses, holding the slack) is solved; injections
elsewhere are reported.
"""

from __future__ import annotations

import copy
import json
import logging
import math
import time
from collections import defaultdict
from collections.abc import Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from infotec2gtopt._quality import to_json

logger = logging.getLogger(__name__)

SQRT3 = math.sqrt(3.0)

#: Power-flow attempts, in order: Newton-Raphson from the default start,
#: then from a DC start, then from a flat start (distributed slack is
#: implemented for Newton-Raphson only).
_ATTEMPTS: tuple[dict[str, Any], ...] = (
    {},
    {"init": "dc"},
    {"init": "flat"},
    # continuation: loads and dispatch ramped from a light-load solution
    # with warm starts (a cold start misses a peak block the network
    # does carry: Newton-Raphson from flat / DC lands outside the basin)
    {"ramp": True},
)

#: What a failed pandapower power flow raises (non-convergence, singular
#: Jacobian, inconsistent set points flagged as UserWarning, ...).
_PF_ERRORS: tuple[type[BaseException], ...] = (
    ArithmeticError,
    LookupError,
    ValueError,
    RuntimeError,
    UserWarning,
    np.linalg.LinAlgError,
)


@dataclass
class AcOptions:
    """AC run choices."""

    slack_weights: str = "headroom"  # headroom | pmax
    #: PV units turn PQ at their Q limit (pandapower ``enforce_q_lims``);
    #: False keeps every PV bus and reports the silent breaches instead
    #: (diagnosis only).
    enforce_q_lims: bool = True
    tap_mode: str = "central"  # central | oltc
    oltc_band: tuple[float, float] = (0.98, 1.02)
    blocks: Sequence[int] | None = None
    export_dir: Path | None = None  # write pandapower nets (JSON) here
    max_iteration: int = 30
    reactive_vset: float = 1.0
    #: lines below this |z| [p.u. on 100 MVA] tie their buses into one
    #: voltage-control cluster (two PV set points across a 0.2 km line
    #: otherwise drive GVAr between them)
    vcluster_z_pu: float = 2e-3
    #: When every attempt fails: open the transformers that a DC power
    #: flow loads beyond this % and that close a loop (their two sides
    #: stay connected), then try again (0 = never).  A small transformer
    #: meshing two voltage levels (a normally-open backup in reality)
    #: otherwise makes Newton-Raphson diverge for the whole system.
    open_weak_loops: float = 200.0
    #: Switched reactor / capacitor banks: "discrete" (shunts switched
    #: in or out whole by :func:`switch_banks` before the Q limits) or
    #: "continuous" (each bank a reactive unit regulating within [0, q]).
    bank_mode: str = "discrete"
    #: |V| band of the bank switching pass [p.u.]: below it capacitors go
    #: in and reactors out, above it the reverse.
    bank_band: tuple[float, float] = (0.95, 1.05)
    bank_rounds: int = 20
    #: a converged flow with an in-service bus below this |V| [p.u.] is
    #: the spurious low-voltage solution: the next attempt runs
    min_valid_vm: float = 0.5
    #: A block that fails everything gets up to this many virtual SVCs
    #: (unlimited Q, 1 p.u.), each at the lowest-|V| bus >= ``svc_min_kv``
    #: of the flow at the largest load scaling that still converges
    #: (bisection, ``svc_steps``); their Q is the block's reactive
    #: deficit (``ac_virtual_svc.parquet``).  0 = off.
    virtual_svc: int = 0
    svc_steps: int = 4
    svc_min_kv: float = 100.0
    #: buses (>= ``svc_min_kv``) below this |V| [p.u.] in a converged
    #: block go to ``ac_low_buses.parquet`` (0 = not written)
    low_vm_report: float = 0.9
    #: "collapse": virtual SVCs only for a block that fails (above);
    #: "band": also, in every converged block, up to ``virtual_svc``
    #: virtual SVCs at the buses >= ``svc_min_kv`` farthest outside the
    #: Estado Normal band ``svc_bands``, each holding its bus at the band
    #: edge (units kept at the Q the limits gave them); their Q, positive
    #: injected and negative absorbed, is the block's static reactive
    #: requirement (``ac_virtual_svc.parquet``, ``kind`` = "band").
    svc_mode: str = "collapse"
    #: "targets" mode: (bus name, |V| p.u.) of the control buses whose
    #: virtual SVCs hold them at that voltage in every converged block
    #: (the ECTyRPR static analysis: Kimal / Cumbre 500, Nueva
    #: Pichirropulli / Tineo / Puerto Montt 220 at nominal or base-case
    #: voltage); their Q is the zone's requirement (``kind`` = "target").
    svc_targets: tuple[tuple[str, float], ...] = ()
    #: lines / transformers (exact names) out of service in every block:
    #: an operating-measure scenario such as the ECTyRPR line openings
    #: (Los Changos - Kimal 500 kV C1)
    open_lines: tuple[str, ...] = ()
    #: (kV >=, |V| lo, |V| hi) of the NTSyCS Art. 5-19 Estado Normal band
    svc_bands: tuple[tuple[float, float, float], ...] = (
        (500.0, 0.97, 1.03),
        (200.0, 0.95, 1.05),
        (0.0, 0.93, 1.07),
    )


@dataclass
class PPNet:
    """A pandapower net and the uid -> row maps."""

    net: Any
    bus: dict[int, int] = field(default_factory=dict)
    gen: dict[int, int] = field(default_factory=dict)
    load: dict[int, int] = field(default_factory=dict)
    line: dict[int, int] = field(default_factory=dict)
    trafo: dict[int, int] = field(default_factory=dict)
    ext_grid: int | None = None
    island: set[int] = field(default_factory=set)
    reactive: set[int] = field(default_factory=set)
    #: initial tap positions (restored before every block under OLTC)
    tap0: Any = None
    #: switched bank uid (capacitor_array: negative) -> shunt row
    banks: dict[int, int] = field(default_factory=dict)
    #: pandapower bus row -> voltage-control cluster (buses tied by
    #: near-zero-impedance lines share one voltage set point)
    vcluster: dict[int, int] = field(default_factory=dict)


def _islands(planning: dict[str, Any]) -> list[set[int]]:
    parent: dict[int, int] = {
        int(b["uid"]): int(b["uid"]) for b in planning["system"]["bus_array"]
    }

    def find(a: int) -> int:
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for ln in planning["system"]["line_array"]:
        if ln.get("active", 1) in (0, False):
            continue
        parent[find(int(ln["bus_a"]))] = find(int(ln["bus_b"]))
    comps: dict[int, set[int]] = defaultdict(set)
    for b in parent:
        comps[find(b)].add(b)
    return sorted(comps.values(), key=len, reverse=True)


def to_pandapower(
    planning: dict[str, Any],
    extras: dict[str, Any] | None = None,
    slack_bus: int | None = None,
    opts: AcOptions | None = None,
) -> PPNet:
    """pandapower net of a gtopt network JSON (+ the AC sidecar).

    Without ``extras`` the bus ``shunt_q`` is taken as a fixed shunt and
    lines have no charging (exactly gtopt's data)."""
    import pandapower as pp  # noqa: PLC0415 - optional dependency

    opts = opts or AcOptions()
    ex = extras or {}
    base = float(ex.get("base_mva", 100.0))
    f_hz = float(ex.get("f_hz", 50.0))
    bx, brx = ex.get("buses", {}), ex.get("branches", {})
    sys_ = planning["system"]
    net = pp.create_empty_network(
        name=sys_.get("name", "gtopt"), sn_mva=base, f_hz=f_hz
    )
    out = PPNet(net=net)
    comps = _islands(planning)
    if slack_bus is not None:
        main = next((c for c in comps if slack_bus in c), comps[0] if comps else set())
    else:
        main = comps[0] if comps else set()
    out.island = main
    # a network written with gtopt's AC fields keeps line charging on the
    # line (Line.shunt_q), not lumped into Bus.shunt_q
    ac_fields = any("shunt_q" in ln for ln in sys_["line_array"])
    kv: dict[int, float] = {}
    for b in sys_["bus_array"]:
        uid = int(b["uid"])
        kv[uid] = float(b.get("voltage") or 1.0)
        out.bus[uid] = pp.create_bus(
            net,
            vn_kv=kv[uid],
            name=b.get("name"),
            in_service=uid in main,
            # "n": a 3-winding star point (no virtual SVC there)
            type="n" if ":star:" in str(b.get("description") or "") else "b",
        )
        q = float(b.get("shunt_q") or 0.0)
        if extras is not None and not ac_fields:
            q -= float(bx.get(str(uid), {}).get("charging_q") or 0.0)
        if abs(q) > 1e-9:
            pp.create_shunt(net, out.bus[uid], q_mvar=-q, p_mw=0.0)
    for ln in sys_["line_array"]:
        uid = int(ln["uid"])
        a, b = int(ln["bus_a"]), int(ln["bus_b"])
        on = ln.get("active", 1) not in (0, False) and a in main and b in main
        x = brx.get(str(uid), {})
        r, xo = float(ln.get("resistance") or 0.0), float(ln.get("reactance") or 0.0)
        rate = ln.get("tmax_ab")
        if ln.get("type") == "transformer":
            out.trafo[uid] = _trafo(pp, net, out, ln, x, kv, r, xo, on, opts)
            continue
        km = float(x.get("length_km") or 1.0)
        b_us = float(x.get("b_us") or 0.0)
        if "shunt_q" in ln:
            b_us = float(ln["shunt_q"]) / (kv[a] * kv[a]) * 1e6
        max_i = float(rate) / (SQRT3 * kv[a]) if rate else 99.0
        out.line[uid] = pp.create_line_from_parameters(
            net,
            out.bus[a],
            out.bus[b],
            length_km=km,
            r_ohm_per_km=max(r, 1e-6) / km,
            x_ohm_per_km=max(xo, 1e-6) / km,
            c_nf_per_km=b_us / km / (2.0 * math.pi * f_hz) * 1e3,
            max_i_ka=max_i,
            name=ln.get("name"),
            in_service=on,
        )
    discrete = opts.bank_mode == "discrete"
    ux = ex.get("units", {})
    for g in sys_["generator_array"]:
        uid = int(g["uid"])
        bus = int(g["bus"])
        on = g.get("active", 1) not in (0, False) and bus in main
        if discrete and ux.get(str(uid), {}).get("kind") == "switched_shunt":
            qmax = float(g.get("qmax") or 0.0)
            q = qmax if qmax > 0 else float(g.get("qmin") or 0.0)
            out.banks[uid] = _bank(pp, net, out.bus[bus], q, g.get("name"), on)
            continue
        reactive = float(g.get("pmax") or 0.0) <= 0.0
        if reactive:
            out.reactive.add(uid)
        out.gen[uid] = pp.create_gen(
            net,
            out.bus[bus],
            p_mw=0.0,
            vm_pu=opts.reactive_vset,
            max_q_mvar=float(g.get("qmax") if g.get("qmax") is not None else 9999.0),
            min_q_mvar=float(g.get("qmin") if g.get("qmin") is not None else -9999.0),
            max_p_mw=float(g.get("pmax") or 0.0),
            min_p_mw=0.0,
            name=g.get("name"),
            in_service=on and reactive,
            slack_weight=0.0,
        )
    for c in sys_.get("capacitor_array", []):
        # a switched bank / reactor regulates like a reactive unit within
        # [0, q] (uids kept apart from generators by their sign)
        bus = int(c["bus"])
        q = float(c.get("q_step") or c.get("capacity") or 0.0)
        key = -int(c["uid"])
        if discrete:
            on = c.get("active", 1) not in (0, False) and bus in main
            out.banks[key] = _bank(pp, net, out.bus[bus], q, c.get("name"), on)
            continue
        out.reactive.add(key)
        out.gen[key] = pp.create_gen(
            net,
            out.bus[bus],
            p_mw=0.0,
            vm_pu=opts.reactive_vset,
            max_q_mvar=max(q, 0.0),
            min_q_mvar=min(q, 0.0),
            max_p_mw=0.0,
            name=c.get("name"),
            in_service=c.get("active", 1) not in (0, False) and bus in main,
            slack_weight=0.0,
        )
    out.vcluster = _vclusters(planning, out, opts.vcluster_z_pu, base)
    ref = slack_bus if slack_bus in main else (min(main) if main else None)
    if ref is not None:
        out.ext_grid = pp.create_ext_grid(
            net, out.bus[ref], vm_pu=1.0, slack_weight=0.0
        )
    return out


def _solve(
    net: Any, kw: dict[str, Any], opts: AcOptions, banks: Sequence[int] = ()
) -> Any:
    """One flow (banks switched from all out, then Q-limited when
    enforced); |V| per bus row, or None when it fails.  Leaves no unit
    held."""
    import pandapower as pp  # noqa: PLC0415
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    held: list[tuple[int, int]] = []
    try:
        if banks:
            net.shunt.loc[list(banks), "in_service"] = False
            switch_banks(net, banks, kw, opts.bank_band, opts.bank_rounds)
        if opts.enforce_q_lims:
            held = run_q_limited(net, kw)
        else:
            pp.runpp(net, **kw)
    except (*_PF_ERRORS, ppException):
        return None
    ok = bool(net.converged) and not _low_voltage_solution(net, opts.min_valid_vm)
    vm = net.res_bus.vm_pu.copy() if ok else None
    _release_q_held(net, held, ok=ok)
    return vm


def _band_of(kv: Any, bands: Sequence[tuple[float, float, float]]) -> Any:
    """(lo, hi) |V| arrays of the bus voltages ``kv`` [kV]."""
    kv = np.asarray(kv, dtype=float)
    lo = np.full(kv.shape, np.nan)
    hi = np.full(kv.shape, np.nan)
    for kv_min, b_lo, b_hi in sorted(bands, key=lambda r: r[0]):
        sel = kv >= kv_min
        lo[sel], hi[sel] = b_lo, b_hi
    return lo, hi


def _low_buses(net: Any, opts: AcOptions) -> list[dict[str, Any]]:
    """Energised buses >= ``svc_min_kv`` below ``low_vm_report`` p.u."""
    rb = net.res_bus.vm_pu
    sel = (
        net.bus.in_service.astype(bool)
        & (net.bus.vn_kv >= opts.svc_min_kv)
        & rb.notna()
        & (rb < opts.low_vm_report)
    )
    return [
        {
            "bus": str(net.bus.at[i, "name"]),
            "kv": float(net.bus.at[i, "vn_kv"]),
            "vm_pu": float(rb[i]),
        }
        for i in net.bus.index[sel]
    ]


def target_svcs(net: Any, kw: dict[str, Any], opts: AcOptions) -> list[dict[str, Any]]:
    """Virtual SVCs holding the ``svc_targets`` buses at their |V| (see
    :attr:`AcOptions.svc_targets`) on a scratch copy; rows of a flow that
    converged (an unknown or de-energised bus is skipped)."""
    import pandapower as pp  # noqa: PLC0415
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    by_name = {str(n): i for i, n in net.bus.name.items()}
    added: list[tuple[int, float]] = []
    vm0 = net.res_bus.vm_pu.copy()
    for name, vm in opts.svc_targets:
        bus = by_name.get(name)
        if bus is None or not bool(net.bus.at[bus, "in_service"]):
            continue
        gid = pp.create_gen(
            net,
            bus,
            p_mw=0.0,
            vm_pu=vm,
            max_q_mvar=1e5,
            min_q_mvar=-1e5,
            slack_weight=0.0,
            name=f"virtual_svc:{bus}",
        )
        added.append((int(gid), float(vm0[bus])))
    if not added:
        return []
    try:
        pp.runpp(net, **{**kw, "init": "results"})
    except (*_PF_ERRORS, ppException):
        return []
    if not net.converged:
        return []
    return [
        {
            "bus": str(net.bus.at[int(net.gen.at[g, "bus"]), "name"]),
            "kv": float(net.bus.at[int(net.gen.at[g, "bus"]), "vn_kv"]),
            "q_mvar": float(net.res_gen.at[g, "q_mvar"]),
            "vm_before": v0,
        }
        for g, v0 in added
    ]


def open_named(net: Any, names: Sequence[str]) -> list[str]:
    """Take the lines / transformers named ``names`` out of service;
    returns the names found."""
    want = set(names)
    got: list[str] = []
    for table in ("line", "trafo", "trafo3w"):
        df = getattr(net, table)
        sel = df.name.isin(want)
        df.loc[sel, "in_service"] = False
        got += [str(n) for n in df.name[sel]]
    return got


def band_svcs(net: Any, kw: dict[str, Any], opts: AcOptions) -> list[dict[str, Any]]:
    """Virtual SVCs that bring a converged flow into the Estado Normal
    band (see :attr:`AcOptions.svc_mode`): the bus >= ``svc_min_kv``
    farthest outside it gets an unlimited-Q unit at the band edge, and
    the flow is rerun, up to ``virtual_svc`` units.  ``net`` is a
    scratch copy (the units stay as the Q limits left them); returns the
    rows (bus, kV, Q, |V| before) of a flow that converged."""
    import pandapower as pp  # noqa: PLC0415
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    ok = net.bus.in_service.astype(bool) & (net.bus.vn_kv >= opts.svc_min_kv)
    # a bus whose voltage a unit (or the slack) holds is not a candidate
    held_v = set(net.ext_grid.bus[net.ext_grid.in_service.astype(bool)])
    held_v |= set(net.gen.bus[net.gen.in_service.astype(bool)])
    ok &= ~net.bus.index.isin(list(held_v))
    if "type" in net.bus:
        ok &= net.bus["type"] != "n"  # 3-winding star points
    lo, hi = _band_of(net.bus.vn_kv, opts.svc_bands)
    lo_s = pd.Series(lo, index=net.bus.index)
    hi_s = pd.Series(hi, index=net.bus.index)
    added: list[tuple[int, float]] = []
    vm0 = net.res_bus.vm_pu.copy()
    for _ in range(opts.virtual_svc):
        vm = net.res_bus.vm_pu
        dev = np.maximum(lo_s - vm, 0.0) + np.maximum(vm - hi_s, 0.0)
        dev = dev[ok & vm.notna()]
        if dev.empty or float(dev.max()) <= 1e-4:
            break
        bus = int(dev.idxmax())
        edge = float(lo_s[bus] if vm[bus] < lo_s[bus] else hi_s[bus])
        gid = pp.create_gen(
            net,
            bus,
            p_mw=0.0,
            vm_pu=edge,
            max_q_mvar=1e5,
            min_q_mvar=-1e5,
            slack_weight=0.0,
            name=f"virtual_svc:{bus}",
        )
        added.append((int(gid), float(vm0[bus])))
        try:
            pp.runpp(net, **{**kw, "init": "results"})
        except (*_PF_ERRORS, ppException):
            return []
        if not net.converged:
            return []
    return [
        {
            "bus": str(net.bus.at[int(net.gen.at[g, "bus"]), "name"]),
            "kv": float(net.bus.at[int(net.gen.at[g, "bus"]), "vn_kv"]),
            "q_mvar": float(net.res_gen.at[g, "q_mvar"]),
            "vm_before": v0,
        }
        for g, v0 in added
    ]


def virtual_svcs(
    net: Any, kw: dict[str, Any], opts: AcOptions, banks: Sequence[int] = ()
) -> tuple[list[dict[str, Any]], float]:
    """Place virtual SVCs until the block converges (see
    :attr:`AcOptions.virtual_svc`); returns their rows (bus, kV, Q, the
    load scaling at the nose when placed) and removes them again.  The
    rows are empty when even the virtual SVCs do not make it converge."""
    import pandapower as pp  # noqa: PLC0415

    p_l, q_l, p_g = net.load.p_mw.copy(), net.load.q_mvar.copy(), net.gen.p_mw.copy()

    def scale(lam: float) -> None:
        net.load["p_mw"] = p_l * lam
        net.load["q_mvar"] = q_l * lam
        net.gen.loc[p_g.index, "p_mw"] = p_g * lam

    added: list[tuple[int, float]] = []
    vm = None
    for _ in range(opts.virtual_svc + 1):
        scale(1.0)
        vm = _solve(net, kw, opts, banks)
        if vm is not None or len(added) == opts.virtual_svc:
            break
        lo, v_lo = 0.0, None
        hi = 1.0
        for _ in range(opts.svc_steps):
            mid = (lo + hi) / 2.0
            scale(mid)
            v = _solve(net, kw, opts, banks)
            if v is not None:
                lo, v_lo = mid, v
            else:
                hi = mid
        if v_lo is None:
            break
        ok = net.bus.in_service.astype(bool) & (net.bus.vn_kv >= opts.svc_min_kv)
        bus = int(v_lo[ok].idxmin())
        gid = pp.create_gen(
            net,
            bus,
            p_mw=0.0,
            vm_pu=1.0,
            max_q_mvar=1e5,
            min_q_mvar=-1e5,
            slack_weight=0.0,
            name=f"virtual_svc:{bus}",
        )
        added.append((int(gid), lo))
    scale(1.0)
    rows = []
    if vm is not None:
        for gid, lam in added:
            bus = int(net.gen.at[gid, "bus"])
            rows.append(
                {
                    "bus": str(net.bus.at[bus, "name"]),
                    "kv": float(net.bus.at[bus, "vn_kv"]),
                    "q_mvar": float(net.res_gen.at[gid, "q_mvar"]),
                    "nose_scaling": lam,
                }
            )
    vmin = (
        float(vm[net.bus.in_service.astype(bool)].min()) if vm is not None else math.nan
    )
    net.gen.drop(index=[g for g, _ in added], inplace=True)
    return rows, vmin


def ramp_to_full(
    net: Any, kw: dict[str, Any], start: float = 0.3, step: float = 0.1
) -> None:
    """Solve the block by continuation: scale loads and unit P to
    ``start``, solve from DC, then raise the scaling with warm starts
    (halving the step on a failure) up to 1.  Raises the last flow's
    error when 1 is not reached; loads and dispatch are restored."""
    import pandapower as pp  # noqa: PLC0415
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    p_l, q_l, p_g = net.load.p_mw.copy(), net.load.q_mvar.copy(), net.gen.p_mw.copy()
    sg = net.sgen.p_mw.copy()

    def scale(lam: float) -> None:
        net.load["p_mw"] = p_l * lam
        net.load["q_mvar"] = q_l * lam
        net.gen.loc[p_g.index, "p_mw"] = p_g * lam
        net.sgen.loc[sg.index, "p_mw"] = sg * lam

    try:
        scale(start)
        pp.runpp(net, **{**kw, "init": "dc"})
        last = start
        while last < 1.0:
            nxt = min(1.0, last + step)
            scale(nxt)
            try:
                pp.runpp(net, **{**kw, "init": "results"})
                last = nxt
            except (*_PF_ERRORS, ppException):
                step /= 2.0
                if step < 1e-3:
                    raise
                scale(last)
                pp.runpp(net, **{**kw, "init": "results"})
    finally:
        net.load["p_mw"], net.load["q_mvar"] = p_l, q_l
        net.gen.loc[p_g.index, "p_mw"] = p_g
        net.sgen.loc[sg.index, "p_mw"] = sg


def _low_voltage_solution(net: Any, vmin: float) -> bool:
    """True when an energised bus solved below ``vmin``."""
    vm = net.res_bus.vm_pu[net.bus.in_service.astype(bool)]
    return bool((vm.dropna() < vmin).any())


def _bank(pp: Any, net: Any, bus: int, q: float, name: Any, on: bool) -> int:
    """A switched bank as a pandapower shunt (q > 0 capacitor, < 0
    reactor; pandapower counts absorbed Q positive), out of service until
    :func:`switch_banks` puts it in; ``max_step`` 0 marks an inactive one."""
    return int(
        pp.create_shunt(
            net,
            bus,
            q_mvar=-q,
            p_mw=0.0,
            name=name,
            in_service=False,
            max_step=1 if on else 0,
        )
    )


def switch_banks(
    net: Any,
    rows: Sequence[int],
    kw: dict[str, Any],
    band: tuple[float, float] = (0.95, 1.05),
    rounds: int = 20,
) -> int:
    """Switch banks to a fixed point: at a bus below ``band[0]`` a
    reactor goes out or a capacitor in, above ``band[1]`` the reverse;
    one bank per bus and round (the largest), a bank switched twice
    stays put (no hunting).  Returns the number of switchings.

    The voltages it reads are those of the units held at their Q
    clipped to their limits (PV units with unlimited Q would hide the
    need: a 1 MVA unit absorbing 400 MVAr keeps its bus at 1 p.u. and
    no reactor would ever go in); when that flow fails, those of the
    flow with unlimited Q."""
    import pandapower as pp  # noqa: PLC0415

    lo, hi = band
    sh = net.shunt
    flips: dict[int, int] = defaultdict(int)
    total = 0
    for _ in range(rounds):
        pp.runpp(net, **kw)
        vm = _vm_units_clipped(net, kw)
        pick: dict[int, int] = {}
        for r in rows:
            if flips[r] >= 2 or not sh.at[r, "max_step"]:
                continue
            b = int(sh.at[r, "bus"])
            v = float(vm.at[b])
            reactor = float(sh.at[r, "q_mvar"]) > 0
            if v < lo:
                want = not reactor
            elif v > hi:
                want = reactor
            else:
                continue
            if want == bool(sh.at[r, "in_service"]):
                continue
            best = pick.get(b)
            if best is None or abs(sh.at[r, "q_mvar"]) > abs(sh.at[best, "q_mvar"]):
                pick[b] = r
        if not pick:
            break
        for r in pick.values():
            sh.at[r, "in_service"] = not bool(sh.at[r, "in_service"])
            flips[r] += 1
        total += len(pick)
    return total


def _vm_units_clipped(net: Any, kw: dict[str, Any]) -> Any:
    """|V| with every non-slack unit held at its present Q clipped to
    its limits (from the flow just run); the flow's own |V| when that
    one fails."""
    import pandapower as pp  # noqa: PLC0415

    vm = net.res_bus.vm_pu.copy()
    g = net.gen[net.gen.in_service & ~net.gen.slack.astype(bool)]
    q = net.res_gen.loc[g.index, "q_mvar"]
    held: list[tuple[int, int]] = []
    _hold(
        net,
        held,
        g.index,
        np.clip(q, g.min_q_mvar, g.max_q_mvar),
        net.res_gen.loc[g.index, "p_mw"],
    )
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    try:
        pp.runpp(net, **{**kw, "init": "results"})
        vm = net.res_bus.vm_pu.copy()
    except (*_PF_ERRORS, ppException) as e:  # keep the unlimited-Q voltages
        logger.debug("bank switching: clipped-Q flow failed: %s", e)
    _release_q_held(net, held, ok=False)
    return vm


def _vclusters(
    planning: dict[str, Any], out: PPNet, z_pu: float, base: float
) -> dict[int, int]:
    """pandapower bus row -> cluster root over lines with |z| < z_pu."""
    parent = {row: row for row in out.bus.values()}

    def find(a: int) -> int:
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    kv = {int(b["uid"]): float(b.get("voltage") or 1.0)
          for b in planning["system"]["bus_array"]}  # fmt: skip
    for ln in planning["system"]["line_array"]:
        if ln.get("type") == "transformer" or ln.get("active", 1) in (0, False):
            continue
        a, b = int(ln["bus_a"]), int(ln["bus_b"])
        z = math.hypot(
            float(ln.get("resistance") or 0.0), float(ln.get("reactance") or 0.0)
        )
        if z * base / kv[a] ** 2 < z_pu:
            parent[find(out.bus[a])] = find(out.bus[b])
    return {row: find(row) for row in parent}


def _trafo(
    pp: Any,
    net: Any,
    out: PPNet,
    ln: dict[str, Any],
    x: dict[str, Any],
    kv: dict[int, float],
    r: float,
    xo: float,
    on: bool,
    opts: AcOptions,
) -> int:
    a, b = int(ln["bus_a"]), int(ln["bus_b"])
    t = float(ln.get("tap_ratio") or 1.0)
    vn_hv = kv[a] * t
    vn_lv = kv[b]
    sn = float(x.get("sn_mva") or ln.get("tmax_ab") or 100.0)
    zb = vn_hv * vn_hv / sn
    # ohms are referred to the bus_a side at its nominal voltage
    scale = (vn_hv / kv[a]) ** 2
    vkr = r * scale / zb * 100.0
    vk = max(math.hypot(r, xo) * scale / zb * 100.0, vkr + 1e-4)
    kw: dict[str, Any] = {}
    steps = x.get("tap_steps")
    if opts.tap_mode == "oltc" and x.get("oltc") and steps and x.get("tap_max"):
        n = int(steps) // 2
        span = (float(x["tap_max"]) - float(x["tap_min"])) / max(t, 1e-9)
        kw = {
            "tap_side": "hv",
            "tap_neutral": 0,
            "tap_min": -n,
            "tap_max": int(steps) - n,
            "tap_step_percent": 100.0 * span / max(int(steps), 1),
            "tap_pos": 0,
            # pandapower >= 3 ignores a tap without its changer type
            "tap_changer_type": "Ratio",
        }
    return int(
        pp.create_transformer_from_parameters(
            net,
            out.bus[a],
            out.bus[b],
            sn_mva=sn,
            vn_hv_kv=vn_hv,
            vn_lv_kv=vn_lv,
            vkr_percent=vkr,
            vk_percent=vk,
            pfe_kw=0.0,
            i0_percent=0.0,
            shift_degree=float(ln.get("phase_shift_deg") or 0.0),
            name=ln.get("name"),
            in_service=on,
            **kw,
        )
    )


def _set_block(
    pn: PPNet,
    units: pd.DataFrame,
    inj: pd.DataFrame,
    opts: AcOptions,
) -> dict[int, float]:
    """Set unit P / V and bus loads of one block; returns unit p set."""
    net = pn.net
    gen = net.gen
    gen.loc[:, "p_mw"] = 0.0
    gen.loc[:, "slack_weight"] = 0.0
    if pn.banks:  # every block starts with the banks out
        net.shunt.loc[list(pn.banks.values()), "in_service"] = False
    for uid, grow in pn.gen.items():
        gen.at[grow, "in_service"] = uid in pn.reactive and bool(
            net.bus.at[gen.at[grow, "bus"], "in_service"]
        )
    p_set: dict[int, float] = {}
    vref = None
    for r in units.itertuples(index=False):
        row = pn.gen.get(int(r.unit))
        if row is None or not net.bus.at[gen.at[row, "bus"], "in_service"]:
            continue
        p = float(r.p)
        gen.at[row, "p_mw"] = p
        gen.at[row, "vm_pu"] = float(r.vset)
        gen.at[row, "in_service"] = True
        pmax = float(r.pmax)
        w = max(pmax - p, 0.0) if opts.slack_weights == "headroom" else pmax
        gen.at[row, "slack_weight"] = max(w, 1e-6)
        if not bool(r.pv):
            gen.at[row, "max_q_mvar"] = 0.0
            gen.at[row, "min_q_mvar"] = 0.0
        p_set[int(r.unit)] = p
        if bool(r.slack):
            vref = (int(r.bus), float(r.vset))
    # one voltage set point per bus: the committed units' (all PV units
    # and the reference at a bus must agree)
    # (the same for every bus of a near-zero-impedance cluster)
    clu = gen.bus.map(lambda b: pn.vcluster.get(int(b), int(b)))
    on = gen.in_service
    vbus = gen[on & (gen.p_mw > 0)].groupby(clu[on & (gen.p_mw > 0)]).vm_pu.first()
    gen.loc[on & (gen.p_mw <= 0), "vm_pu"] = opts.reactive_vset
    sel = on & clu.isin(vbus.index)
    gen.loc[sel, "vm_pu"] = clu[sel].map(vbus).to_numpy()
    if pn.ext_grid is not None:
        eg_bus = int(net.ext_grid.at[pn.ext_grid, "bus"])
        same = gen.index[(clu == pn.vcluster.get(eg_bus, eg_bus)) & on]
        v = (
            float(gen.loc[same, "vm_pu"].iloc[0])
            if len(same)
            else (vref[1] if vref else 1.0)
        )
        net.ext_grid.at[pn.ext_grid, "vm_pu"] = v
        gen.loc[same, "vm_pu"] = v
    net.load.loc[:, "p_mw"] = 0.0
    net.load.loc[:, "q_mvar"] = 0.0
    for r in inj.itertuples(index=False):
        lrow = pn.load.get(int(r.bus))
        if lrow is None:
            continue
        net.load.at[lrow, "p_mw"] = float(r.p_load) - float(r.p_unmatched)
        net.load.at[lrow, "q_mvar"] = float(r.q_load)
    return p_set


def _metrics(
    pn: PPNet, p_set: dict[int, float], units: pd.DataFrame
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    net = pn.net
    rb = net.res_bus[net.bus.in_service]
    m: dict[str, Any] = {
        "vmin": float(rb.vm_pu.min()),
        "vmax": float(rb.vm_pu.max()),
        # buses outside 0.9-1.1 p.u., split at 66 kV (MV vs HV)
        "v_high_mv": int(((rb.vm_pu > 1.1) & (net.bus.vn_kv[rb.index] < 66)).sum()),
        "v_high_hv": int(((rb.vm_pu > 1.1) & (net.bus.vn_kv[rb.index] >= 66)).sum()),
        "v_low": int((rb.vm_pu < 0.9).sum()),
        "iterations": int(net._ppc.get("iterations", -1)) if net._ppc else -1,  # noqa: SLF001
    }
    over = 0.0
    n_over = 0
    if len(net.line):
        lines = net.line[net.line.in_service]
        res = net.res_line.loc[lines.index]
        s_from = np.hypot(res.p_from_mw, res.q_from_mvar)
        s_to = np.hypot(res.p_to_mw, res.q_to_mvar)
        rate = SQRT3 * lines.max_i_ka * net.bus.loc[lines.from_bus, "vn_kv"].to_numpy()
        ex = np.maximum(np.maximum(s_from, s_to) - rate.to_numpy(), 0.0)
        over += float(ex.sum())
        n_over += int((ex > 1e-6).sum())
    if len(net.trafo):
        tr = net.trafo[net.trafo.in_service]
        res = net.res_trafo.loc[tr.index]
        s = np.maximum(
            np.hypot(res.p_hv_mw, res.q_hv_mvar), np.hypot(res.p_lv_mw, res.q_lv_mvar)
        )
        ex = np.maximum(s - tr.sn_mva, 0.0)
        over += float(ex.sum())
        n_over += int((ex > 1e-6).sum())
    m["overload_mva"] = over
    m["overloaded"] = n_over
    g = net.gen[net.gen.in_service]
    q = net.res_gen.loc[g.index, "q_mvar"]
    viol = np.maximum(q - g.max_q_mvar, 0.0) + np.maximum(g.min_q_mvar - q, 0.0)
    m["q_violations"] = int((viol > 1e-3).sum())
    m["q_violation_mvar"] = float(viol.sum())
    # units held at a Q limit (PV -> PQ when the limits are enforced)
    span = (g.max_q_mvar - g.min_q_mvar).abs().clip(lower=1.0)
    at_lim = ((q - g.max_q_mvar).abs() < 1e-3 * span) | (
        (q - g.min_q_mvar).abs() < 1e-3 * span
    )
    m["q_limit_hits"] = int((at_lim & (span > 1.0)).sum())
    if pn.banks:
        sh = net.shunt.loc[list(pn.banks.values())]
        sh = sh[sh.in_service.astype(bool)]
        m["capacitors_in_mvar"] = float(-sh.q_mvar[sh.q_mvar < 0].sum())
        m["reactors_in_mvar"] = float(sh.q_mvar[sh.q_mvar > 0].sum())
    ac = float(net.res_line.pl_mw.sum()) if len(net.line) else 0.0
    ac += float(net.res_trafo.pl_mw.sum()) if len(net.trafo) else 0.0
    m["ac_loss"] = ac
    red: list[dict[str, Any]] = []
    pmax = dict(zip(units.unit.astype(int), units.pmax.astype(float), strict=False))
    beyond = 0
    for uid, p in p_set.items():
        row = pn.gen[uid]
        p_ac = float(net.res_gen.at[row, "p_mw"])
        d = p_ac - p
        hi = p_ac > pmax.get(uid, math.inf) + 1e-3
        lo = p_ac < -1e-3
        beyond += int(hi or lo)
        if abs(d) > 1e-6:
            red.append(
                {"unit": uid, "p_set": p, "p_ac": p_ac, "delta": d, "beyond": hi or lo}
            )
    m["redistributed_mw"] = float(sum(r["delta"] for r in red))
    m["units_beyond_limits"] = beyond
    return m, red


def close_opened(net: Any, opened: Sequence[str]) -> None:
    """Put back in service the transformers :func:`open_weak_loops` opened.

    They are opened only so Newton-Raphson converges; the exported network
    (the AC-OPF input) must keep them, or the OPF sees a network without,
    e.g., the 500/220 kV link of a whole hydro basin."""
    if opened:
        net.trafo.loc[net.trafo.name.isin(opened), "in_service"] = True


def open_weak_loops(net: Any, threshold: float) -> list[str]:
    """Open the in-service transformers loaded beyond ``threshold`` % by
    a DC power flow whose two buses stay connected without them; returns
    their names (the caller puts them back in service)."""
    import pandapower as pp  # noqa: PLC0415
    import pandapower.topology as top  # noqa: PLC0415
    from networkx import has_path  # noqa: PLC0415
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    try:
        pp.rundcpp(net)
    except (*_PF_ERRORS, ppException):
        return []
    load = net.res_trafo.loading_percent.fillna(0.0)
    opened: list[str] = []
    for tid in load[load > threshold].sort_values(ascending=False).index:
        net.trafo.at[tid, "in_service"] = False
        g = top.create_nxgraph(net)
        hv, lv = int(net.trafo.at[tid, "hv_bus"]), int(net.trafo.at[tid, "lv_bus"])
        if g.has_node(hv) and g.has_node(lv) and has_path(g, hv, lv):
            opened.append(str(net.trafo.at[tid, "name"]))
        else:
            net.trafo.at[tid, "in_service"] = True
    return opened


def _hold(net: Any, held: list[tuple[int, int]], ids: Any, q: Any, p: Any) -> None:
    """Replace units ``ids`` by static generators at (``p``, ``q``), in one
    vectorised call (one ``create_sgen`` per unit costs ~10 ms on these
    networks: holding a thousand units at every bank-switching round
    was most of the run time)."""
    import pandapower as pp  # noqa: PLC0415

    gids = [int(g) for g in ids]
    if not gids:
        return
    sids = pp.create_sgens(
        net,
        net.gen.loc[gids, "bus"].to_numpy(),
        p_mw=np.asarray(p, dtype=float),
        q_mvar=np.asarray(q, dtype=float),
        name=[f"qheld:{g}" for g in gids],
    )
    net.gen.loc[gids, "in_service"] = False
    held.extend(zip(gids, (int(s) for s in sids), strict=True))


def run_q_limited(
    net: Any,
    kw: dict[str, Any],
    rounds: int = 60,
    min_span: float = 1.0,
    worst: float = 0.5,
) -> list[tuple[int, int]]:
    """Power flow with the units' Q limits enforced: a PV unit past a
    limit is held there (replaced by a static generator at that Q, the
    PV -> PQ switch) and the flow rerun until none is past.

    pandapower's own ``enforce_q_lims`` aborts the process (heap
    corruption in the numba Jacobian, pandapower 3.5) on these networks,
    so the outer loop lives here.  A unit whose Q range is under
    ``min_span`` MVAr is PQ from the start.  Each round holds only the
    units past their limit by at least ``worst`` times the largest
    breach (holding hundreds at once, at light load all at qmin, makes
    Newton-Raphson diverge; the others may come back within limits once
    the worst are held).  Returns the ``(gen, sgen)`` pairs held;
    :func:`_release_q_held` restores the units."""
    import pandapower as pp  # noqa: PLC0415

    held: list[tuple[int, int]] = []
    g = net.gen[net.gen.in_service & ~net.gen.slack.astype(bool)]
    tiny = g.index[(g.max_q_mvar - g.min_q_mvar).abs() < min_span]
    # a unit with (next to) no Q range cannot hold a voltage: PQ from the
    # start (wind / solar sheets without a power factor: Q = 0)
    _hold(
        net,
        held,
        tiny,
        np.clip(0.0, g.loc[tiny, "min_q_mvar"], g.loc[tiny, "max_q_mvar"]),
        g.loc[tiny, "p_mw"],
    )
    for i in range(rounds):
        try:
            pp.runpp(net, **({**kw, "init": "results"} if i else kw))
        except Exception:
            _release_q_held(net, held, ok=False)  # the caller sees no unit held
            raise
        g = net.gen[net.gen.in_service & ~net.gen.slack.astype(bool)]
        q = net.res_gen.loc[g.index, "q_mvar"]
        hi = q > g.max_q_mvar + 1e-3
        lo = q < g.min_q_mvar - 1e-3
        if not (hi | lo).any():
            return held
        over = np.maximum(q - g.max_q_mvar, 0.0) + np.maximum(g.min_q_mvar - q, 0.0)
        ids = g.index[(hi | lo) & (over >= worst * float(over.max()))]
        _hold(
            net,
            held,
            ids,
            np.where(hi[ids], g.loc[ids, "max_q_mvar"], g.loc[ids, "min_q_mvar"]),
            net.res_gen.loc[ids, "p_mw"],
        )
    net.converged = False  # still past a limit after ``rounds``
    return held


def _release_q_held(
    net: Any, held: list[tuple[int, int]], *, ok: bool
) -> list[tuple[int, int]]:
    """Put the units held by :func:`run_q_limited` back in service; on a
    converged flow their results come from the static generators."""
    if not held:
        return held
    gids = [g for g, _ in held]
    sids = [s for _, s in held]
    if ok:
        res = net.res_sgen.loc[sids, ["p_mw", "q_mvar"]].to_numpy()
        net.res_gen.loc[gids, ["p_mw", "q_mvar"]] = res
        buses = net.gen.loc[gids, "bus"].to_numpy()
        net.res_gen.loc[gids, "vm_pu"] = net.res_bus.loc[buses, "vm_pu"].to_numpy()
    net.gen.loc[gids, "in_service"] = True
    net.sgen.drop(index=sids, inplace=True)
    if not net.res_sgen.empty:
        net.res_sgen.drop(
            index=[s for s in sids if s in net.res_sgen.index], inplace=True
        )
    return []


def run(op_dir: Path, net_dir: Path, opts: AcOptions | None = None) -> dict[str, Any]:
    """AC power flow of every (scenario, block); writes the results."""
    import pandapower as pp  # noqa: PLC0415
    from pandapower.auxiliary import ppException  # noqa: PLC0415

    opts = opts or AcOptions()
    extras = json.loads((net_dir / "ac_extras.json").read_text(encoding="utf-8"))
    stages = json.loads((op_dir / "stages.json").read_text(encoding="utf-8"))["files"]
    units = pd.read_parquet(op_dir / "units.parquet")
    inj = pd.read_parquet(op_dir / "injections.parquet")
    blocks = pd.read_parquet(op_dir / "blocks.parquet")
    if opts.blocks:
        keep = set(int(b) for b in opts.blocks)
        blocks = blocks[blocks.block.isin(keep)]
    u_by = dict(tuple(units.groupby(["scenario", "block"])))
    i_by = dict(tuple(inj.groupby(["scenario", "block"]))) if len(inj) else {}
    rows: list[dict[str, Any]] = []
    red_rows: list[dict[str, Any]] = []
    svc_rows: list[dict[str, Any]] = []
    low_rows: list[dict[str, Any]] = []
    cache: dict[str, PPNet] = {}
    for b in blocks.itertuples(index=False):
        fname = stages.get(str(int(b.stage)))
        if fname is None:
            continue
        key = (int(b.scenario), int(b.block))
        ub = u_by.get(key, units.iloc[0:0])
        ib = i_by.get(key, inj.iloc[0:0])
        if fname not in cache:
            planning = json.loads((op_dir / fname).read_text(encoding="utf-8"))
            slack = ub[ub.slack].bus.iloc[0] if len(ub) and ub.slack.any() else None
            pn = to_pandapower(
                planning, extras, int(slack) if slack is not None else None, opts
            )
            # one load per bus that ever has an injection
            for bus in sorted(set(inj["bus"])) if len(inj) else []:
                if int(bus) in pn.bus:
                    pn.load[int(bus)] = pp.create_load(
                        pn.net, pn.bus[int(bus)], p_mw=0.0
                    )
            if opts.open_lines:
                got = open_named(pn.net, opts.open_lines)
                missing = sorted(set(opts.open_lines) - set(got))
                logger.info("acflow: %s opened %s", fname, got)
                if missing:
                    logger.warning("acflow: lines to open not found: %s", missing)
            cache[fname] = pn
        pn = cache[fname]
        p_set = _set_block(pn, ub, ib, opts)
        out_isl = ib[~ib.bus.isin(pn.island)] if len(ib) else ib
        rec: dict[str, Any] = {
            "scenario": int(b.scenario),
            "stage": int(b.stage),
            "block": int(b.block),
            "dc_loss": float(b.dc_loss),
            "outside_island_mw": float(out_isl.p.abs().sum()) if len(out_isl) else 0.0,
        }
        t0 = time.perf_counter()
        kw: dict[str, Any] = {
            "distributed_slack": True,
            "max_iteration": opts.max_iteration,
            "numba": True,
        }
        if opts.tap_mode == "oltc":
            import pandapower.control as ctl  # noqa: PLC0415

            if pn.tap0 is None:
                pn.tap0 = pn.net.trafo.tap_pos.copy()
            # every block starts from the central taps (results do not
            # depend on the order of the blocks)
            pn.net.trafo["tap_pos"] = pn.tap0
            if pn.net.controller.empty and not pn.net.trafo.empty:
                lo, hi = opts.oltc_band
                for tid in pn.net.trafo.index[pn.net.trafo.tap_pos.notna()]:
                    # a band narrower than one step makes the tap hunt
                    step = float(pn.net.trafo.at[tid, "tap_step_percent"]) / 100.0
                    half = max((hi - lo) / 2.0, 0.6 * step)
                    mid = (lo + hi) / 2.0
                    ctl.DiscreteTapControl(
                        pn.net, int(tid), mid - half, mid + half, side="lv"
                    )
            kw["run_control"] = True
        ok = False
        held: list[tuple[int, int]] = []
        opened: list[str] = []
        for attempt, extra in enumerate(_ATTEMPTS + ({"ramp": True},)):
            if attempt == len(_ATTEMPTS):
                opened = (
                    open_weak_loops(pn.net, opts.open_weak_loops)
                    if opts.open_weak_loops > 0
                    else []
                )
                if not opened:
                    break
            try:
                if extra.get("ramp"):
                    ramp_to_full(pn.net, kw)
                    extra = {"init": "results"}
                if pn.banks:
                    rec["bank_switches"] = switch_banks(
                        pn.net,
                        list(pn.banks.values()),
                        {**kw, **extra},
                        opts.bank_band,
                        opts.bank_rounds,
                    )
                if opts.enforce_q_lims:
                    held = run_q_limited(pn.net, {**kw, **extra})
                else:
                    pp.runpp(pn.net, **kw, **extra)
                ok = bool(pn.net.converged)
            except (*_PF_ERRORS, ppException) as e:
                if type(e).__name__ == "ControllerNotConverged" and bool(
                    pn.net.converged
                ):
                    # the power flow converged; some OLTC sits at a limit
                    # or still between two steps: keep its last position
                    rec["oltc_not_settled"] = True
                    ok = True
                else:
                    rec.setdefault("error", f"{type(e).__name__}: {e}"[:300])
            if ok and _low_voltage_solution(pn.net, opts.min_valid_vm):
                # Newton-Raphson can land on the low-voltage solution of
                # a weak radial end (a constant-Q injection at |V| ~ 0)
                rec["error"] = f"low-voltage solution (|V| < {opts.min_valid_vm})"
                ok = False
            if ok:
                rec["attempt"] = attempt
                rec.pop("error", None)
                break
            held = _release_q_held(pn.net, held, ok=False)
        band_net = (
            copy.deepcopy(pn.net)
            if ok
            and (
                (opts.virtual_svc > 0 and opts.svc_mode == "band")
                or (opts.svc_mode == "targets" and opts.svc_targets)
            )
            else None
        )
        _release_q_held(pn.net, held, ok=ok)
        if band_net is not None:
            band = (
                target_svcs(band_net, dict(kw), opts)
                if opts.svc_mode == "targets"
                else band_svcs(band_net, dict(kw), opts)
            )
            rec["band_svc_inj_mvar"] = sum(max(r["q_mvar"], 0.0) for r in band)
            rec["band_svc_abs_mvar"] = sum(min(r["q_mvar"], 0.0) for r in band)
            rec["band_svc_units"] = len(band)
            for r in band:
                svc_rows.append(
                    {
                        "scenario": rec["scenario"],
                        "block": rec["block"],
                        "kind": "target" if opts.svc_mode == "targets" else "band",
                        **r,
                    }
                )
        if not ok and opts.virtual_svc > 0:
            svc, svc_vmin = virtual_svcs(
                pn.net, dict(kw), opts, list(pn.banks.values())
            )
            rec["virtual_svc_mvar"] = sum(r["q_mvar"] for r in svc) if svc else None
            rec["virtual_svc_vmin"] = svc_vmin
            for r in svc:
                svc_rows.append(
                    {
                        "scenario": rec["scenario"],
                        "block": rec["block"],
                        "kind": "collapse",
                        **r,
                    }
                )
        rec["opened"] = "; ".join(opened)
        rec["time_s"] = time.perf_counter() - t0
        rec["converged"] = ok
        if ok:
            m, red = _metrics(pn, p_set, ub)
            rec.update(m)
            if opts.low_vm_report > 0:
                low_rows.extend(
                    {"scenario": rec["scenario"], "block": rec["block"], **r}
                    for r in _low_buses(pn.net, opts)
                )
            for r in red:
                red_rows.append(
                    {"scenario": rec["scenario"], "block": rec["block"], **r}
                )
        rows.append(rec)
        # the next block and the export start from the full network again
        close_opened(pn.net, opened)
        if opts.export_dir is not None:
            opts.export_dir.mkdir(parents=True, exist_ok=True)
            pp.to_json(pn.net, str(opts.export_dir / f"pp_s{key[0]}_b{key[1]}.json"))
    res = pd.DataFrame(rows)
    res.to_parquet(op_dir / "ac_blocks.parquet", index=False)
    pd.DataFrame(red_rows).to_parquet(op_dir / "ac_redispatch.parquet", index=False)
    if opts.low_vm_report > 0:
        pd.DataFrame(
            low_rows, columns=["scenario", "block", "bus", "kv", "vm_pu"]
        ).to_parquet(op_dir / "ac_low_buses.parquet", index=False)
    if opts.virtual_svc > 0 or opts.svc_mode == "targets":
        pd.DataFrame(
            svc_rows,
            columns=[
                "scenario",
                "block",
                "kind",
                "bus",
                "kv",
                "q_mvar",
                "nose_scaling",
                "vm_before",
            ],
        ).to_parquet(op_dir / "ac_virtual_svc.parquet", index=False)
    summ = summarize(res)
    (op_dir / "ac_summary.json").write_text(to_json(summ), encoding="utf-8")
    return summ


def summarize(res: pd.DataFrame, worst: int = 10) -> dict[str, Any]:
    """Horizon summary: counts, worst blocks, time per block."""
    if res.empty:
        return {"blocks": 0}
    conv = res[res.converged]
    out: dict[str, Any] = {
        "blocks": len(res),
        "converged": int(res.converged.sum()),
        "not_converged": int((~res.converged).sum()),
        "time_per_block_s": round(float(res.time_s.mean()), 4),
        "time_total_s": round(float(res.time_s.sum()), 2),
    }
    if "opened" in res:
        out["blocks_with_opened_loops"] = int((res.opened.fillna("") != "").sum())
    if len(conv):
        cols = ["scenario", "stage", "block"]
        out.update(
            {
                "vmin": round(float(conv.vmin.min()), 4),
                "vmax": round(float(conv.vmax.max()), 4),
                "blocks_with_overload": int((conv.overloaded > 0).sum()),
                "blocks_with_q_violation": int((conv.q_violations > 0).sum()),
                "q_limit_hits_mean": round(float(conv.q_limit_hits.mean()), 1)
                if "q_limit_hits" in conv
                else None,
                "ac_loss_mean": round(float(conv.ac_loss.mean()), 3),
                "dc_loss_mean": round(float(conv.dc_loss.mean()), 3),
                "redistributed_mw_mean": round(float(conv.redistributed_mw.mean()), 3),
                "blocks_with_units_beyond_limits": int(
                    (conv.units_beyond_limits > 0).sum()
                ),
                "worst_vmin": conv.nsmallest(worst, "vmin")[cols + ["vmin"]].to_dict(
                    "records"
                ),
                "worst_vmax": conv.nlargest(worst, "vmax")[cols + ["vmax"]].to_dict(
                    "records"
                ),
                "worst_overload": conv.nlargest(worst, "overload_mva")[
                    cols + ["overload_mva", "overloaded"]
                ].to_dict("records"),
            }
        )
    bad = res[~res.converged]
    out["not_converged_blocks"] = (
        bad[["scenario", "stage", "block"]].head(worst).to_dict("records")
    )
    return out
