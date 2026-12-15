# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Limits of lines inside a reduction group, carried onto the reduced network.

A reduction merges buses into groups; the lines inside a group disappear
and their flow limits go unmonitored.  When such a limit binds in the full
network (OSE2000 N-1 couplers and lines), the reduced case misses that
congestion.  Two ways to keep it, both exact for injections at kept buses
(the DC PTDF of the full network is reference-free and Kron keeps it):

* the flow of an intra-group line ``l`` is ``f_l = sum_k PTDF[l, k] P_k``
  over the kept-bus injections ``P_k``, and ``P_k`` is the net flow out of
  ``k`` on the reduced lines, so ``f_l = sum_c alpha_c f_c`` with
  ``alpha_c = PTDF[l, a_c] - PTDF[l, b_c]`` for a reduced line ``c`` from
  ``a_c`` to ``b_c``;
* :func:`coupler_corridor_limits`: a station coupler in series with one
  corridor (``|alpha_c| >= share``, the rest ``<= 1 - share``) limits that corridor, per block, to
  ``tmax_l / |alpha_c|`` (``--coupler-limits``);
* :func:`intra_group_flowgates`: any other intra-group line becomes a
  user constraint ``sum_c alpha_c line(c).flow <= tmax_l`` (both
  directions, per-block right-hand side, ``--flowgates``).

The error comes only from the injections the reduction moved from merged
buses to kept buses.
"""

from __future__ import annotations

import copy
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field
from typing import Any

import numpy as np
from scipy.sparse import csc_matrix, csr_matrix
from scipy.sparse.csgraph import connected_components
from scipy.sparse.linalg import splu

from ose2gtopt.builder import CaseBuild
from ose2gtopt.equivalents import (
    STATION_X_PU,
    _LineSchedules,
    _on,
    _stage_blocks,
    _value,
    _x_pu,
)

__all__ = [
    "CouplerLimits",
    "FlowgateContext",
    "Flowgates",
    "FullNetwork",
    "coupler_corridor_limits",
    "flowgate_terms",
    "intra_group_flowgates",
    "line_ptdf_rows",
    "snapshot_network",
]

#: right-hand side [MW] of a flowgate whose line is out of service
_OPEN_RHS = 1.0e5


@dataclass
class FullNetwork:
    """The network before the reduction: buses, lines and line schedules."""

    buses: list[str]
    lines: dict[int, dict[str, Any]]
    sched: _LineSchedules
    pairs: list[tuple[int, int]]
    #: (array, uid) -> bus of each injecting element (``INJECTIONS``)
    elements: dict[tuple[str, int], str] = field(default_factory=dict)
    #: demand name -> bus (split demands keep the name, ``" @<bus>"`` added)
    demand_buses: dict[str, str] = field(default_factory=dict)


#: injecting elements: array -> (element type, (attribute, sign) ...)
INJECTIONS: dict[str, tuple[str, tuple[tuple[str, float], ...]]] = {
    "generator_array": ("generator", (("generation", 1.0),)),
    "demand_array": ("demand", (("load", -1.0),)),
    "battery_array": ("battery", (("discharge", 1.0), ("charge", -1.0))),
}


def snapshot_network(build: CaseBuild) -> FullNetwork:
    """Copy what the limits need before the reduction rewrites ``build``."""
    system = build.planning["system"]
    elements = {
        (arr, int(item["uid"])): str(item["bus"])
        for arr in INJECTIONS
        for item in system.get(arr, [])
        if isinstance(item.get("bus"), str)
    }
    return FullNetwork(
        buses=[str(b["name"]) for b in system["bus_array"]],
        lines={
            int(ln["uid"]): copy.deepcopy(ln) for ln in system.get("line_array", [])
        },
        sched=_LineSchedules(build),
        pairs=_stage_blocks(build.planning),
        elements=elements,
        demand_buses={
            str(d["name"]): str(d["bus"])
            for d in system.get("demand_array", [])
            if isinstance(d.get("bus"), str)
        },
    )


def _ac(ln: Mapping[str, Any]) -> bool:
    return (
        _x_pu(ln) is not None and ln.get("type") != "dc" and ln["bus_a"] != ln["bus_b"]
    )


def line_ptdf_rows(
    buses: list[str], lines: Iterable[Mapping[str, Any]], uids: Iterable[int]
) -> dict[int, np.ndarray]:
    """PTDF row (per bus of ``buses``) of each AC line of ``uids``.

    ``f_l = row . P`` for bus injections ``P`` balanced within each island
    (the row is defined up to a constant per island; differences between
    buses of one island are exact).  Every AC line counts, whatever its
    ``active`` schedule, as in the Kron reduction.
    """
    index = {b: i for i, b in enumerate(buses)}
    ac = [ln for ln in lines if _ac(ln)]
    rows, cols, vals = [], [], []
    for ln in ac:
        i, j, y = index[ln["bus_a"]], index[ln["bus_b"]], 1.0 / float(_x_pu(ln) or 1)
        rows += [i, j, i, j]
        cols += [i, j, j, i]
        vals += [y, y, -y, -y]
    bmat = csr_matrix((vals, (rows, cols)), shape=(len(buses), len(buses)))
    _n, label = connected_components(bmat, directed=False)
    by_uid = {int(ln["uid"]): ln for ln in ac}
    factors: dict[int, tuple[np.ndarray, Any]] = {}
    out: dict[int, np.ndarray] = {}
    for uid in uids:
        found = by_uid.get(int(uid))
        if found is None:
            continue
        i, j = index[found["bus_a"]], index[found["bus_b"]]
        comp = int(label[i])
        if comp not in factors:
            members = np.flatnonzero(label == comp)
            sub = csc_matrix(bmat[members][:, members])[1:, 1:]
            factors[comp] = (members, splu(csc_matrix(sub)))
        members, lu = factors[comp]
        pos = {int(m): k for k, m in enumerate(members)}
        rhs = np.zeros(len(members))
        rhs[pos[i]] += 1.0
        rhs[pos[j]] -= 1.0
        theta = np.zeros(len(members))
        theta[1:] = lu.solve(rhs[1:])
        row = np.zeros(len(buses))
        row[members] = theta / float(_x_pu(found) or 1)
        out[int(uid)] = row
    return out


def _alphas(
    row: np.ndarray, index: Mapping[str, int], reduced: Iterable[Mapping[str, Any]]
) -> dict[int, float]:
    """``alpha_c = PTDF[l, a_c] - PTDF[l, b_c]`` per reduced line ``c``."""
    out = {}
    for ln in reduced:
        if ln["bus_a"] != ln["bus_b"]:
            a, b = index[str(ln["bus_a"])], index[str(ln["bus_b"])]
            out[int(ln["uid"])] = float(row[a] - row[b])
    return out


def _intra(ln: Mapping[str, Any], group: Mapping[str, str]) -> bool:
    return _ac(ln) and group.get(ln["bus_a"]) == group.get(ln["bus_b"])


def _limited(ln: Mapping[str, Any]) -> bool:
    return ln.get("tmax_ab") is not None and ln.get("tmax_ba") is not None


def _cap(
    full: FullNetwork, ln: Mapping[str, Any], fld: str, stage: int, block: int
) -> float | None:
    """The line's limit at (stage, block); None when out of service."""
    if _on(ln, full.sched, stage) <= 0:
        return None
    return _value(ln, fld, full.sched, stage, block)


