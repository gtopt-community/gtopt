# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro-network hygiene checks (``gtopt-net hydro-check``).

The hydro counterpart of the electrical hygiene of ``gtopt-net``: each
check reads the water graph (:mod:`gtopt_shared.hydro_graph`) and reports
what makes the water value 0 or negative without a physical reason, or
water circulate, appear or vanish at no cost.  All checks are cheap (one
pass over the graph, plus one small table read per scheduled field) and
on by default; ``--skip`` turns a check off.

``cycles``
    strongly connected sets of junctions.  ``energy``: the cycle crosses
    a generating turbine and loses no water, so water can be turbined
    again and again (free energy, bounded only by capacities); ``free``:
    zero-cost circulation (degenerate, and a free dump when an arc is
    lossy); ``costed``: circulation has a cost (harmless).
``free_exits``
    columns that take water out of the system at zero cost.  ``dump``
    (warning): reachable from a reservoir through free, non-generating
    columns, i.e. the reservoir can be emptied for free, bypassing the
    spill O&M cost; ``ror`` (info): a free spill of a run-of-river
    junction that no reservoir can reach for free.
``reservoir_spill``
    reservoirs without any spill route (storage drain, junction drain,
    spill waterway or an unbounded non-generating outlet): with
    ``efin_cost`` unset this is a warning (a full reservoir must
    generate, the water value turns negative), with ``efin_cost`` an
    info.  A reservoir whose ``no_spill_reason`` is set has no spill
    route on purpose (e.g. Lago Laja, a natural lake that cannot fill):
    info ``no_spill_by_design`` carrying the reason, never a warning.
``dangling``
    references to missing junctions (error), dead-end junctions (water
    arrives, nothing leaves: warning), turbines whose discharge reaches
    neither an exit nor a reservoir (warning), dry junctions (no water
    can arrive, info) and isolated junctions (info).
``direction``
    waterways whose ``fmin`` is negative, i.e. that may flow backwards.
    Physically one-way waterways (spill, generation, filtration,
    extraction roles, waterways with a turbine, outflows to the sea) are
    warnings; plain canals are info.
``fmin_spill``
    flow floors (waterway ``fmin`` > 0, flow-right ``fmin`` > 0) that a
    reservoir upstream can meet through its spill while it is below its
    crest (``spill_mode = free``): a fictitious spill.  The reach stops
    at reservoirs.
``ror_chains``
    informational: run-of-river series (a junction fed by one turbine
    whose water goes on to the next turbine) that ``hydro-reduce`` can
    collapse exactly, and the series it cannot (intermediate spill /
    inflow), with the turbine MW.
