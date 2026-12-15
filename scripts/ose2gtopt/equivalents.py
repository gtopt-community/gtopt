# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network equivalents shared by the ``--reduce-network`` modes.

Given a grouping (every bus -> a kept bus), :func:`apply_groups` folds
the network in place:

* lines inside one group vanish;
* the lines between two groups become one corridor equivalent (the
  parallel reactance / loss-preserving resistance of
  :func:`gtopt_reduce_network.aggregate_lines`), limited per stage and
  block (``capacity``):

  - ``"share"`` (default): the groups are copper plates, so the operating
    AC members carry the corridor flow by susceptance share and the
    corridor is limited by the first member to bind,
    ``min_l F_l · x_l / x_eq`` (:func:`gtopt_reduce_network.share_capacity`;
    an unlimited member never binds, the corridor is unlimited only when
    every operating member is);
  - ``"sum"``: the sum of its members' limits (each times its operation),
    unlimited when a member is unlimited (optimistic);

  DC corridors always sum.  It operates when any member operates, with
  losses when a member has them (``loss_envelope`` = the members'
  ratings when unlimited);
* elements move to the kept bus of their bar; bus activity is the OR of
  the group's buses; the reference angle moves with its bar.

:func:`drop_inactive_lines` removes the lines that never operate in the
horizon before any grouping (they are no part of the network).
"""

from __future__ import annotations

import math
from collections import defaultdict
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from typing import Any

from scipy.sparse import csr_matrix
from scipy.sparse.csgraph import dijkstra

from gtopt_reduce_network import (
    CORRIDOR_CAPACITY_RULES,
    BusmapRow,
    LinemapRow,
    aggregate_lines,
    share_capacity,
)
from ose2gtopt.builder import CaseBuild

__all__ = [
    "MVA_BASE",
    "PU_LINE_VOLTAGE",
    "STATION_X_PU",
    "GroupedNetwork",
    "apply_groups",
    "drop_inactive_lines",
    "nearest_groups",
    "network_edges",
]

#: per-unit base of the equivalent lines (same convention as
#: gtopt_reduce_network: X_pu = X_ohm * MVA_BASE / kV^2, V = sqrt(MVA_BASE))
MVA_BASE = 100.0
PU_LINE_VOLTAGE = math.sqrt(MVA_BASE)
#: reactance floor [p.u.] for the distance graph (jumpers, DC links)
_MIN_X_PU = 1e-6
#: a bar joined to a kept bar by X <= this [p.u.] is part of its station
#: (the closed-switch threshold of gtopt_reduce_network)
STATION_X_PU = 1e-4
#: members carrying less than this per unit of corridor flow never bind
_MIN_RATIO = 1e-6
_LINE_FIELDS = frozenset({"active", "tmax_ab", "tmax_ba"})


def _x_pu(line: Mapping[str, Any], fld: str = "reactance") -> float | None:
    """``X * MVA_BASE / V^2`` (``None``: no reactance, a DC line).

    ``V`` is the line voltage, gtopt's default 1 when unset, so the
    equivalent (written with ``V = sqrt(MVA_BASE)``) keeps gtopt's ``X/V^2``.
    """
    x = line.get(fld)
    if not isinstance(x, (int, float)) or isinstance(x, bool) or x <= 0:
        return None
    volt = line.get("voltage")
    if not isinstance(volt, (int, float)) or isinstance(volt, bool) or volt <= 0:
        volt = 1.0
    return float(x) * MVA_BASE / (float(volt) * float(volt))


def nearest_groups(
    buses: Sequence[str],
    edges: Iterable[tuple[str, str, float]],
    kept: Iterable[str],
) -> dict[str, str]:
    """Bus -> nearest kept bus by summed edge weight; islands keep themselves."""
    index = {b: i for i, b in enumerate(buses)}
    rows, cols, vals = [], [], []
    for a, b, w in edges:
        weight = max(float(w), _MIN_X_PU)
        rows += [index[a], index[b]]
        cols += [index[b], index[a]]
        vals += [weight, weight]
    n = len(buses)
    graph = csr_matrix((vals, (rows, cols)), shape=(n, n))
    # duplicate (parallel) edges are summed by csr_matrix: keep the minimum
    graph = _min_parallel(rows, cols, vals, n) if graph.nnz < len(vals) else graph
    sources = sorted(index[k] for k in set(kept))
    if not sources:
        raise ValueError("no kept bus: no PLP bar matched an OSE2000 bar")
    _dist, _pred, src = dijkstra(
        graph, directed=False, indices=sources, min_only=True, return_predecessors=True
    )
    return {b: (buses[int(src[i])] if src[i] >= 0 else b) for i, b in enumerate(buses)}


def _min_parallel(
    rows: list[int], cols: list[int], vals: list[float], n: int
) -> csr_matrix:
    best: dict[tuple[int, int], float] = {}
    for r, c, v in zip(rows, cols, vals):
        best[(r, c)] = min(v, best.get((r, c), math.inf))
    keys = list(best)
    return csr_matrix(
        ([best[k] for k in keys], ([k[0] for k in keys], [k[1] for k in keys])),
        shape=(n, n),
    )


class _LineSchedules:
    """Per-uid views of the ``Line`` schedules of a build."""

    def __init__(self, build: CaseBuild) -> None:
        cols = build.schedules.cols
        extra = {f for (cls, f) in cols if cls == "Line"} - _LINE_FIELDS
        if extra:
            raise ValueError(
                f"--reduce-network: unexpected Line schedules {sorted(extra)}"
            )
        self.tmax: dict[str, dict[int, dict[tuple[int, int], float]]] = {}
        for fld in ("tmax_ab", "tmax_ba"):
            per: dict[int, dict[tuple[int, int], float]] = defaultdict(dict)
            table = cols.get(("Line", fld))
            if table:
                for s, b, u, v in zip(
                    table["stage"], table["block"], table["uid"], table["value"]
                ):
                    per[int(u)][(int(s), int(b))] = float(v)
            self.tmax[fld] = per
        self.active: dict[int, dict[int, float]] = defaultdict(dict)
        table = cols.get(("Line", "active"))
        if table:
            for s, u, v in zip(table["stage"], table["uid"], table["value"]):
                self.active[int(u)][int(s)] = float(v)


def _stage_blocks(planning: Mapping[str, Any]) -> list[tuple[int, int]]:
    sim = planning["simulation"]
    blocks = sim["block_array"]
    out = []
    for st in sim["stage_array"]:
        first, count = int(st.get("first_block", 0)), int(st.get("count_block", 0))
        out += [(int(st["uid"]), int(b["uid"])) for b in blocks[first : first + count]]
    return out


def _value(
    line: Mapping[str, Any],
    fld: str,
    sched: _LineSchedules,
    stage: int,
    block: int,
) -> float:
    """A member's limit at (stage, block) (``inf``: unlimited)."""
    val = line.get(fld)
    if val is None:
        return math.inf
    if isinstance(val, str):
        return sched.tmax[fld].get(int(line["uid"]), {}).get((stage, block), 0.0)
    return float(val)