@dataclass
class CouplerLimits:
    """What :func:`coupler_corridor_limits` did."""

    share: float
    #: limited station couplers inside a group
    couplers: int = 0
    #: of them, in series with one corridor (applied)
    applied: list[str] = field(default_factory=list)
    #: corridors whose limits changed
    corridors: int = 0
    #: couplers left for the flowgates (no corridor reaches ``share``)
    not_in_series: list[str] = field(default_factory=list)


def _set_limits(
    build: CaseBuild,
    line: dict[str, Any],
    caps: Mapping[str, Mapping[tuple[int, int], float]],
    pairs: list[tuple[int, int]],
) -> None:
    """``tmax_ab/ba`` of a reduced line = min(own, caps) per (stage, block)."""
    sched = _LineSchedules(build)
    uid = int(line["uid"])
    for fld in ("tmax_ab", "tmax_ba"):
        own = {
            (s, b): (
                _value(line, fld, sched, s, b)
                if line.get(fld) is not None
                else float("inf")
            )
            for s, b in pairs
        }
        new = {k: min(v, caps[fld].get(k, float("inf"))) for k, v in own.items()}
        if all(v == own[k] for k, v in new.items()):
            continue
        table = build.schedules.cols[("Line", fld)]
        keep = [i for i, u in enumerate(table.get("uid", [])) if int(u) != uid]
        for col in list(table):
            table[col] = [table[col][i] for i in keep]
        for (s, b), v in new.items():
            build.schedules.add(
                "Line", fld, uid, v if np.isfinite(v) else _OPEN_RHS, stage=s, block=b
            )
        line[fld] = fld