"""

from __future__ import annotations

import logging
from collections import Counter, deque
from dataclasses import dataclass, field
from typing import Any, Iterable

import networkx as nx

from gtopt_shared.hydro_graph import Arc, HydroGraph

logger = logging.getLogger(__name__)

CHECKS = (
    "cycles",
    "free_exits",
    "reservoir_spill",
    "dangling",
    "direction",
    "fmin_spill",
    "ror_chains",
)
SEVERITIES = ("error", "warning", "info")
#: Cycles longer than this are listed by their junction set only.
MAX_CYCLE_LISTING = 12


@dataclass(frozen=True)
class HydroFinding:
    """One finding of a hydro check."""

    check: str
    severity: str
    kind: str
    element: str
    message: str
    data: dict[str, Any] = field(default_factory=dict)

    def as_dict(self) -> dict[str, Any]:
        return {
            "check": self.check,
            "severity": self.severity,
            "kind": self.kind,
            "element": self.element,
            "message": self.message,
            **({"data": self.data} if self.data else {}),
        }


@dataclass
class HydroReport:
    """All findings of one ``hydro-check`` run."""

    findings: list[HydroFinding]
    checks: tuple[str, ...]

    def counts(self) -> dict[str, dict[str, int]]:
        """``{check: {kind: n}}``."""
        out: dict[str, dict[str, int]] = {c: {} for c in self.checks}
        for f in self.findings:
            out[f.check][f.kind] = out[f.check].get(f.kind, 0) + 1
        return out

    def severity_counts(self) -> dict[str, int]:
        cnt = Counter(f.severity for f in self.findings)
        return {s: cnt.get(s, 0) for s in SEVERITIES}

    def as_dict(self) -> dict[str, Any]:
        return {
            "checks": list(self.checks),
            "severity": self.severity_counts(),
            "counts": self.counts(),
            "findings": [f.as_dict() for f in self.findings],
        }


def _gen_mw(graph: HydroGraph, turbine: str) -> float:
    gen = graph.generators.get(str(graph.turbines.get(turbine, {}).get("generator")))
    if gen is None:
        return 0.0
    for key in ("pmax", "capacity"):
        value = gen.get(key)
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            return float(value)
    return 0.0


# ---------------------------------------------------------------------------
# cycles
# ---------------------------------------------------------------------------


def check_cycles(graph: HydroGraph) -> list[HydroFinding]:
    """Strongly connected junction sets (``energy`` / ``free`` / ``costed``)."""
    g: nx.MultiDiGraph = nx.MultiDiGraph()
    for arc in graph.arcs:
        if arc.dst is not None and not arc.closed:
            g.add_edge(arc.src, arc.dst, arc=arc)
    out: list[HydroFinding] = []
    for comp in nx.strongly_connected_components(g):
        members = sorted(comp)
        inner = [d["arc"] for u, v, d in g.edges(data=True) if u in comp and v in comp]
        if len(members) == 1 and not any(a.src == a.dst for a in inner):
            continue
        generating = [a.name for a in inner if a.generates]
        lossy = [a.name for a in inner if a.lossfactor > 0.0]
        costed = [a.name for a in inner if a.cost > 0.0]
        if generating and not lossy:
            kind, sev = "energy", "warning"
            why = (
                f"water can be turbined again and again through "
                f"{', '.join(generating)} (free energy, bounded only by "
                "capacities)"
            )
        elif not costed:
            kind, sev = "free", "warning" if lossy else "info"
            why = "zero-cost circulation" + (
                f"; lossy arcs {', '.join(lossy)} make it a free dump" if lossy else ""
            )
        else:
            kind, sev = "costed", "info"
            why = f"circulation is priced ({', '.join(costed)})"
        listing = (
            members
            if len(members) <= MAX_CYCLE_LISTING
            else members[:MAX_CYCLE_LISTING]
        )
        out.append(
            HydroFinding(
                check="cycles",
                severity=sev,
                kind=kind,
                element="->".join(listing),
                message=f"hydro cycle of {len(members)} junction(s): {why}",
                data={
                    "junctions": members,
                    "arcs": sorted(a.label for a in inner),
                    "generating": generating,
                },
            )
        )
    return out


# ---------------------------------------------------------------------------
# free exits
# ---------------------------------------------------------------------------


def _free_reach(graph: HydroGraph, start: str) -> set[str]:
    """Junctions reachable from @p start through free, non-generating,
    lossless columns (the reservoir's water can get there for free)."""
    seen = {start}
    queue = deque([start])
    while queue:
        node = queue.popleft()
        for arc in graph.out_arcs(node):
            if arc.dst is None or not arc.free or arc.dst in seen:
                continue
            if arc.dst != start and graph.junctions[arc.dst].reservoir is not None:
                continue
            seen.add(arc.dst)
            queue.append(arc.dst)
    return seen


def check_free_exits(graph: HydroGraph) -> list[HydroFinding]:
    """Zero-cost columns out of the system (``dump`` / ``ror``)."""
    dump_from: dict[str, list[str]] = {}
    for rname, rsv in graph.reservoirs.items():
        jun = _junction_of(graph, rsv)
        if jun is None:
            continue
        for node in _free_reach(graph, jun):
            dump_from.setdefault(node, []).append(rname)
    out: list[HydroFinding] = []
    for arc in graph.arcs:
        if arc.dst is not None or arc.closed or not arc.free:
            continue
        if arc.kind == "flow_right":
            continue  # a bounded withdrawal (irrigation), priced by fcost
        owners = sorted(dump_from.get(arc.src, []))
        if owners:
            out.append(
                HydroFinding(
                    check="free_exits",
                    severity="warning",
                    kind="dump",
                    element=arc.label,
                    message=(
                        f"zero-cost exit at {arc.src}: reservoir(s) "
                        f"{', '.join(owners)} can dump water here for free "
                        "(bypasses the spill O&M cost)"
                    ),
                    data={"junction": arc.src, "reservoirs": owners},
                )
            )
        else:
            out.append(
                HydroFinding(
                    check="free_exits",
                    severity="info",
                    kind="ror",
                    element=arc.label,
                    message=(
                        f"zero-cost exit at run-of-river junction {arc.src} "
                        "(no reservoir reaches it for free)"
                    ),
                    data={"junction": arc.src},
                )
            )
    return out


def _junction_of(graph: HydroGraph, rsv: dict[str, Any]) -> str | None:
    for name, info in graph.junctions.items():
        if info.reservoir is not None and graph.reservoirs.get(info.reservoir) is rsv:
            return name
    return None


# ---------------------------------------------------------------------------
# reservoir spill
# ---------------------------------------------------------------------------


def _no_spill_reason(rsv: dict[str, Any]) -> str | None:
    """``Reservoir.no_spill_reason`` when set and not blank, else None."""
    reason = rsv.get("no_spill_reason")
    if isinstance(reason, str) and reason.strip():
        return reason.strip()
    return None


def check_reservoir_spill(graph: HydroGraph) -> list[HydroFinding]:
    """Reservoirs without any spill route."""
    out: list[HydroFinding] = []
    for name, info in graph.junctions.items():
        rname = info.reservoir
        if rname is None:
            continue
        rsv = graph.reservoirs[rname]
        routes = [
            a
            for a in graph.out_arcs(name)
            if a.spill
            or (
                not a.generates
                and not a.forced
                and a.fmax_max is None
                and a.kind in ("waterway", "drain", "storage_drain", "bypass")
            )
        ]
        if routes:
            continue
        reason = _no_spill_reason(rsv)
        if reason is not None:
            out.append(
                HydroFinding(
                    check="reservoir_spill",
                    severity="info",
                    kind="no_spill_by_design",
                    element=f"Reservoir:{rname}",
                    message=(
                        f"reservoir {rname} has no spill route by design: {reason}"
                    ),
                    data={"junction": name, "no_spill_reason": reason},
                )
            )
            continue
        efin_cost = rsv.get("efin_cost")
        has_efin_cost = isinstance(efin_cost, (int, float)) and efin_cost > 0
        out.append(
            HydroFinding(
                check="reservoir_spill",
                severity="info" if has_efin_cost else "warning",
                kind="no_spill_efin_cost" if has_efin_cost else "no_spill",
                element=f"Reservoir:{rname}",
                message=(
                    f"reservoir {rname} has no spill route"
                    + (
                        " (efin_cost set: the end target is soft)"
                        if has_efin_cost
                        else " and no efin_cost: a full reservoir must turbine, "
                        "the water value can turn negative"
                    )
                ),
                data={"junction": name},
            )
        )
    return out


# ---------------------------------------------------------------------------
# dangling
# ---------------------------------------------------------------------------


def _reaches_outlet(graph: HydroGraph, start: str | None) -> bool:
    """True when water at @p start can leave the system or be stored."""
    if start is None:
        return True
    seen = {start}
    queue = deque([start])
    while queue:
        node = queue.popleft()
        if graph.junctions[node].reservoir is not None:
            return True
        for arc in graph.out_arcs(node):
            if arc.dst is None:
                return True
            if arc.dst not in seen:
                seen.add(arc.dst)
                queue.append(arc.dst)
    return False


def check_dangling(graph: HydroGraph) -> list[HydroFinding]:
    """Missing references, dead ends, stranded turbines, dry junctions."""
    out = [
        HydroFinding(
            check="dangling",
            severity="error",
            kind="bad_ref",
            element=owner,
            message=f"{owner}.{key} = {ref!r}: no such junction",
        )
        for owner, key, ref in graph.bad_refs
    ]
    for name, info in graph.junctions.items():
        outs = graph.out_arcs(name)
        ins = graph.in_arcs(name)
        fed = bool(ins or info.inflows or info.reservoir)
        if not outs and not ins and not info.inflows and info.reservoir is None:
            out.append(
                HydroFinding(
                    check="dangling",
                    severity="info",
                    kind="isolated",
                    element=f"Junction:{name}",
                    message=f"junction {name} is connected to nothing",
                )
            )
            continue
        if not outs and fed:
            out.append(
                HydroFinding(
                    check="dangling",
                    severity="warning",
                    kind="dead_end",
                    element=f"Junction:{name}",
                    message=(
                        f"junction {name} receives water but has no outlet"
                        + (
                            f" (reservoir {info.reservoir} can only fill)"
                            if info.reservoir
                            else ": every upstream release is forced to 0"
                        )
                    ),
                )
            )
        if not fed and outs:
            out.append(
                HydroFinding(
                    check="dangling",
                    severity="info",
                    kind="dry",
                    element=f"Junction:{name}",
                    message=(
                        f"junction {name} has outlets but no water source "
                        "(no inflow, no inlet, no storage)"
                    ),
                )
            )
    for arc in graph.arcs:
        if arc.kind != "turbine" or arc.closed:
            continue
        if not _reaches_outlet(graph, arc.dst):
            out.append(
                HydroFinding(
                    check="dangling",
                    severity="warning",
                    kind="stranded_turbine",
                    element=f"Turbine:{arc.name}",
                    message=(
                        f"turbine {arc.name} discharges to {arc.dst}, from "
                        "where water reaches neither an exit nor a reservoir"
                    ),
                )
            )
    for tname, tur in graph.turbines.items():
        if str(tur.get("generator")) not in graph.generators and not isinstance(
            tur.get("generator"), int
        ):
            out.append(
                HydroFinding(
                    check="dangling",
                    severity="error",
                    kind="bad_ref",
                    element=f"Turbine:{tname}",
                    message=f"turbine {tname}: generator {tur.get('generator')!r} not found",
                )
            )
    return out


# ---------------------------------------------------------------------------
# direction
# ---------------------------------------------------------------------------


def is_one_way(graph: HydroGraph, arc: Arc) -> bool:
    """A waterway whose physical direction is fixed."""
    return (
        arc.role in ("spill", "gen", "filtration", "extraction")
        or arc.generates
        or arc.forced
        or arc.dst is None
        or str(arc.element.get("type") or "").lower()
        in ("river", "tailrace", "penstock")
        or arc.name in {str(t.get("waterway")) for t in graph.turbines.values()}
    )


def check_direction(graph: HydroGraph) -> list[HydroFinding]:
    """Waterways that may flow backwards (``fmin < 0``)."""
    out: list[HydroFinding] = []
    for arc in graph.arcs:
        if arc.kind != "waterway" or arc.fmin_min is None or arc.fmin_min >= 0.0:
            continue
        one_way = is_one_way(graph, arc)
        out.append(
            HydroFinding(
                check="direction",
                severity="warning" if one_way else "info",
                kind="reversible_one_way" if one_way else "reversible_canal",
                element=f"Waterway:{arc.name}",
                message=(
                    f"waterway {arc.name} ({arc.role}) has fmin = "
                    f"{arc.fmin_min:g} < 0: it may flow backwards"
                    + (
                        "; its direction is physically fixed (hydro-reduce "
                        "--fix-direction clips fmin at 0)"
                        if one_way
                        else ""
                    )
                ),
                data={"fmin": arc.fmin_min, "role": arc.role},
            )
        )
    return out


# ---------------------------------------------------------------------------
# fmin met through upstream spill
# ---------------------------------------------------------------------------


def _spill_sources(graph: HydroGraph, junction: str) -> dict[str, list[str]]:
    """``{reservoir: [spill arcs]}`` whose spill can reach @p junction
    without crossing another reservoir."""
    found: dict[str, list[str]] = {}
    if graph.junctions[junction].reservoir is not None:
        return found  # the floor draws on that storage, not on spill
    seen = {junction}
    queue = deque([junction])
    while queue:
        node = queue.popleft()
        for arc in graph.in_arcs(node):
            if arc.spill and arc.reservoir is not None:
                found.setdefault(arc.reservoir, []).append(arc.name)
            src = arc.src
            if src in seen or graph.junctions[src].reservoir is not None:
                continue
            seen.add(src)
            queue.append(src)
    return found


def check_fmin_spill(graph: HydroGraph) -> list[HydroFinding]:
    """Flow floors an upstream reservoir can meet through its spill."""
    out: list[HydroFinding] = []
    for arc in graph.arcs:
        if arc.kind not in ("waterway", "flow_right"):
            continue
        if arc.fmin_max is None or arc.fmin_max <= 0.0:
            continue
        sources = _spill_sources(graph, arc.src)
        if arc.spill and arc.reservoir is not None:
            sources.setdefault(arc.reservoir, []).append(arc.name)
        for rname, spills in sorted(sources.items()):
            mode = graph.spill_mode(rname)
            if mode != "free":
                continue
            out.append(
                HydroFinding(
                    check="fmin_spill",
                    severity="warning",
                    kind="fictitious_spill",
                    element=f"{arc.kind}:{arc.name}",
                    message=(
                        f"floor fmin <= {arc.fmin_max:g} m3/s of {arc.name} at "
                        f"{arc.src} can be met by spilling reservoir {rname} "
                        f"below its crest ({', '.join(sorted(set(spills)))}; "
                        "spill_mode free): cap the floor by the reachable "
                        "water or set spill_mode overflow"
                    ),
                    data={
                        "reservoir": rname,
                        "fmin_max": arc.fmin_max,
                        "spill_arcs": sorted(set(spills)),
                    },
                )
            )
    return out


# ---------------------------------------------------------------------------
# run-of-river chains (informational; hydro-reduce does the work)
# ---------------------------------------------------------------------------


def check_ror_chains(graph: HydroGraph) -> list[HydroFinding]:
    """Series junctions ``T_up -> J -> T_down`` (collapsible or not)."""
    from gtopt_reduce_network._hydro_reduce import (  # pylint: disable=import-outside-toplevel
        series_candidates,
    )

    out: list[HydroFinding] = []
    for cand in series_candidates(graph):
        mw = _gen_mw(graph, cand.head) + _gen_mw(graph, cand.tail)
        out.append(
            HydroFinding(
                check="ror_chains",
                severity="info",
                kind="collapsible" if cand.exact else "series_with_spill",
                element=f"Junction:{cand.junction}",
                message=(
                    f"run-of-river series {cand.head} -> {cand.junction} -> "
                    f"{cand.tail} ({mw:g} MW): "
                    + (
                        "exact collapse possible"
                        if cand.exact
                        else f"not exact ({cand.reason})"
                    )
                ),
                data={
                    "head": cand.head,
                    "tail": cand.tail,
                    "mw": mw,
                    "reason": cand.reason,
                },
            )
        )
    return out


_CHECK_FUNCS = {
    "cycles": check_cycles,
    "free_exits": check_free_exits,
    "reservoir_spill": check_reservoir_spill,
    "dangling": check_dangling,
    "direction": check_direction,
    "fmin_spill": check_fmin_spill,
    "ror_chains": check_ror_chains,
}


def run_checks(graph: HydroGraph, skip: Iterable[str] = ()) -> HydroReport:
    """Run every check not in @p skip."""
    skipped = set(skip)
    unknown = skipped - set(CHECKS)
    if unknown:
        raise ValueError(f"unknown hydro check(s): {sorted(unknown)}")
    active = tuple(c for c in CHECKS if c not in skipped)
    findings: list[HydroFinding] = []
    for name in active:
        findings.extend(_CHECK_FUNCS[name](graph))
    for f in findings:
        log = logger.warning if f.severity in ("error", "warning") else logger.debug
        log("hydro %s: %s", f.check, f.message)
    return HydroReport(findings=findings, checks=active)
