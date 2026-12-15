# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Lossless local graph simplifications: parallel-line merge + degree-2
elimination, iterated to a fixed point.

These passes are *exact* for DC-OPF — they do not introduce equivalencing
error. Both passes preserve the original line uids by emitting a
``linemap`` recording every collapse.

Parallel merge.  In DC the flow of a parallel group splits by
susceptance share ``s_i = (1/x_i) / Σ_j (1/x_j)``, so the group reaches
its limit when the FIRST member does: the exact equivalent capacity is
``min_i tmax_i / s_i = min_i (tmax_i · x_i) / x_eq`` per direction (not
``Σ tmax_i``, which lets the reduced case carry more than any original
line allows).  ``x_eq = 1 / Σ (1/x_i)``.  ``r_eq = x_eq² · Σ r_i / x_i²``
preserves the loss energy at full load: in a pure DC (Kirchhoff) case
the members' r/x need not agree and ``r_eq`` only feeds the loss
approximation.  Under LinDistFlow (``require_equal_rx``) the P / Q
split depends on both r and x, so a single equivalent exists only when
the members share the same r/x ratio (then ``r_eq = (r/x) · x_eq``
exactly): only such members are merged; the others stay parallel and
are reported in ``SimplifyResult.skipped_parallel``.

Zero-impedance ties (``x = 0``, gtopt's ``tiny_reactance_mode = "tie"``:
equal bus angles, flow bounded only by the tie's own capacity): a
parallel group containing a tie is itself a tie — ``x_eq = 0``, the
other members carry no flow, and the capacity is the sum of the ties'
capacities (``r_eq``: the ties' resistances in parallel, 0 if one is 0).
Under LinDistFlow a tie never merges (the other members may still carry
flow along ``r P + x Q = 0``).  ``build_line_graph`` turns ties into DC
lines, which ``reduce_case`` keeps out of local simplify; the rule
covers direct callers.  A line with a non-finite or negative ``x`` is
never merged.

Series merge (degree-2 elimination of a bare bus): ``x = Σ x_i``,
``r = Σ r_i`` and the capacity is the minimum of the members per
direction.  The impedances are per-unit on one system base, so the sum
is right across voltage levels in DC; still, a chain is never merged
through a transformer (``series_barrier_line_uids``: its tap / class
would be lost and, under LinDistFlow, the voltage ratio) nor across two
known, different voltage levels (``line_kv``).

Frozen lines (``frozen_line_uids``: a tap, phase shift, shunt or
LinDistFlow attribute a synthetic equivalent cannot carry) never merge;
they still count in the bus degree, so a bus they touch is never
eliminated through them.  Callers pin every bus with an injection or a
voltage attribute (``injection_bus_uids``).
"""

from __future__ import annotations

import logging
import math
from collections import defaultdict
from dataclasses import dataclass, field
from typing import Iterable, Mapping

import numpy as np

from gtopt_reduce_network._aggregate import same_rx, share_capacity
from gtopt_reduce_network._busmap import LinemapRow
from gtopt_reduce_network._topology import LineGraph

logger = logging.getLogger(__name__)


@dataclass(frozen=True, slots=True)
class MergeNode:
    """How a surviving line is built from the original lines.

    ``kind`` is ``"line"`` (an original line, ``uid`` = its uid),
    ``"series"`` (degree-2 elimination) or ``"parallel"`` (parallel
    merge); ``uid`` is then the synthetic uid.  ``a_uid`` / ``b_uid`` are
    the node's end buses, and each child carries ``forward``: whether the
    child's own A→B runs along this node's A→B (series children are
    listed in chain order from ``a_uid``).  Time-varying line data
    (``_line_schedules``) is folded through this tree: series = minimum
    capacity, summed impedance, all members active; parallel = the exact
    DC susceptance-share capacity ``min_i tmax_i / s_i`` over the active
    members, parallel impedance, any member active.  ``_line_schedules``
    also builds ``"corridor"`` nodes (the cluster equivalents, capacity
    SUM by design); local simplify never does.
    """

    kind: str
    uid: int
    a_uid: int
    b_uid: int
    children: tuple[tuple[MergeNode, bool], ...] = ()

    def leaf_uids(self) -> list[int]:
        """Original line uids under this node, in merge order."""
        if self.kind == "line":
            return [self.uid]
        return [u for child, _ in self.children for u in child.leaf_uids()]


@dataclass(slots=True)
class SimplifyResult:
    """Output of :func:`simplify_local`.

    ``surviving_buses`` and ``surviving_line_uids`` describe what remains
    after all merges. ``linemap`` records, for each *original* line uid,
    which surviving line uid carries it (or which deleted bus's pair of
    incident lines absorbed it via series elimination).
    """

    surviving_buses: list[int]
    surviving_line_uids: list[int]
    surviving_a: list[int]  # surviving line endpoints (bus uids)
    surviving_b: list[int]
    surviving_x: list[float]
    surviving_r: list[float]
    surviving_fab: list[float]
    surviving_fba: list[float]
    linemap: list[LinemapRow] = field(default_factory=list)
    eliminated_buses: list[int] = field(default_factory=list)
    #: Original line uids carried by each surviving line (parallel to
    #: ``surviving_line_uids``; an untouched line carries itself).
    surviving_absorbed: list[list[int]] = field(default_factory=list)
    #: How each surviving line combines its originals (parallel to
    #: ``surviving_line_uids``; an untouched line is a ``"line"`` leaf).
    surviving_trees: list[MergeNode] = field(default_factory=list)
    #: Parallel groups left unmerged because their members' r/x differ
    #: (``require_equal_rx``): the surviving line uids of each bus pair.
    skipped_parallel: list[list[int]] = field(default_factory=list)
    #: Bare degree-2 buses kept because the chain through them crosses a
    #: transformer or two different voltage levels.
    series_blocked_buses: list[int] = field(default_factory=list)


def simplify_local(
    graph: LineGraph,
    *,
    injection_bus_uids: Iterable[int] = (),
    require_equal_rx: bool = False,
    series_barrier_line_uids: Iterable[int] = (),
    frozen_line_uids: Iterable[int] = (),
    line_kv: Mapping[int, float] | None = None,
) -> SimplifyResult:
    """Apply parallel-merge + degree-2 elimination until fixed point.

    A bus is eligible for degree-2 elimination only if it appears in
    ``injection_bus_uids`` *false* — i.e. nothing (no generator, demand,
    battery, turbine, hydro junction etc.) injects at the bus. Pass the
    full set of "untouchable" bus uids; everything else is fair game.

    ``require_equal_rx`` (LinDistFlow cases): parallel lines are merged
    only when their r/x ratios agree within ``_aggregate.RX_REL_TOL`` (r = 0 on
    both is a match); the rest stay unmerged (``skipped_parallel``).

    ``series_barrier_line_uids`` (transformers) may merge in parallel but
    never in series; ``frozen_line_uids`` never merge; ``line_kv`` (line
    uid → kV, known levels only) blocks a series merge between two
    levels more than ``KV_REL_TOL`` apart (``series_blocked_buses``).
    """
    inj_set = set(int(u) for u in injection_bus_uids)
    state = _State.from_graph(graph)
    state.require_equal_rx = require_equal_rx
    barrier = {int(u) for u in series_barrier_line_uids}
    frozen = {int(u) for u in frozen_line_uids}
    kv = {int(u): float(v) for u, v in (line_kv or {}).items()}
    for e in state.edges.values():
        e.barrier = e.uid in barrier
        e.frozen = e.uid in frozen
        e.kv = kv.get(e.uid)

    changed = True
    while changed:
        changed = False
        # Pass 1 — parallel merge.
        merged = _parallel_merge(state)
        if merged:
            changed = True
        # Pass 2 — degree-2 elimination of bare buses.
        elim = _degree2_eliminate(state, untouchable=inj_set)
        if elim:
            changed = True

    return state.to_result()


# ---------------------------------------------------------------------------
# Mutable state ------------------------------------------------------------
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class _Edge:
    uid: int
    a_uid: int  # bus uid of endpoint A
    b_uid: int
    x: float
    r: float
    fab: float
    fba: float
    absorbed: list[int] = field(default_factory=list)  # original uids it now carries
    tree: MergeNode | None = None  # how ``absorbed`` combine (None: a leaf)
    barrier: bool = False  # carries a transformer: no series merge
    frozen: bool = False  # never merged
    kv: float | None = None  # known voltage level [kV]

    def node(self) -> MergeNode:
        """This edge's merge tree (an original line is a leaf)."""
        if self.tree is not None:
            return self.tree
        return MergeNode(kind="line", uid=self.uid, a_uid=self.a_uid, b_uid=self.b_uid)


@dataclass(slots=True)
class _State:
    bus_uids: set[int]
    edges: dict[int, _Edge]  # keyed by surviving uid
    next_synth_uid: int  # for series-merged synthetic lines
    incident: dict[int, set[int]] = field(default_factory=dict)
    eliminated_buses: list[int] = field(default_factory=list)
    linemap_rows: list[LinemapRow] = field(default_factory=list)
    require_equal_rx: bool = False
    #: bus pairs whose parallel lines were left unmerged (logged once)
    skipped_pairs: set[tuple[int, int]] = field(default_factory=set)
    #: bare buses kept by the series guard (logged once)
    series_blocked: set[int] = field(default_factory=set)

    @classmethod
    def from_graph(cls, graph: LineGraph) -> _State:
        bus_uids = set(graph.bus_uids)
        edges: dict[int, _Edge] = {}
        max_uid = 0
        for pos, uid in enumerate(graph.line_uids):
            edges[uid] = _Edge(
                uid=uid,
                a_uid=graph.bus_uids[int(graph.line_a[pos])],
                b_uid=graph.bus_uids[int(graph.line_b[pos])],
                x=float(graph.line_x[pos]),
                r=float(graph.line_r[pos]),
                fab=float(graph.line_fab[pos]),
                fba=float(graph.line_fba[pos]),
                absorbed=[uid],
            )
            max_uid = max(max_uid, uid)
        state = cls(
            bus_uids=bus_uids,
            edges=edges,
            next_synth_uid=max_uid + 1_000_001,  # large gap to keep synth uids visible
        )
        state._rebuild_incident()
        return state

    def _rebuild_incident(self) -> None:
        self.incident = {u: set() for u in self.bus_uids}
        for e in self.edges.values():
            self.incident[e.a_uid].add(e.uid)
            self.incident[e.b_uid].add(e.uid)

    def alloc_synth_uid(self) -> int:
        u = self.next_synth_uid
        self.next_synth_uid += 1
        return u

    def to_result(self) -> SimplifyResult:
        surviving = sorted(self.edges)
        by_pair: dict[tuple[int, int], list[int]] = defaultdict(list)
        for u in surviving:
            by_pair[_pair(self.edges[u])].append(u)
        skipped = [
            by_pair[p] for p in sorted(self.skipped_pairs) if len(by_pair[p]) > 1
        ]
        return SimplifyResult(
            surviving_buses=sorted(self.bus_uids),
            surviving_line_uids=surviving,
            surviving_a=[self.edges[u].a_uid for u in surviving],
            surviving_b=[self.edges[u].b_uid for u in surviving],
            surviving_x=[self.edges[u].x for u in surviving],
            surviving_r=[self.edges[u].r for u in surviving],
            surviving_fab=[self.edges[u].fab for u in surviving],
            surviving_fba=[self.edges[u].fba for u in surviving],
            linemap=self.linemap_rows,
            eliminated_buses=self.eliminated_buses,
            surviving_absorbed=[list(self.edges[u].absorbed) for u in surviving],
            surviving_trees=[self.edges[u].node() for u in surviving],
            skipped_parallel=skipped,
            series_blocked_buses=sorted(self.series_blocked & self.bus_uids),
        )


# ---------------------------------------------------------------------------
# Passes -------------------------------------------------------------------
# ---------------------------------------------------------------------------


def _pair(e: _Edge) -> tuple[int, int]:
    return (e.a_uid, e.b_uid) if e.a_uid < e.b_uid else (e.b_uid, e.a_uid)


def _same_rx(e1: _Edge, e2: _Edge) -> bool:
    """r1/x1 == r2/x2 within ``_aggregate.RX_REL_TOL``."""
    return same_rx(e1.r, e1.x, e2.r, e2.x)


#: Relative tolerance of "same voltage level" (as the transformer test).
KV_REL_TOL = 0.05


def _mergeable(e: _Edge) -> bool:
    """Not frozen, with a finite, non-negative reactance (``x = 0`` is a
    tie)."""
    return not e.frozen and math.isfinite(e.x) and e.x >= 0.0


def _common_kv(edges: list[_Edge]) -> float | None:
    """The known voltage level shared by ``edges`` (None if none known)."""
    known = [e.kv for e in edges if e.kv is not None]
    return known[0] if known else None


def _series_guard(e1: _Edge, e2: _Edge) -> str | None:
    """Why ``e1`` and ``e2`` must not merge in series (None: they may)."""
    if e1.barrier or e2.barrier:
        return "crosses a transformer"
    if (
        e1.kv is not None
        and e2.kv is not None
        and abs(e1.kv - e2.kv) > KV_REL_TOL * max(e1.kv, e2.kv)
    ):
        return f"joins voltage levels {e1.kv:g} / {e2.kv:g} kV"
    return None


def _rx_classes(edges: list[_Edge]) -> list[list[_Edge]]:
    """``edges`` split into classes of equal r/x (first-member keyed); a
    zero-impedance tie is always a class of its own."""
    classes: list[list[_Edge]] = []
    for e in edges:
        if e.x == 0.0:
            classes.append([e])
            continue
        for cls in classes:
            if cls[0].x == 0.0:
                continue
            if _same_rx(cls[0], e):
                cls.append(e)
                break
        else:
            classes.append([e])
    return classes


def _parallel_merge(state: _State) -> int:
    groups: dict[tuple[int, int], list[int]] = defaultdict(list)
    for e in state.edges.values():
        if _mergeable(e):
            groups[_pair(e)].append(e.uid)

    merged = 0
    for (a, b), uids in groups.items():
        if len(uids) <= 1:
            continue
        edges = [state.edges[u] for u in uids]
        classes = _rx_classes(edges) if state.require_equal_rx else [edges]
        if len(classes) > 1 and (a, b) not in state.skipped_pairs:
            state.skipped_pairs.add((a, b))
            logger.info(
                "parallel_merge: lines %s between buses %d and %d differ in "
                "r/x; under LinDistFlow no single equivalent exists, %d "
                "r/x class(es) kept as parallel lines",
                sorted(u for e in edges for u in e.absorbed),
                a,
                b,
                len(classes),
            )
        for cls in classes:
            if len(cls) > 1:
                _merge_parallel_group(state, a, b, cls)
                merged += 1

    if merged:
        state._rebuild_incident()
        logger.debug("parallel_merge: %d corridors merged", merged)
    return merged


def _merge_parallel_group(state: _State, a: int, b: int, edges: list[_Edge]) -> None:
    """Replace ``edges`` (all between ``a`` and ``b``) by one equivalent."""
    ties = [e for e in edges if e.x == 0.0]
    if ties:
        # A zero-impedance tie forces equal angles: the group is a tie, the
        # other members carry no flow, and the ties' capacities add.
        x_eq = 0.0
        r_eq = _parallel_resistance([e.r for e in ties])
        fab_eq = float(sum(_dir_cap(e, a, b, ab=True) for e in ties))
        fba_eq = float(sum(_dir_cap(e, a, b, ab=False) for e in ties))
    else:
        x_eq = 1.0 / float(np.sum([1.0 / e.x for e in edges]))
        # Loss energy at full capacity: R_eq = X_eq^2 * Σ R_i / X_i^2
        # (exact (r/x)·X_eq when the members share r/x, as LinDistFlow
        # requires).
        r_eq = (x_eq**2) * float(np.sum([e.r / (e.x**2) for e in edges]))
        # Exact DC capacity: the flow splits by susceptance share, so the
        # first member to reach its limit caps the group (tmax_ab respects
        # the original direction convention since (a,b) is fixed).
        fab_eq = _parallel_cap(edges, a, b, ab=True)
        fba_eq = _parallel_cap(edges, a, b, ab=False)
    new_uid = state.alloc_synth_uid()
    absorbed: list[int] = []
    for e in edges:
        absorbed.extend(e.absorbed)
    state.edges[new_uid] = _Edge(
        uid=new_uid,
        a_uid=a,
        b_uid=b,
        x=float(x_eq),
        r=r_eq,
        fab=fab_eq,
        fba=fba_eq,
        absorbed=absorbed,
        barrier=any(e.barrier for e in edges)
        or len({e.kv for e in edges if e.kv is not None}) > 1,
        kv=_common_kv(edges),
        tree=MergeNode(
            kind="parallel",
            uid=new_uid,
            a_uid=a,
            b_uid=b,
            children=tuple((e.node(), e.a_uid == a) for e in edges),
        ),
    )
    for e in edges:
        del state.edges[e.uid]
    for orig in absorbed:
        state.linemap_rows.append(
            LinemapRow(
                original_line_uid=orig,
                equivalent_line_uid=new_uid,
                rule="parallel-merge",
            )
        )


def _degree2_eliminate(state: _State, *, untouchable: set[int]) -> int:
    eliminated = 0
    # Snapshot to allow mutation while iterating.
    candidates = [u for u in list(state.bus_uids) if u not in untouchable]
    # Only the bus being processed is ever discarded, so every remaining
    # candidate is still present in ``state.bus_uids``.
    for bus in candidates:
        incident = state.incident.get(bus, set())
        if len(incident) != 2:
            continue
        e1_uid, e2_uid = sorted(incident)
        e1 = state.edges[e1_uid]
        e2 = state.edges[e2_uid]
        # Identify the two "outer" endpoints != bus.
        other1 = e1.b_uid if e1.a_uid == bus else e1.a_uid
        other2 = e2.b_uid if e2.a_uid == bus else e2.a_uid
        if other1 == other2:
            # Self-loop after elimination — leave it; parallel pass will deal.
            continue
        if not (_mergeable(e1) and _mergeable(e2)):
            continue
        reason = _series_guard(e1, e2)
        if reason is not None:
            if bus not in state.series_blocked:
                state.series_blocked.add(bus)
                logger.info(
                    "degree2_eliminate: bus %d kept, the chain through it %s",
                    bus,
                    reason,
                )
            continue
        # Series merge X_eq = X1 + X2, R_eq = R1 + R2, F_eq = min directional caps.
        x_eq = e1.x + e2.x
        r_eq = e1.r + e2.r
        fab_eq, fba_eq = _series_caps(e1, e2, bus, other1, other2)
        new_uid = state.alloc_synth_uid()
        state.edges[new_uid] = _Edge(
            uid=new_uid,
            a_uid=other1,
            b_uid=other2,
            x=x_eq,
            r=r_eq,
            fab=fab_eq,
            fba=fba_eq,
            absorbed=e1.absorbed + e2.absorbed,
            kv=_common_kv([e1, e2]),
            # chain other1 → bus → other2
            tree=MergeNode(
                kind="series",
                uid=new_uid,
                a_uid=other1,
                b_uid=other2,
                children=(
                    (e1.node(), e1.a_uid == other1),
                    (e2.node(), e2.a_uid == bus),
                ),
            ),
        )
        for orig in e1.absorbed + e2.absorbed:
            state.linemap_rows.append(
                LinemapRow(
                    original_line_uid=orig,
                    equivalent_line_uid=new_uid,
                    rule="series-merge",
                )
            )
        del state.edges[e1_uid]
        del state.edges[e2_uid]
        state.bus_uids.discard(bus)
        state.eliminated_buses.append(bus)
        state._rebuild_incident()
        eliminated += 1

    if eliminated:
        logger.debug("degree2_eliminate: %d buses removed", eliminated)
    return eliminated


# ---------------------------------------------------------------------------
# Helpers ------------------------------------------------------------------
# ---------------------------------------------------------------------------


def _dir_cap(edge: _Edge, group_a: int, group_b: int, *, ab: bool) -> float:
    """Capacity in the (group_a -> group_b) direction (or reverse) for ``edge``."""
    forward = edge.a_uid == group_a and edge.b_uid == group_b
    if ab:
        return edge.fab if forward else edge.fba
    return edge.fba if forward else edge.fab


def _parallel_resistance(rs: list[float]) -> float:
    """Resistors in parallel (0 when one of them is 0)."""
    if any(r <= 0.0 for r in rs):
        return 0.0
    return 1.0 / sum(1.0 / r for r in rs)


def _parallel_cap(edges: list[_Edge], group_a: int, group_b: int, *, ab: bool) -> float:
    """Exact DC capacity of a parallel group in one direction.

    Member ``i`` carries the share ``s_i = x_eq / x_i`` of the group flow,
    so the group flow is limited to ``min_i tmax_i / s_i =
    min_i (tmax_i · x_i) / x_eq``.  An unlimited member (``inf``) never
    binds.
    """
    return share_capacity(
        [_dir_cap(e, group_a, group_b, ab=ab) for e in edges], [e.x for e in edges]
    )


def _series_caps(
    e1: _Edge, e2: _Edge, mid: int, other1: int, other2: int
) -> tuple[float, float]:
    """Series-combined directional capacities ``(other1 → other2, reverse)``."""
    # Direction other1 → mid → other2 uses e1.dir(other1→mid) and e2.dir(mid→other2).
    e1_o1_mid = e1.fab if e1.a_uid == other1 else e1.fba
    e2_mid_o2 = e2.fab if e2.a_uid == mid else e2.fba
    fab = min(e1_o1_mid, e2_mid_o2)
    e2_o2_mid = e2.fab if e2.a_uid == other2 else e2.fba
    e1_mid_o1 = e1.fab if e1.a_uid == mid else e1.fba
    fba = min(e2_o2_mid, e1_mid_o1)
    return fab, fba