def coupler_corridor_limits(
    build: CaseBuild,
    full: FullNetwork,
    group: Mapping[str, str],
    share: float = 0.95,
) -> tuple[CouplerLimits, set[int]]:
    """Limit each corridor in series with a limited intra-group coupler.

    A station coupler (``X <= STATION_X_PU``) inside a group whose flow
    follows one reduced AC line ``c`` (``|alpha_c| >= share`` and the other
    corridors' ``sum |alpha|`` at most ``1 - share``) caps ``c`` at
    ``tmax_l / |alpha_c|`` per (stage, block), in the matching direction,
    never above ``c``'s own limit.  Returns the report and the uids of the
    couplers it applied (the flowgates skip them).
    """
    report = CouplerLimits(share=share)
    cand = {
        uid: ln
        for uid, ln in full.lines.items()
        if _intra(ln, group) and _limited(ln) and float(_x_pu(ln) or 0) <= STATION_X_PU
    }
    report.couplers = len(cand)
    applied: set[int] = set()
    if not cand or not full.pairs:
        return report, applied
    reduced = [ln for ln in build.planning["system"].get("line_array", []) if _ac(ln)]
    by_uid = {int(ln["uid"]): ln for ln in reduced}
    index = {b: i for i, b in enumerate(full.buses)}
    rows = line_ptdf_rows(full.buses, full.lines.values(), cand)
    caps: dict[int, dict[str, dict[tuple[int, int], float]]] = {}
    for uid, ln in sorted(cand.items()):
        alphas = _alphas(rows[uid], index, reduced) if uid in rows else {}
        best = max(alphas.items(), key=lambda kv: abs(kv[1]), default=None)
        rest = sum(abs(a) for a in alphas.values()) - (abs(best[1]) if best else 0)
        if best is None or abs(best[1]) < share or rest > 1.0 - share:
            report.not_in_series.append(str(ln["name"]))
            continue
        cid, alpha = best
        # f_l = alpha f_c: alpha > 0 maps l's A->B limit onto c's A->B
        fwd, bwd = ("tmax_ab", "tmax_ba") if alpha > 0 else ("tmax_ba", "tmax_ab")
        per = caps.setdefault(cid, {"tmax_ab": {}, "tmax_ba": {}})
        for s, b in full.pairs:
            for src, dst in ((fwd, "tmax_ab"), (bwd, "tmax_ba")):
                cap = _cap(full, ln, src, s, b)
                if cap is None:
                    continue
                val = cap / abs(alpha)
                per[dst][(s, b)] = min(per[dst].get((s, b), float("inf")), val)
        applied.add(uid)
        report.applied.append(str(ln["name"]))
    for cid, per in caps.items():
        _set_limits(build, by_uid[cid], per, full.pairs)
    report.corridors = len(caps)
    return report, applied


@dataclass
class Flowgates:
    """What :func:`intra_group_flowgates` added."""

    source: str
    prune: float
    #: intra-group lines named / flagged
    lines: list[str] = field(default_factory=list)
    #: moved injections corrected (``--flowgate-injections``)
    injections: bool = False
    #: moved batteries with an ``active`` schedule, left out of the terms
    skipped_batteries: list[str] = field(default_factory=list)
    #: user constraints added (two per line)
    constraints: int = 0
    #: largest sum of |alpha| pruned from one constraint
    pruned_max: float = 0.0
    #: mean number of terms per constraint
    terms_mean: float = 0.0
    #: entries naming no intra-group AC line
    unknown: list[str] = field(default_factory=list)


@dataclass
class FlowgateContext:
    """What ``--flowgates iterate`` needs after the reduction."""

    full: FullNetwork
    #: bus -> kept bus (final)
    group: Mapping[str, str]
    #: lines with flowgates
    gated: set[int]
    #: lines limited another way (``--coupler-limits``), never gated
    excluded: set[int]
    prune: float
    injections: bool

    def candidates(self) -> list[int]:
        """Limited AC lines inside a group, not gated or excluded yet."""
        return [
            uid
            for uid, ln in self.full.lines.items()
            if uid not in self.gated
            and uid not in self.excluded
            and _intra(ln, self.group)
            and _limited(ln)
        ]


def _expression(terms: Mapping[str, float]) -> str:
    """``a1 * term1 + a2 * term2 - ...`` (terms sorted)."""
    parts = []
    for k, (term, a) in enumerate(sorted(terms.items())):
        text = f"{abs(a):.6g} * {term}"
        if k == 0:
            parts.append(f"-{text}" if a < 0 else text)
        else:
            parts.append(f"{'-' if a < 0 else '+'} {text}")
    return " ".join(parts)


