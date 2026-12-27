# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build a gtopt JSON planning from an extracted PowerFactory network.

A DGS export is one power-flow snapshot, so the planning is a **single
stage / block / scenario** DC OPF (the same layout as ``psse2gtopt``):

* every bus group becomes a ``Bus`` with its nominal ``voltage`` [kV],
  the fixed shunt MVAr (``shunt_q``), coordinates and voltage band;
* lines, transformers (3-winding ones as a star), common impedances,
  series reactors and capacitors become ``Line`` entries in physical
  units (``voltage`` [kV], ``resistance`` / ``reactance`` [ohm],
  ``shunt_q`` = line charging [MVAr]), with ``tap_ratio`` /
  ``phase_shift_deg`` for transformers;
* synchronous machines, static generators, PV systems, external grids
  and SVCs become ``Generator`` entries (``qmin`` / ``qmax`` / ``vset``
  for the AC check);
* loads become ``Demand`` entries (``lmax`` = P, ``qload`` = Q);
  negative loads become fixed zero-cost injections.

PowerFactory carries no economic data in a DGS export: every unit gets
the uniform ``gcost`` (external grids ``xnet_cost``).  ``dispatch =
"fixed"`` pins every unit except the reference machine of each island
to its load-flow dispatch (``pgini``), which reproduces the
PowerFactory operating point (validation runs).

Line resistances are written but the DC OPF is lossless unless
``line_losses_mode`` is given; gtopt's AC check (``ac_check``) uses
them in its Newton power flow.
"""

from __future__ import annotations

import logging
import math
import re
from collections import Counter
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.system_builder import demand, element, generator
from gtopt_shared.time_grid import TimeGrid

from .network import Branch, Network, Unit

logger = logging.getLogger(__name__)

#: Single-snapshot block duration [h].
_BLOCK_HOURS = 1


@dataclass
class WriterOptions:  # pylint: disable=too-many-instance-attributes
    """Economic and modelling knobs of the planning."""

    name: str = "pf_case"
    gcost: float = 10.0
    xnet_cost: float | None = None
    demand_fail_cost: float | None = None
    scale_objective: float = 1000.0
    single_bus: bool = False
    dispatch: str = "opf"  # opf | fixed
    line_losses_mode: str | None = None
    ac_check: str | None = None
    #: ``False`` writes ``ac_check_q_limits: false`` (no PV->PQ switching,
    #: as a PowerFactory load flow without reactive limits); ``None``
    #: keeps gtopt's default.
    ac_q_limits: bool | None = None
    #: a unit that holds no voltage (PQ) keeps its load-flow reactive
    #: output ``q0`` (``qmin = qmax = q0``: the AC check's PQ unit takes Q
    #: = 0 clamped to its range); ``False`` writes its capability range
    #: instead (Q = 0 when the range holds it, the behaviour before)
    pq_fixed_q: bool = True
    #: MW limit of a line = ``rating_pf`` x its MVA rating (``tmax``);
    #: the MVA rating itself is ``smax``.
    rating_pf: float = 1.0
    #: force ``model_options.line_impedance_units = "ohm_kv"`` (the
    #: lines' convention, for gtopt's coherence checks).  A multi-bus
    #: planning already declares it whenever every line carries a
    #: voltage (:func:`line_impedance_units`); the flag only forces it.
    declare_impedance_units: bool = False
    #: ``id(Bus | Branch)`` -> repair text for the element's
    #: ``description`` (:meth:`pf2gtopt.repairs.RepairResult.descriptions`).
    repair_notes: dict[int, str] = field(default_factory=dict)


@dataclass
class UidMaps:
    """PowerFactory -> gtopt uid maps (for the side-car and the reports)."""

    bus: dict[str, int] = field(default_factory=dict)
    line: dict[tuple[str, str], list[int]] = field(default_factory=dict)
    generator: dict[tuple[str, str], int] = field(default_factory=dict)
    demand: dict[tuple[str, str], int] = field(default_factory=dict)
    names: dict[tuple[str, int], str] = field(default_factory=dict)


def _r(value: float, digits: int = 9) -> float:
    """Round to ``digits`` significant digits."""
    if value == 0.0 or not math.isfinite(value):
        return 0.0
    return float(f"{value:.{digits}g}")


def _unique(names: Counter[str], name: str) -> str:
    """``name`` or ``name#k`` so names stay unique within an array."""
    names[name] += 1
    return name if names[name] == 1 else f"{name}#{names[name]}"