def _scalar_limit(line: Mapping[str, Any], fld: str) -> float:
    """A member's scalar limit (``inf``: unlimited)."""
    val = line.get(fld)
    return math.inf if val is None else float(val)


def _on(line: Mapping[str, Any], sched: _LineSchedules, stage: int) -> float:
    if isinstance(line.get("active"), str):
        return sched.active.get(int(line["uid"]), {}).get(stage, 0.0)
    return 1.0


def _rating(line: Mapping[str, Any], sched: _LineSchedules) -> float | None:
    """The size of a member for an unlimited equivalent's loss envelope."""
    env = line.get("loss_envelope")
    if isinstance(env, (int, float)) and env > 0:
        return float(env)
    vals = []
    for fld in ("tmax_ab", "tmax_ba"):
        val = line.get(fld)
        if isinstance(val, str):
            vals += list(sched.tmax[fld].get(int(line["uid"]), {}).values())
        elif isinstance(val, (int, float)):
            vals.append(float(val))
    best = max(vals, default=0.0)
    return best if best > 0 else None


@dataclass
class GroupedNetwork:
    """The result of :func:`apply_groups`."""

    buses_full: int
    lines_full: int
    reps: list[str]
    lines: list[dict[str, Any]]
    lossless: int
    busmap: list[BusmapRow]
    linemap: list[LinemapRow]


