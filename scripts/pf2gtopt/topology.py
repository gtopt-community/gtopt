# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Node-breaker to bus-branch reduction of a PowerFactory DGS network.

PowerFactory connects every element to a terminal (``ElmTerm``) through
a cubicle (``StaCubic``): the cubicle lives in the terminal
(``fold_id``), points at the element (``obj_id``) and says which element
side it is (``obj_bus``: 0 = bus1 / HV, 1 = bus2 / LV, 2 = the third
winding).  A cubicle may hold a switch (``StaSwitch``, ``fold_id`` = the
cubicle) whose ``on_off = 0`` opens that element end.

Breakers and disconnectors between terminals are couplers
(``ElmCoup``): elements with two cubicles.  A closed, in-service
coupler whose two ends are closed merges its terminals into one
electrical node.  The reduction is a union-find over the terminals;
each resulting group of in-service AC terminals becomes one gtopt bus,
and :class:`Topology` keeps the terminal -> bus map (the collapse map
written to the bus-map CSV).

A bus is *energised* when its island (connected through in-service
branches) holds a source (synchronous machine, static generator,
external grid, ...).  De-energised islands are dropped by default, as
PowerFactory's load flow reports them de-energised.
"""

from __future__ import annotations

from collections import defaultdict
from dataclasses import dataclass, field

from .dgs_reader import DgsFile, DgsObject

#: Classes that close a connection between two terminals when closed.
COUPLER_CLASSES = ("ElmCoup",)


class UnionFind:
    """Minimal union-find over string keys (path halving)."""

    def __init__(self) -> None:
        self.parent: dict[str, str] = {}

    def add(self, key: str) -> None:
        """Register ``key`` as its own set (no-op if known)."""
        self.parent.setdefault(key, key)

    def find(self, key: str) -> str:
        """Representative of ``key``'s set."""
        self.add(key)
        while self.parent[key] != key:
            self.parent[key] = self.parent[self.parent[key]]
            key = self.parent[key]
        return key

    def union(self, a: str, b: str) -> None:
        """Merge the sets of ``a`` and ``b`` (smaller key wins, stable)."""
        ra, rb = self.find(a), self.find(b)
        if ra == rb:
            return
        if rb < ra:
            ra, rb = rb, ra
        self.parent[rb] = ra


@dataclass
class Connection:
    """One element end: terminal, cubicle and whether it is closed."""

    terminal: str
    cubicle: str
    closed: bool


@dataclass
class Topology:
    """Result of the node-breaker reduction."""

    #: element ID -> {obj_bus index -> connection}
    ends: dict[str, dict[int, Connection]] = field(default_factory=dict)
    #: terminal ID -> group key (representative terminal ID)
    group_of: dict[str, str] = field(default_factory=dict)
    #: group key -> member terminal IDs (in-service AC terminals only)
    members: dict[str, list[str]] = field(default_factory=dict)
    #: terminals that are out of service or DC
    dropped_terminals: dict[str, str] = field(default_factory=dict)
    couplers_total: int = 0
    couplers_closed: int = 0
    open_cubicles: int = 0
    dangling_cubicles: int = 0


def is_dc_terminal(term: DgsObject) -> bool:
    """``systype == 1`` marks a DC terminal (DC grids are not converted)."""
    return term.integer("systype", 0) == 1


def build_topology(dgs: DgsFile) -> Topology:
    """Collapse closed couplers and map every element end to a bus group."""
    topo = Topology()
    terminals = {t.oid: t for t in dgs.objects("ElmTerm")}
    open_cubicles: set[str] = set()
    for sw in dgs.objects("StaSwitch"):
        cub_id = sw.ref("fold_id")
        if cub_id is not None and sw.integer("on_off", 1) == 0:
            open_cubicles.add(cub_id)

    for cub in dgs.objects("StaCubic"):
        term = cub.ref("fold_id")
        elem = cub.ref("obj_id")
        if term is None or term not in terminals or elem is None:
            topo.dangling_cubicles += 1
            continue
        closed = cub.oid not in open_cubicles
        if not closed:
            topo.open_cubicles += 1
        side = cub.integer("obj_bus", 0)
        topo.ends.setdefault(elem, {})[side] = Connection(term, cub.oid, closed)

    uf = UnionFind()
    for tid, term_obj in terminals.items():
        if term_obj.out_of_service:
            topo.dropped_terminals[tid] = "out of service"
        elif is_dc_terminal(term_obj):
            topo.dropped_terminals[tid] = "DC terminal"
        else:
            uf.add(tid)

    for cls in COUPLER_CLASSES:
        for coup in dgs.objects(cls):
            topo.couplers_total += 1
            if coup.out_of_service or coup.integer("on_off", 1) == 0:
                continue
            ends = topo.ends.get(coup.oid, {})
            a, b = ends.get(0), ends.get(1)
            if a is None or b is None or not (a.closed and b.closed):
                continue
            if (
                a.terminal in topo.dropped_terminals
                or b.terminal in topo.dropped_terminals
            ):
                continue
            uf.union(a.terminal, b.terminal)
            topo.couplers_closed += 1

    members: dict[str, list[str]] = defaultdict(list)
    for tid in terminals:
        if tid in topo.dropped_terminals:
            continue
        key = uf.find(tid)
        topo.group_of[tid] = key
        members[key].append(tid)
    topo.members = dict(members)
    return topo


def islands(buses: set[str], edges: list[tuple[str, str]]) -> dict[str, str]:
    """Connected components: bus key -> component representative."""
    uf = UnionFind()
    for bus in buses:
        uf.add(bus)
    for a, b in edges:
        if a in buses and b in buses:
            uf.union(a, b)
    return {bus: uf.find(bus) for bus in buses}