def build_options(
    opt: WriterOptions, line_impedance_units: str | None = None
) -> dict[str, Any]:
    """Top-level ``options`` (DC OPF; demand_fail_cost unset = gtopt default).

    ``line_impedance_units`` declares the line convention
    (``model_options.line_impedance_units``); ``None`` leaves it unset.
    """
    model: dict[str, Any] = {
        "use_single_bus": opt.single_bus,
        "use_kirchhoff": not opt.single_bus,
        "scale_objective": opt.scale_objective,
        "line_losses_mode": opt.line_losses_mode or "none",
    }
    if line_impedance_units is not None:
        model["line_impedance_units"] = line_impedance_units
    if opt.demand_fail_cost is not None:
        model["demand_fail_cost"] = opt.demand_fail_cost
    if opt.declare_impedance_units and not opt.single_bus:
        model["line_impedance_units"] = "ohm_kv"
    if opt.ac_check:
        model["ac_check"] = opt.ac_check
        if opt.ac_q_limits is not None:
            model["ac_check_q_limits"] = opt.ac_q_limits
    return {
        "annual_discount_rate": 0.0,
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": model,
    }


def _bus_items(
    net: Network, maps: UidMaps, notes: dict[int, str] | None = None
) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    names: Counter[str] = Counter()
    for uid, bus in enumerate(net.buses.values(), start=1):
        bus.uid = uid
        maps.bus[bus.key] = uid
        desc = " | ".join(
            p
            for p in (
                f"substation={bus.substation}" if bus.substation else "",
                f"zone={bus.zone}" if bus.zone else "",
                f"area={bus.area}" if bus.area else "",
                f"grid={bus.grid}" if bus.grid else "",
                "3-winding star point" if bus.synthetic else "",
                "de-energised" if not bus.energized else "",
                (notes or {}).get(id(bus), ""),
            )
            if p
        )
        item = element(
            "bus_array",
            uid,
            _unique(names, bus.name),
            voltage=_r(bus.kv, 6) if bus.kv > 0 else None,
            shunt_q=_r(bus.shunt_q, 6) if abs(bus.shunt_q) > 1e-9 else None,
            vmin_pu=bus.vmin_pu,
            vmax_pu=bus.vmax_pu,
            lat=bus.lat,
            lon=bus.lon,
            reference_theta=0.0 if bus.reference else None,
            type="slack" if bus.reference else None,
            description=desc or None,
        )
        maps.names[("bus", uid)] = item["name"]
        out.append(item)
    return out


#: Branch kinds whose two ends are one physical voltage level (no
#: winding): a kV difference between their end buses is a label quirk.
_SAME_LEVEL_KINDS = frozenset({"line", "series_reactor", "series_capacitor"})


def kv_bridge(kind: str, kv_a: float, kv_b: float) -> tuple[float, float] | None:
    """``(voltage, tap_ratio)`` of a line whose end buses differ in kV.

    PowerFactory solves in kV, so a 110 kV line ending on a terminal
    labelled 100 kV (CEN: Est 35, Emelda, Tutuvén) carries no flow at
    equal physical voltages.  gtopt's per unit is per bus kV: written as
    is, the two ends sit 10 % apart at 1 p.u. and the AC check sees
    hundreds of MVAr of circulation.  An off-nominal ratio at the from
    side, ``t = kv_b / kv_a`` (gtopt / MATPOWER: ``V_from / t`` meets the
    series branch), with the impedance on the to-side base
    (``voltage = kv_b``), keeps the physics.  ``None``: nothing to do.
    """
    if kind not in _SAME_LEVEL_KINDS or kv_a <= 0.0 or kv_b <= 0.0:
        return None
    if abs(kv_a - kv_b) <= 1e-6 * max(kv_a, kv_b):
        return None
    return kv_b, kv_b / kv_a