def apply_groups(
    build: CaseBuild,
    group: Mapping[str, str],
    *,
    corridor_limits: Mapping[tuple[str, str], tuple[float, float]] | None = None,
    member_ratio: Mapping[int, float] | None = None,
    capacity: str = "share",
) -> GroupedNetwork:
    """Fold every bus onto ``group[bus]`` (a kept bus) in place.

    Lines inside a group vanish; the lines between two groups become one
    corridor equivalent (see the module docstring).  ``corridor_limits``
    gives (A->B, B->A) limits for some (kept A, kept B) corridors instead
    of the members' rule.  ``member_ratio`` (line uid -> flow on the line
    per unit of corridor flow) limits a corridor by its first binding
    member (see :func:`_equivalent_limits`); otherwise ``capacity``
    (``"share"`` | ``"sum"``, module docstring) applies.
    """
    if capacity not in CORRIDOR_CAPACITY_RULES:
        raise ValueError(
            f"capacity must be one of {CORRIDOR_CAPACITY_RULES}, got {capacity!r}"
        )
    system = build.planning["system"]
    bus_items: list[dict[str, Any]] = system["bus_array"]
    line_items: list[dict[str, Any]] = system.get("line_array", [])
    buses = [str(b["name"]) for b in bus_items]
    order = {b: i for i, b in enumerate(buses)}
    reps = sorted(set(group.values()), key=order.__getitem__)
    sched = _LineSchedules(build)
    xs = {int(ln["uid"]): _x_pu(ln) for ln in line_items}
    uid_of_bus = {str(b["name"]): int(b["uid"]) for b in bus_items}
    cluster_uid = {uid_of_bus[b]: uid_of_bus[group[b]] for b in buses}
    members = [ln for ln in line_items if group[ln["bus_a"]] != group[ln["bus_b"]]]
    dropped = [ln for ln in line_items if group[ln["bus_a"]] == group[ln["bus_b"]]]
    agg, linemap = aggregate_lines(
        [int(ln["uid"]) for ln in members],
        [uid_of_bus[ln["bus_a"]] for ln in members],
        [uid_of_bus[ln["bus_b"]] for ln in members],
        [xs[int(ln["uid"])] or math.inf for ln in members],
        [_r_pu(ln) for ln in members],
        [1.0] * len(members),
        [1.0] * len(members),
        cluster_uid,
        next_line_uid=1,
        surviving_is_dc=[xs[int(ln["uid"])] is None for ln in members],
    )
    linemap += [LinemapRow(int(ln["uid"]), None, "intra-cluster") for ln in dropped]
    by_uid = {int(ln["uid"]): ln for ln in line_items}
    name_of = {v: k for k, v in uid_of_bus.items()}
    limits = corridor_limits or {}
    pairs = _stage_blocks(build.planning)
    stages = sorted({s for s, _ in pairs})

    new_lines: list[dict[str, Any]] = []
    new_cols: dict[tuple[str, str], dict[str, list[Any]]] = {}
    lossless = 0
    for eq in agg:
        a_name, b_name = name_of[eq.bus_a_uid], name_of[eq.bus_b_uid]
        mem = [by_uid[u] for u in eq.absorbed]
        fwd = [group[ln["bus_a"]] == a_name for ln in mem]
        item: dict[str, Any] = {
            "uid": eq.uid,
            "name": f"{a_name}->{b_name}" + (" dc" if eq.is_dc else ""),
            "bus_a": a_name,
            "bus_b": b_name,
            "voltage": PU_LINE_VOLTAGE,
        }
        if eq.is_dc:
            item["type"] = "dc"
        else:
            item["reactance"] = eq.reactance
            if eq.resistance > 0:
                item["resistance"] = eq.resistance
        scheduled = any(
            isinstance(ln.get(f), str) for ln in mem for f in ("active", "tmax_ab")
        )
        on = {
            s: 1.0 if any(_on(ln, sched, s) > 0 for ln in mem) else 0.0 for s in stages
        }
        if scheduled and not all(on.values()):
            item["active"] = "active"
            tab = new_cols.setdefault(("Line", "active"), defaultdict(list))
            for s in stages:
                tab["stage"].append(s)
                tab["uid"].append(eq.uid)
                tab["value"].append(on[s])
        given = limits.get((a_name, b_name))
        any_unlimited = any(
            ln.get("tmax_ab") is None or ln.get("tmax_ba") is None for ln in mem
        )
        share = capacity == "share" and not eq.is_dc
        if given is not None:
            item["tmax_ab"], item["tmax_ba"] = given
        elif share or not any_unlimited:
            _equivalent_limits(
                item,
                mem,
                fwd,
                sched,
                pairs,
                scheduled,
                new_cols,
                member_ratio,
                xs=[xs[int(ln["uid"])] for ln in mem] if share else None,
            )
        unlimited = given is None and ("tmax_ab" not in item or "tmax_ba" not in item)
        if any(ln.get("use_line_losses") for ln in mem) and not eq.is_dc:
            envelope = [_rating(ln, sched) for ln in mem] if unlimited else []
            if unlimited and None in envelope:
                lossless += 1
            else:
                item["use_line_losses"] = True
                item["loss_segments"] = max(
                    int(ln.get("loss_segments", 1)) for ln in mem
                )
                if unlimited:
                    item["loss_envelope"] = sum(e for e in envelope if e)
        new_lines.append(item)

    _reduce_buses(build, bus_items, group, reps)
    for arr, items in system.items():
        if arr in ("bus_array", "line_array") or not isinstance(items, list):
            continue
        for item in items:
            if isinstance(item, dict) and isinstance(item.get("bus"), str):
                item["bus"] = group.get(item["bus"], item["bus"])
    system["line_array"] = new_lines
    for key in [k for k in build.schedules.cols if k[0] == "Line"]:
        del build.schedules.cols[key]
    build.schedules.cols.update(new_cols)
    build.summary["buses_full"] = len(buses)
    build.summary["lines_full"] = len(line_items)
    build.summary["bus_array"] = len(system["bus_array"])
    build.summary["line_array"] = len(new_lines)
    return GroupedNetwork(
        buses_full=len(buses),
        lines_full=len(line_items),
        reps=reps,
        lines=new_lines,
        lossless=lossless,
        busmap=[BusmapRow(uid_of_bus[b], uid_of_bus[group[b]]) for b in buses],
        linemap=sorted(linemap, key=lambda r: r.original_line_uid),
    )