def _injection_terms(
    build: CaseBuild,
    full: FullNetwork,
    row: np.ndarray,
    index: Mapping[str, int],
    skipped: list[str],
) -> dict[str, float]:
    """Flow of ``row``'s line per unit of each moved injection.

    An element the reduction moved from its bus ``m`` to the kept bus ``k``
    injects at ``k`` in the reduced case, so the reduced flows see it at
    ``k``; its true contribution differs by ``PTDF[l, m] - PTDF[l, k]``
    per MW (times the attribute's sign: generation +, load -).  Batteries
    with an ``active`` schedule are left out (their names go to
    ``skipped``).
    """
    out: dict[str, float] = {}
    system = build.planning["system"]
    for arr, (etype, attrs) in INJECTIONS.items():
        for item in system.get(arr, []):
            bus = item.get("bus")
            if not isinstance(bus, str) or bus not in index:
                continue
            orig = full.elements.get((arr, int(item["uid"])))
            if orig is None and arr == "demand_array":
                orig = full.demand_buses.get(str(item["name"]).split(" @", 1)[0])
            if orig is None or orig == bus or orig not in index:
                continue
            if arr == "battery_array" and item.get("active", True) is not True:
                # gtopt does not resolve a battery reference in a stage
                # where the battery is out (unlike generators and demands)
                skipped.append(str(item["name"]))
                continue
            beta = float(row[index[orig]] - row[index[bus]])
            for attr, sign in attrs:
                out[f"{etype}({int(item['uid'])}).{attr}"] = sign * beta
    return out


def flowgate_terms(
    build: CaseBuild,
    full: FullNetwork,
    row: np.ndarray,
    reduced: Iterable[Mapping[str, Any]],
    *,
    injections: bool = False,
    skipped: list[str] | None = None,
) -> dict[str, float]:
    """Flow of the line of PTDF ``row`` per unit of each reduced-case term.

    ``line(c).flow`` terms for the reduced lines (``alpha_c``) and, with
    ``injections``, the moved-injection terms (:func:`_injection_terms`;
    batteries left out go to ``skipped``).  Unpruned.
    """
    index = {b: i for i, b in enumerate(full.buses)}
    terms = {f"line({c}).flow": a for c, a in _alphas(row, index, reduced).items()}
    if injections:
        terms |= _injection_terms(
            build, full, row, index, [] if skipped is None else skipped
        )
    return terms


def intra_group_flowgates(
    build: CaseBuild,
    full: FullNetwork,
    group: Mapping[str, str],
    lines: Iterable[int],
    *,
    source: str = "list",
    prune: float = 1e-4,
    injections: bool = False,
) -> Flowgates:
    """One user constraint per direction for each intra-group line of ``lines``.

    ``sum_c alpha_c line(c).flow <= tmax_ab`` and ``-sum ... <= tmax_ba``,
    the right-hand sides per (stage, block) from the line's limits
    (``_OPEN_RHS`` while it is out of service).  Terms with
    ``|alpha_c| < prune`` are dropped (the largest dropped sum is reported).
    With ``injections`` the moved injections are corrected too
    (:func:`_injection_terms`), which makes the row exact in the lossless
    DC model for every injection, not only those at kept buses.
    """
    report = Flowgates(source=source, prune=prune, injections=injections)
    want = [
        uid
        for uid in lines
        if uid in full.lines
        and _intra(full.lines[uid], group)
        and _limited(full.lines[uid])
    ]
    if not want or not full.pairs:
        return report
    system = build.planning["system"]
    reduced = [ln for ln in system.get("line_array", []) if ln["bus_a"] != ln["bus_b"]]
    rows = line_ptdf_rows(full.buses, full.lines.values(), want)
    ucs = system.setdefault("user_constraint_array", [])
    next_uid = 1 + max((int(u["uid"]) for u in ucs), default=0)
    terms = 0
    skipped: list[str] = []
    for uid in want:
        ln = full.lines[uid]
        alphas = flowgate_terms(
            build, full, rows[uid], reduced, injections=injections, skipped=skipped
        )
        kept = {c: a for c, a in alphas.items() if abs(a) >= prune}
        dropped = sum(abs(a) for c, a in alphas.items() if c not in kept)
        report.pruned_max = max(report.pruned_max, round(dropped, 6))
        if not kept:
            report.unknown.append(str(ln["name"]))
            continue
        report.lines.append(str(ln["name"]))
        for fld, sign in (("tmax_ab", 1.0), ("tmax_ba", -1.0)):
            expr = _expression({c: sign * a for c, a in kept.items()})
            ucs.append(
                {
                    "uid": next_uid,
                    "name": f"flowgate {ln['name']} {fld[-2:]}",
                    "expression": f"{expr} <= 0",
                    "rhs": "rhs",
                }
            )
            for s, b in full.pairs:
                cap = _cap(full, ln, fld, s, b)
                build.schedules.add(
                    "UserConstraint",
                    "rhs",
                    next_uid,
                    _OPEN_RHS if cap is None else cap,
                    stage=s,
                    block=b,
                )
            next_uid += 1
            report.constraints += 1
            terms += len(kept)
    report.skipped_batteries = sorted(set(skipped))
    if report.constraints:
        report.terms_mean = round(terms / report.constraints, 1)
    return report