def resolve_line_kv(net: Network) -> list[str]:
    """Give every branch without a kV the nominal kV of its terminal buses.

    A branch keeps its own ``kv`` when it has one.  Otherwise it takes the
    kV of its from-bus (the to-bus when the from-bus has none); when both
    buses carry a kV and they differ, the branch joins two voltage levels
    and is a transformer exported as a line, which is an error.  A branch
    with no kV of its own and none on its buses is an error too: pf2gtopt
    writes ohm with kV and cannot leave ``voltage`` out (that would mean
    per unit).  The kV is stored on the branch, so the planning, the
    repairs and the stability case read one value.  One warning lists the
    branches that took the bus kV; returns their names.  Idempotent.
    """
    fallback: list[str] = []
    for br in net.branches:
        if br.kv > 0.0:
            continue
        label = br.name or f"{br.pf_class}_{br.pf_id}"
        bus_a, bus_b = net.buses.get(br.bus_a), net.buses.get(br.bus_b)
        kv_a = bus_a.kv if bus_a is not None else 0.0
        kv_b = bus_b.kv if bus_b is not None else 0.0
        if kv_a > 0.0 and kv_b > 0.0 and abs(kv_a - kv_b) > 1e-6 * max(kv_a, kv_b):
            raise ValueError(
                f"line '{label}' has no kV of its own and joins buses of "
                f"{kv_a:g} kV and {kv_b:g} kV: a misclassified transformer "
                "(export it as a transformer, or give the line its kV)"
            )
        kv = kv_a if kv_a > 0.0 else kv_b
        if kv <= 0.0:
            raise ValueError(
                f"line '{label}' without a voltage level: neither the line nor "
                "its terminal buses carry a kV; pf2gtopt writes ohm with kV and "
                "cannot leave 'voltage' out (that would mean per unit)"
            )
        br.kv = kv
        fallback.append(label)
    if fallback:
        logger.warning(
            "%d line(s) without a kV of their own take the nominal kV of "
            "their terminal bus: %s",
            len(fallback),
            ", ".join(fallback),
        )
    return fallback


def _line_item(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    uid: int,
    name: str,
    br: Branch,
    maps: UidMaps,
    opt: WriterOptions,
    ratings: bool = True,
    bridge: tuple[float, float] | None = None,
) -> dict[str, Any]:
    """One line in ohm with its kV (the planning's impedance convention).

    The MVA rating is ``smax``; ``tmax`` [MW] = ``rating_pf`` x it.
    ``br.kv`` is set (:func:`resolve_line_kv` runs first).
    ``bridge`` (:func:`kv_bridge`) rewrites the kV and the tap of a line
    whose end buses carry different kV labels.
    """
    rate = br.rate_mva if ratings else None
    smax = _r(rate, 6) if rate else None
    tmax = _r(rate * opt.rating_pf, 6) if rate else None
    kv, tap = br.kv, br.tap_ratio
    if bridge is not None:
        kv, tap = bridge[0], tap * bridge[1]
    return element(
        "line_array",
        uid,
        name,
        type=br.kind,
        bus_a=maps.bus[br.bus_a],
        bus_b=maps.bus[br.bus_b],
        voltage=_r(kv, 6),
        resistance=_r(br.r_ohm),
        reactance=_r(br.x_ohm),
        shunt_q=_r(br.charging_mvar, 6) if br.charging_mvar > 1e-9 else None,
        tmax_ab=tmax,
        tmax_ba=tmax,
        smax=smax,
        tap_ratio=_r(tap) if abs(tap - 1.0) > 1e-9 else None,
        phase_shift_deg=_r(br.phase_shift_deg)
        if abs(br.phase_shift_deg) > 1e-9
        else None,
        description=opt.repair_notes.get(id(br)),
    )