def network_edges(build: CaseBuild) -> list[tuple[str, str, float]]:
    """``(bus_a, bus_b, |x| p.u.)`` of every line (DC lines: the floor)."""
    return [
        (str(ln["bus_a"]), str(ln["bus_b"]), _x_pu(ln) or _MIN_X_PU)
        for ln in build.planning["system"].get("line_array", [])
    ]


def _r_pu(line: Mapping[str, Any]) -> float:
    return _x_pu(line, "resistance") or 0.0


def _equivalent_limits(
    item: dict[str, Any],
    mem: Sequence[Mapping[str, Any]],
    fwd: Sequence[bool],
    sched: _LineSchedules,
    pairs: Sequence[tuple[int, int]],
    scheduled: bool,
    new_cols: dict[tuple[str, str], dict[str, list[Any]]],
    member_ratio: Mapping[int, float] | None = None,
    *,
    xs: Sequence[float | None] | None = None,
) -> None:
    """The equivalent's limits, direction-aware, times member operation.

    With ``member_ratio``: ``min(member limit / |ratio|)``, the corridor
    flow at which the first member reaches its limit; a member with a
    negative ratio flows against the corridor, so its opposite
    direction's limit applies.  Otherwise, with the members' per-unit
    reactances ``xs`` (share rule): the susceptance-share limit of the
    operating members (``share_capacity``); else the sum of the members'
    limits.  A direction whose limit is unlimited (``inf``) in any row
    is left unset (an unlimited equivalent, as gtopt_reduce_network does).
    """
    share = xs is not None and all(x is not None and x > 0 for x in xs)
    xs_f = [float(x or 0.0) for x in xs or []]
    ratios = [(member_ratio or {}).get(int(ln["uid"])) for ln in mem]
    use_ratio = any(r is not None and abs(r) > _MIN_RATIO for r in ratios)
    for fld, rev in (("tmax_ab", "tmax_ba"), ("tmax_ba", "tmax_ab")):
        # (member, its limit field for this direction, its |ratio|)
        terms: list[tuple[Mapping[str, Any], str, float]] = []
        for ln, f, r in zip(mem, fwd, ratios):
            if not use_ratio:
                terms.append((ln, fld if f else rev, 1.0))
            elif r is not None and abs(r) > _MIN_RATIO:
                same = f == (r > 0)
                terms.append((ln, fld if same else rev, abs(r)))
        if not scheduled:
            vals = [_scalar_limit(ln, own) / r for ln, own, r in terms]
            if use_ratio:
                limit = min(vals)
            elif share:
                limit = share_capacity(vals, xs_f)
            else:
                limit = sum(vals)
            if math.isfinite(limit):
                item[fld] = limit
            continue
        rows: list[float] = []
        for stage, block in pairs:
            if use_ratio:
                on = [
                    _value(ln, own, sched, stage, block) / r
                    for ln, own, r in terms
                    if _on(ln, sched, stage) > 0
                ]
                total = min(on, default=0.0)
            elif share:
                act = [
                    (_value(ln, own, sched, stage, block), x)
                    for (ln, own, _r), x in zip(terms, xs_f, strict=True)
                    if _on(ln, sched, stage) > 0
                ]
                total = (
                    share_capacity([c for c, _ in act], [x for _, x in act])
                    if act
                    else 0.0
                )
            else:
                total = sum(
                    _on(ln, sched, stage) * _value(ln, own, sched, stage, block)
                    for ln, own, _r in terms
                )
            rows.append(total)
        if not all(math.isfinite(v) for v in rows):
            continue  # unlimited in some row: an unlimited equivalent
        tab = new_cols.setdefault(("Line", fld), defaultdict(list))
        for (stage, block), total in zip(pairs, rows, strict=True):
            tab["stage"].append(stage)
            tab["block"].append(block)
            tab["uid"].append(int(item["uid"]))
            tab["value"].append(total)
        item[fld] = fld