def _line_items(
    net: Network, maps: UidMaps, opt: WriterOptions, ratings: bool = True
) -> list[dict[str, Any]]:
    """Lines; ``ratings=False`` omits ``tmax`` / ``smax`` (fixed dispatch)."""
    out: list[dict[str, Any]] = []
    names: Counter[str] = Counter()
    bridged: list[str] = []
    resolve_line_kv(net)
    for uid, br in enumerate(net.branches, start=1):
        br.uid = uid
        bridge = kv_bridge(br.kind, net.buses[br.bus_a].kv, net.buses[br.bus_b].kv)
        item = _line_item(
            uid,
            _unique(names, br.name or f"{br.pf_class}_{uid}"),
            br,
            maps,
            opt,
            ratings,
            bridge,
        )
        if bridge is not None:
            bridged.append(
                f"{item['name']} ({net.buses[br.bus_a].kv:g}/"
                f"{net.buses[br.bus_b].kv:g} kV)"
            )
        maps.line.setdefault((br.pf_class, br.pf_id), []).append(uid)
        maps.names[("line", uid)] = item["name"]
        out.append(item)
    if bridged:
        logger.warning(
            "%d line(s) join buses of different kV; written with the kV "
            "ratio as tap_ratio (first: %s)",
            len(bridged),
            "; ".join(bridged[:3]),
        )
    return out


def line_impedance_units(lines: list[dict[str, Any]]) -> str | None:
    """``"ohm_kv"`` when every line carries a ``voltage`` > 0 kV, else ``None``.

    Every branch is written in ohm at its ``kv``, low-voltage collector
    cables (0.27-0.9 kV) included.  Declaring the convention keeps gtopt
    from reading those as per-unit lines (its voltage heuristic takes
    V <= 2 as per unit) and validates every line against it.  A line
    without a voltage (a bus of unknown kV) leaves it undeclared.
    """
    if not lines:
        return None
    missing = [ln["name"] for ln in lines if not ln.get("voltage", 0.0) > 0.0]
    if missing:
        logger.warning(
            "%d line(s) without a voltage > 0 kV (first: '%s'): "
            "line_impedance_units left undeclared",
            len(missing),
            missing[0],
        )
        return None
    return "ohm_kv"


#: a branch whose load-flow flow exceeds this many times its rating is
#: reported (data to report, not to fix: the export keeps the rating)
OVERLOAD_FACTOR = 1.5


@dataclass(frozen=True)
class RadialFlow:
    """Active flow [MW] of a radial branch at the load-flow point."""

    branch: str
    flow_mw: float
    rate_mva: float