def _reduce_buses(
    build: CaseBuild,
    bus_items: list[dict[str, Any]],
    group: Mapping[str, str],
    reps: Sequence[str],
) -> None:
    """Keep the representative bars; each operates when a member does."""
    act_tab = build.schedules.cols.get(("Bus", "active"))
    act: dict[int, dict[int, float]] = defaultdict(dict)
    if act_tab:
        for s, u, v in zip(act_tab["stage"], act_tab["uid"], act_tab["value"]):
            act[int(u)][int(s)] = float(v)
    stages = [int(st["uid"]) for st in build.planning["simulation"]["stage_array"]]
    members: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for item in bus_items:
        members[group[str(item["name"])]].append(item)
    by_name = {str(b["name"]): b for b in bus_items}
    out: list[dict[str, Any]] = []
    cols: dict[str, list[Any]] = defaultdict(list)
    for rep in reps:
        item = dict(by_name[rep])
        item.pop("active", None)
        mem = members[rep]
        if any("reference_theta" in m for m in mem):
            item["reference_theta"] = 0.0
        on = {
            s: 1.0
            if any(
                not isinstance(m.get("active"), str) or act[int(m["uid"])].get(s, 0.0)
                for m in mem
            )
            else 0.0
            for s in stages
        }
        if not all(on.values()):
            item["active"] = "active"
            for s in stages:
                cols["stage"].append(s)
                cols["uid"].append(int(item["uid"]))
                cols["value"].append(on[s])
        out.append(item)
    build.schedules.cols.pop(("Bus", "active"), None)
    if cols:
        build.schedules.cols[("Bus", "active")] = cols
    build.planning["system"]["bus_array"] = out


def drop_inactive_lines(build: CaseBuild) -> list[int]:
    """Remove the lines that never operate in the horizon; their uids.

    A line operates when its ``active`` is unset or true, or when its
    ``active`` schedule is positive in some stage.  The others (retired
    or replaced configurations) are no part of the network and must not
    shape the grouping or the equivalents.
    """
    system = build.planning["system"]
    sched = _LineSchedules(build)
    gone: list[int] = []
    keep: list[dict[str, Any]] = []
    for ln in system.get("line_array", []):
        act = ln.get("active")
        if isinstance(act, str):
            on = any(v > 0 for v in sched.active.get(int(ln["uid"]), {}).values())
        else:
            on = act is None or bool(act)
        if on:
            keep.append(ln)
        else:
            gone.append(int(ln["uid"]))
    if gone:
        system["line_array"] = keep
        dead = set(gone)
        for key, table in build.schedules.cols.items():
            if key[0] != "Line":
                continue
            rows = [i for i, u in enumerate(table["uid"]) if int(u) not in dead]
            for col in list(table):
                table[col] = [table[col][i] for i in rows]
    return gone