def radial_overloads(net: Network, factor: float = OVERLOAD_FACTOR) -> list[RadialFlow]:
    """Radial branches whose load-flow |P| exceeds ``factor`` x rating.

    The DGS carries no load-flow results, but the flow of a radial branch
    (a bus reached by that branch only, peeled leaf by leaf) is the
    balance of what lies behind it: unit ``p0`` minus load ``p``, losses
    neglected.  |P| alone is a lower bound of the apparent flow [MVA], so
    a reported branch is over ``factor`` x ``rate_mva`` whatever its Q.
    Meshed branches (and parallel ones) are not checked.  Sorted by the
    overload ratio, largest first.
    """
    inj: dict[str, float] = dict.fromkeys(net.buses, 0.0)
    for unit in net.units:
        if unit.bus in inj:
            inj[unit.bus] += unit.p0
    for load in net.loads:
        if load.bus in inj:
            inj[load.bus] -= load.p
    incident: dict[str, list[int]] = {key: [] for key in net.buses}
    for k, br in enumerate(net.branches):
        if br.bus_a in incident and br.bus_b in incident and br.bus_a != br.bus_b:
            incident[br.bus_a].append(k)
            incident[br.bus_b].append(k)
    gone = [False] * len(net.branches)
    leaves = [key for key, ks in incident.items() if len(ks) == 1]
    found: list[RadialFlow] = []
    while leaves:
        leaf = leaves.pop()
        live = [k for k in incident[leaf] if not gone[k]]
        if len(live) != 1:
            continue
        k = live[0]
        gone[k] = True
        br = net.branches[k]
        other = br.bus_b if br.bus_a == leaf else br.bus_a
        flow = inj[leaf]  # what the leaf side sends through the branch
        inj[other] += flow
        if br.rate_mva and br.rate_mva > 0.0 and abs(flow) > factor * br.rate_mva:
            found.append(RadialFlow(br.name, flow, br.rate_mva))
        if sum(1 for j in incident[other] if not gone[j]) == 1:
            leaves.append(other)
    found.sort(key=lambda f: abs(f.flow_mw) / f.rate_mva, reverse=True)
    if found:
        top = found[0]
        logger.warning(
            "%d radial branch(es) carry more than %.1f x their rating at "
            "the load-flow operating point (unit p0 - load, losses "
            "neglected; first: '%s' %.1f MW through %.1f MVA); the ratings "
            "are exported as given",
            len(found),
            factor,
            top.branch,
            abs(top.flow_mw),
            top.rate_mva,
        )
    return found


_NAME_MVA = re.compile(r"(\d+(?:[.,]\d+)?)\s*MVA", re.IGNORECASE)


@dataclass(frozen=True)
class NameRating:
    """A transformer whose rating disagrees with the MVA in its name."""

    transformer: str
    name_mva: float
    rate_mva: float


def name_rating_mismatches(
    net: Network, factor: float = OVERLOAD_FACTOR
) -> list[NameRating]:
    """Transformers rated more than ``factor`` x off the MVA in their name.

    A PowerFactory transformer name usually carries its nameplate
    (``TR ... 5.5MVA``); its type's winding rating (x parallel units) is
    what the export writes as ``tmax``.  The largest leg of a 3-winding
    unit is compared.  Data to report: the type rating is exported as
    given.  Sorted by the mismatch, largest first.
    """
    rated: dict[str, tuple[str, float]] = {}
    for br in net.branches:
        if br.kind != "transformer" or not br.rate_mva:
            continue
        name = br.name.removesuffix("_hv").removesuffix("_mv").removesuffix("_lv")
        _, best = rated.get(br.pf_id, (name, 0.0))
        rated[br.pf_id] = (name, max(best, br.rate_mva))
    found: list[NameRating] = []
    for name, rate in rated.values():
        match = _NAME_MVA.search(name)
        if match is None:
            continue
        mva = float(match.group(1).replace(",", "."))
        if mva > 0.0 and max(rate / mva, mva / rate) > factor:
            found.append(NameRating(name, mva, rate))
    found.sort(
        key=lambda f: max(f.rate_mva / f.name_mva, f.name_mva / f.rate_mva),
        reverse=True,
    )
    if found:
        top = found[0]
        logger.warning(
            "%d transformer(s) rated more than %.1f x off the MVA in their "
            "name (first: '%s' %.2f MVA in the name, %.2f MVA rated); the "
            "type ratings are exported as given",
            len(found),
            factor,
            top.transformer,
            top.name_mva,
            top.rate_mva,
        )
    return found


def slack_range(net: Network) -> float:
    """Bound [MW] of the reference units in ``fixed`` dispatch.

    The DC solve is lossless, so the reference machine of each island
    must absorb the load-flow losses (and any imbalance of the exported
    operating point) in either direction.  gtopt clamps a negative
    ``pmin`` to 0, so the range is ``[0, S]`` with ``S = Σ|p0| + Σ|load|``
    (never binding) plus an ``absorb_<unit>`` demand of ``lmax = S`` and
    ``sink_price = 0`` at the reference bus for the surplus direction.  Both
    sit on the slack bus, whose net injection the AC check recomputes.
    """
    return sum(abs(u.p0) for u in net.units) + sum(abs(ld.p) for ld in net.loads) + 1.0


def _unit_bounds(unit: Unit, opt: WriterOptions, slack: float) -> tuple[float, float]:
    """``(pmin, pmax)`` of a unit under the dispatch mode."""
    if opt.dispatch != "fixed" or unit.kind == "svc":
        return unit.pmin, unit.pmax
    if unit.reference:
        return 0.0, slack
    p = max(unit.p0, 0.0)
    return p, p


def _generator_items(
    net: Network, opt: WriterOptions, maps: UidMaps
) -> tuple[list[dict[str, Any]], list[tuple[Unit, float]]]:
    """Generators; returns also the units whose fixed dispatch is negative."""
    out: list[dict[str, Any]] = []
    names: Counter[str] = Counter()
    negative: list[tuple[Unit, float]] = []
    xcost = opt.gcost if opt.xnet_cost is None else opt.xnet_cost
    slack = slack_range(net)
    fixed_q: list[float] = []
    for uid, unit in enumerate(net.units, start=1):
        unit.uid = uid
        pmin, pmax = _unit_bounds(unit, opt, slack)
        qmin, qmax = unit.qmin, unit.qmax
        if opt.pq_fixed_q and unit.vset is None and abs(unit.q0) > 1e-9:
            qmin = qmax = unit.q0
            fixed_q.append(unit.q0)
        if opt.dispatch == "fixed" and not unit.reference and unit.p0 < 0.0:
            negative.append((unit, -unit.p0))
        item = generator(
            uid,
            _unique(names, unit.name or f"{unit.pf_class}_{uid}"),
            maps.bus[unit.bus],
            type=unit.tech or unit.kind,
            pmin=_r(pmin, 9),
            pmax=_r(pmax, 9),
            capacity=_r(max(pmax, 0.0), 9),
            gcost=xcost if unit.kind == "xnet" else opt.gcost,
            qmin=_r(qmin, 9) if qmin is not None else None,
            qmax=_r(qmax, 9) if qmax is not None else None,
            vset=_r(unit.vset, 9) if unit.vset is not None else None,
            description=unit.category or None,
        )
        maps.generator[(unit.pf_class, unit.pf_id)] = uid
        maps.names[("generator", uid)] = item["name"]
        out.append(item)
    if fixed_q:
        logger.info(
            "%d PQ unit(s) at their load-flow Q (qmin = qmax = q0): "
            "net %.1f MVAr, sum |q0| %.1f MVAr",
            len(fixed_q),
            sum(fixed_q),
            sum(abs(q) for q in fixed_q),
        )
    return out, negative


def _demand_items(
    net: Network,
    maps: UidMaps,
    negative_units: list[tuple[Unit, float]],
    first_gen_uid: int,
    fixed: bool = False,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """Demands, plus zero-cost injections for negative loads.

    A negative load is embedded generation: in the OPF it may be
    curtailed (``pmin`` 0, ``pmax`` = injection), so a rating that the
    PowerFactory operating point already overloads cannot make the case
    infeasible; ``fixed`` pins it at the load-flow value.
    """
    demands: list[dict[str, Any]] = []
    injections: list[dict[str, Any]] = []
    names: Counter[str] = Counter()
    gen_uid = first_gen_uid
    for load in net.loads:
        if load.p >= 0.0:
            uid = len(demands) + 1
            load.uid = uid
            demands.append(
                demand(
                    uid,
                    _unique(names, load.name or f"load_{uid}"),
                    maps.bus[load.bus],
                    lmax=[[_r(load.p, 9)]],
                    qload=_r(load.q, 9) if abs(load.q) > 1e-9 else None,
                )
            )
            maps.demand[(load.pf_class, load.pf_id)] = uid
            maps.names[("demand", uid)] = demands[-1]["name"]
            continue
        injections.append(
            generator(
                gen_uid,
                f"inj_{load.name or gen_uid}",
                maps.bus[load.bus],
                type="injection",
                pmin=_r(-load.p, 9) if fixed else 0.0,
                pmax=_r(-load.p, 9),
                capacity=_r(-load.p, 9),
                gcost=0.0,
            )
        )
        maps.generator[(load.pf_class, load.pf_id)] = gen_uid
        maps.names[("generator", gen_uid)] = injections[-1]["name"]
        gen_uid += 1
    for unit, p in negative_units:
        uid = len(demands) + 1
        demands.append(
            demand(
                uid,
                _unique(names, f"chg_{unit.name}"),
                maps.bus[unit.bus],
                lmax=[[_r(p, 9)]],
                lmin=[[_r(p, 9)]],
            )
        )
    return demands, injections


def apply_machine_hs(
    planning: dict[str, Any], machine_hs: dict[int, tuple[float, float]]
) -> int:
    """Stamp ``inertia_constant`` / ``rated_power`` on the generators.

    ``machine_hs`` maps a gtopt generator uid to the effective (H [s],
    S [MVA]) the dynamics resolved (DGS ``TypSym`` tag/h + machine-data
    overlay): the same values the side-car machine records carry, now
    also the unit's source of truth on the planning side (an
    ``InertiaProvision`` inherits them).  Returns the stamped count.
    """
    if not machine_hs:
        return 0
    stamped = 0
    for rec in planning.get("system", {}).get("generator_array") or []:
        hs = machine_hs.get(int(rec.get("uid") or 0))
        if hs is None:
            continue
        h, s = hs
        rec["inertia_constant"] = h
        rec["rated_power"] = s
        stamped += 1
    return stamped


def build_planning(net: Network, opt: WriterOptions) -> tuple[dict[str, Any], UidMaps]:
    """Assemble the planning dict and the uid maps."""
    maps = UidMaps()
    buses = _bus_items(net, maps, opt.repair_notes)
    gens, negative = _generator_items(net, opt, maps)
    demands, injections = _demand_items(
        net, maps, negative, len(gens) + 1, fixed=opt.dispatch == "fixed"
    )
    gens.extend(injections)
    if opt.dispatch == "fixed":
        slack = slack_range(net)
        for unit in net.units:
            if unit.reference:
                demands.append(
                    demand(
                        len(demands) + 1,
                        f"absorb_{unit.name}",
                        maps.bus[unit.bus],
                        lmax=[[_r(slack, 9)]],
                        sink_price=0.0,
                        description="fixed dispatch: surplus absorber at the reference bus",
                    )
                )
    system: dict[str, Any] = {
        "name": opt.name,
        "bus_array": buses,
        "generator_array": gens,
        "demand_array": demands,
    }
    if not opt.single_bus:
        system["line_array"] = _line_items(
            net, maps, opt, ratings=opt.dispatch != "fixed"
        )
    radial_overloads(net)
    name_rating_mismatches(net)
    units = line_impedance_units(system.get("line_array", []))
    logger.info(
        "built planning '%s': %d buses, %d lines, %d generators, %d demands "
        "(dispatch=%s)",
        opt.name,
        len(buses),
        len(system.get("line_array", [])),
        len(gens),
        len(demands),
        opt.dispatch,
    )
    planning = {
        "options": build_options(opt, units),
        "simulation": TimeGrid(1, block_hours=_BLOCK_HOURS).simulation(),
        "system": system,
    }
    return planning, maps
