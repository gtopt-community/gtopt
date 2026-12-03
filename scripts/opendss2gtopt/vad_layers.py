# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Voltage-level layering of a VAD network for the decomposed study.

Real distribution systems (e.g. a metropolitan area) have **radial LV
(BT) feeders** -- and radial MV (MT) feeders where they exist -- below a
**meshed MV + HV (MT + AT) network**.  The decomposition follows the
voltage levels:

* **subproblems** = the radial subtrees, each reduced to its *head
  equivalent* at its head bus (the LV side of the MV/LV transformer, or
  the head of a radial MV feeder);
* **upstream** = everything else, solved together as one network (the
  meshed MV + HV grid with its substations), with the equivalents
  attached at the head buses.

Which subtrees are decomposed is an input, not hard-coded
(:func:`select_heads`): explicit head buses, or automatic -- every
topmost radial subtree whose buses are all at or below ``max_kv``.

:func:`split_planning` cuts one whole-network planning (gtopt JSON, or
OpenDSS through :func:`network_planning`) into the
:class:`~opendss2gtopt.vad_decomp.UpstreamNet` and the feeder cases.
:func:`load_upstream` reads a stand-alone upstream network (gtopt JSON
or OpenDSS) to which separately built feeders are attached by name.
:func:`meshed_example_dss` writes a small synthetic MV ring + HV
triangle with radial LV feeders (tests and the docs example).
"""

from __future__ import annotations

import copy
import json
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .convert import build_planning
from .dss_parser import DssParser, parse_dss
from .network import build_network
from .vad_decomp import (
    BIG,
    SOURCE,
    DecompOptions,
    FeederCase,
    FeederSpec,
    UpstreamNet,
    attach_head,
    prepare_planning,
)

_BUS_KEYS = ("bus", "bus_a", "bus_b")
_REF_KEYS = ("generator", "battery", "demand", "line")


@dataclass
class Topology:
    """Spanning tree of a gtopt system from its reference bus.

    The graph is the *simple* bus graph (parallel lines, e.g. expansion
    circuits, collapse to one edge).  ``parent[b]`` is the tree parent
    of ``b``; ``bridge[b]`` says whether the edge to the parent is a
    bridge (its removal splits ``b``'s subtree off); ``radial[b]``
    whether that subtree is a tree; ``max_kv[b]`` its highest voltage.
    """

    root: str
    parent: dict[str, str | None]
    children: dict[str, list[str]]
    bridge: dict[str, bool] = field(default_factory=dict)
    radial: dict[str, bool] = field(default_factory=dict)
    max_kv: dict[str, float] = field(default_factory=dict)
    loads: dict[str, int] = field(default_factory=dict)

    def subtree(self, bus: str) -> list[str]:
        """Buses of the subtree of *bus* (preorder, *bus* first)."""
        out, stack = [], [bus]
        while stack:
            b = stack.pop()
            out.append(b)
            stack.extend(reversed(self.children[b]))
        return out


def reference_bus(system: dict[str, Any]) -> str:
    """The slack bus: the one with ``reference_theta``, else the first."""
    for b in system["bus_array"]:
        if "reference_theta" in b or "reference_voltage" in b:
            return str(b["name"])
    return str(system["bus_array"][0]["name"])


def topology(system: dict[str, Any]) -> Topology:
    """DFS tree, bridges and per-subtree properties (iterative)."""
    names = [str(b["name"]) for b in system["bus_array"]]
    kv = {str(b["name"]): float(b.get("voltage", 0.0)) for b in system["bus_array"]}
    adj: dict[str, set[str]] = {n: set() for n in names}
    for ln in system.get("line_array", []):
        a, b = str(ln["bus_a"]), str(ln["bus_b"])
        if a != b:
            adj[a].add(b)
            adj[b].add(a)
    nload: dict[str, int] = dict.fromkeys(names, 0)
    for d in system.get("demand_array", []):
        nload[str(d["bus"])] = nload.get(str(d["bus"]), 0) + 1
    root = reference_bus(system)
    parent: dict[str, str | None] = {root: None}
    children: dict[str, list[str]] = {n: [] for n in names}
    disc: dict[str, int] = {root: 0}
    low: dict[str, int] = {root: 0}
    order = [root]
    stack: list[tuple[str, list[str]]] = [(root, sorted(adj[root]))]
    while stack:
        node, todo = stack[-1]
        if todo:
            nxt = todo.pop()
            if nxt not in disc:
                parent[nxt] = node
                children[node].append(nxt)
                disc[nxt] = low[nxt] = len(order)
                order.append(nxt)
                stack.append((nxt, sorted(adj[nxt])))
            elif nxt != parent[node]:
                low[node] = min(low[node], disc[nxt])
            continue
        stack.pop()
        p = parent[node]
        if p is not None:
            low[p] = min(low[p], low[node])
    topo = Topology(root=root, parent=parent, children=children)
    # bottom-up subtree aggregates (reverse preorder)
    edges: dict[str, int] = {}  # simple edges with both ends in the subtree
    size: dict[str, int] = {}
    for n in reversed(order):
        size[n] = 1 + sum(size[c] for c in children[n])
        topo.max_kv[n] = max([kv[n]] + [topo.max_kv[c] for c in children[n]])
        topo.loads[n] = nload.get(n, 0) + sum(topo.loads[c] for c in children[n])
        p = parent[n]
        topo.bridge[n] = p is not None and low[n] > disc[p]
        # neighbours of n but the parent: inside the subtree when the
        # parent edge is a bridge.  A tree edge is counted once (from
        # its upper end), an edge closing a loop twice.
        deg = len(adj[n]) - (1 if p is not None else 0)
        edges[n] = deg + sum(edges[c] for c in children[n])
    for n in order:
        topo.radial[n] = topo.bridge.get(n, False) and edges[n] == size[n] - 1
    return topo


def select_heads(
    system: dict[str, Any],
    *,
    heads: list[str] | None = None,
    max_kv: float | None = None,
) -> list[str]:
    """The head buses of the subtrees to decompose.

    Explicit *heads* are validated (their subtree must split off at a
    bridge and be radial); with *max_kv* every **topmost** radial
    subtree with all buses at or below ``max_kv`` kV and at least one
    load is selected.
    """
    topo = topology(system)
    if heads is not None:
        for h in heads:
            if h not in topo.parent:
                raise ValueError(f"head bus '{h}' is not in the network")
            if h == topo.root or not topo.bridge[h]:
                raise ValueError(f"bus '{h}' does not split off at a single branch")
            if not topo.radial[h]:
                raise ValueError(f"the subtree below '{h}' is meshed, not radial")
        return list(heads)
    if max_kv is None:
        raise ValueError("give the head buses or max_kv")
    out: list[str] = []
    stack = [topo.root]
    while stack:
        n = stack.pop()
        if (
            n != topo.root
            and topo.radial[n]
            and topo.max_kv[n] <= max_kv + 1e-9
            and topo.loads[n] > 0
        ):
            out.append(n)
            continue
        stack.extend(reversed(topo.children[n]))
    return out


def feeder_tag(head: str) -> str:
    """A name-safe feeder tag from its head bus."""
    return "f_" + re.sub(r"[^A-Za-z0-9_]", "_", head)


def _owned(system: dict[str, Any], buses: set[str]) -> dict[str, list[int]]:
    """Indices, per array, of the elements living on *buses*.

    An element with bus fields belongs to the set when all of them are
    in it; one without (a profile) follows the element it refers to.
    """
    out: dict[str, list[int]] = {}
    names: set[str] = set(buses)
    later: list[tuple[str, int, dict[str, Any]]] = []
    for key, arr in system.items():
        if not isinstance(arr, list) or key == "bus_array":
            continue
        for i, el in enumerate(arr):
            refs = [str(el[k]) for k in _BUS_KEYS if isinstance(el.get(k), str)]
            if refs:
                if all(r in buses for r in refs):
                    out.setdefault(key, []).append(i)
                    names.add(str(el.get("name", "")))
            else:
                later.append((key, i, el))
    for key, i, el in later:
        refs = [str(el[k]) for k in _REF_KEYS if isinstance(el.get(k), str)]
        if refs and all(r in names for r in refs):
            out.setdefault(key, []).append(i)
    return out


def split_planning(
    planning: dict[str, Any],
    opt: DecompOptions,
    heads: list[str],
    *,
    model: str = "kirchhoff",
    fix_head_voltage: bool = False,
) -> tuple[UpstreamNet, list[FeederCase]]:
    """Cut a whole-network planning into the upstream and the feeders.

    Each head's subtree (head bus included) becomes a feeder case with
    its head equivalent (:func:`~opendss2gtopt.vad_decomp.attach_head`,
    no re-basing); the rest -- with a bare copy of every head bus, where
    the equivalent attaches -- is the upstream network.
    """
    system = planning["system"]
    topo = topology(system)
    select_heads(system, heads=heads)  # validates
    by_name = {str(b["name"]): b for b in system["bus_array"]}
    taken: set[str] = set()
    cases: list[FeederCase] = []
    attach: dict[str, str] = {}
    owned_all: dict[str, set[int]] = {}
    for h in heads:
        sub = topo.subtree(h)
        busset = set(sub)
        owned = _owned(system, busset)
        fsys: dict[str, Any] = {"name": feeder_tag(h)}
        bus_array = [copy.deepcopy(by_name[b]) for b in sub]
        for b in bus_array:
            for k in ("reference_theta", "reference_voltage"):
                b.pop(k, None)
        fsys["bus_array"] = bus_array
        for key, idx in owned.items():
            fsys[key] = [copy.deepcopy(system[key][i]) for i in idx]
            owned_all.setdefault(key, set()).update(idx)
        gens = fsys.setdefault("generator_array", [])
        gens.append(
            {
                "uid": max([int(g["uid"]) for g in gens] + [0]) + 1,
                "name": SOURCE,
                "bus": h,
                "pmin": 0.0,
                "pmax": BIG,
                "qmin": -BIG,
                "qmax": BIG,
                "gcost": opt.price(),
                "type": "import",
            }
        )
        fsys.setdefault("demand_array", [])
        fpl = {
            "options": copy.deepcopy(planning["options"]),
            "simulation": copy.deepcopy(planning["simulation"]),
            "system": fsys,
        }
        tag = feeder_tag(h)
        cases.append(attach_head(tag, fpl, opt))
        attach[tag] = h
        if taken & busset:
            raise ValueError(f"the subtree of '{h}' overlaps another feeder")
        taken.update(b for b in sub if b != h)
    usys: dict[str, Any] = {"name": f"{system.get('name', 'net')}_upstream"}
    usys["bus_array"] = [
        copy.deepcopy(b) for b in system["bus_array"] if b["name"] not in taken
    ]
    for key, arr in system.items():
        if not isinstance(arr, list) or key == "bus_array":
            continue
        drop = owned_all.get(key, set())
        usys[key] = [copy.deepcopy(e) for i, e in enumerate(arr) if i not in drop]
    net = UpstreamNet(
        system=usys,
        attach=attach,
        default_bus=heads[0] if heads else topo.root,
        model=model,
        fix_head_voltage=fix_head_voltage,
    )
    return net, cases


def network_planning(spec: FeederSpec, opt: DecompOptions) -> dict[str, Any]:
    """The whole-network VAD planning of an OpenDSS circuit.

    LinDistFlow, VAD candidates on every line, the class load shape and
    the time grid -- the same preparation as a single feeder, with the
    circuit's own source impedance kept.
    """
    return prepare_planning(spec, opt, source_impedance=True)


def load_upstream(
    path: Path,
    attach: dict[str, str],
    *,
    model: str = "kirchhoff",
    fix_head_voltage: bool = False,
) -> UpstreamNet:
    """A stand-alone upstream network: gtopt JSON (planning or system)
    or an OpenDSS circuit; the feeders attach at ``attach[tag]``."""
    if path.suffix.lower() == ".json":
        data = json.loads(path.read_text(encoding="utf-8"))
        system = data.get("system", data)
        mo = data.get("options", {}).get("model_options")
    else:
        net = build_network(parse_dss(path))
        pl = build_planning(
            net, network_model="lindistflow", time_mode="daily", export_sink=True
        )
        system, mo = pl["system"], None
    names = {str(b["name"]) for b in system["bus_array"]}
    missing = sorted(set(attach.values()) - names)
    if missing:
        raise ValueError(f"attachment buses not in the upstream: {', '.join(missing)}")
    system.setdefault("demand_array", [])
    return UpstreamNet(
        system=system,
        attach=dict(attach),
        default_bus=next(iter(attach.values()), reference_bus(system)),
        model=model,
        fix_head_voltage=fix_head_voltage,
        model_options={
            k: v for k, v in (mo or {}).items() if k not in ("network_model",)
        }
        or None,
    )


def meshed_example_dss(
    *, lv_per_mv: int = 2, lv_buses: int = 4, kw: float = 120.0, seed: int = 1
) -> str:
    """A small MV ring + HV triangle with radial LV feeders (synthetic).

    66 kV source ``grid`` meshed with two HV substations ``hv1``/``hv2``
    (triangle), each feeding a 13.2 kV MV ring ``mv1..mv4`` through a
    66/13.2 kV transformer; *lv_per_mv* 13.2/0.4 kV transformers per MV
    bus feed radial LV feeders of *lv_buses* buses each, *kw* per bus.
    """
    import random  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    rng = random.Random(seed)  # noqa: S311 (not cryptographic)
    out = [
        "Clear",
        "New Circuit.mesh basekv=66 pu=1.02 bus1=grid MVAsc3=2000 MVAsc1=1800",
        "New LineCode.at nphases=3 r1=0.17 x1=0.40 r0=0.5 x0=1.2 c1=0 c0=0 "
        "units=km normamps=600",
        "New LineCode.mt nphases=3 r1=0.20 x1=0.35 r0=0.6 x0=1.1 c1=0 c0=0 "
        "units=km normamps=400",
        "New LineCode.bt nphases=3 r1=0.30 x1=0.08 r0=0.9 x0=0.3 c1=0 c0=0 "
        "units=km normamps=300",
        "New Line.at1 bus1=grid bus2=hv1 linecode=at length=12 units=km",
        "New Line.at2 bus1=grid bus2=hv2 linecode=at length=15 units=km",
        "New Line.at3 bus1=hv1 bus2=hv2 linecode=at length=8 units=km",
        "New Transformer.tr1 phases=3 windings=2 buses=[hv1, mv1] kVs=[66 13.2] "
        "kVAs=[10000 10000] XHL=10 %R=0.5",
        "New Transformer.tr2 phases=3 windings=2 buses=[hv2, mv3] kVs=[66 13.2] "
        "kVAs=[10000 10000] XHL=10 %R=0.5",
    ]
    ring = ["mv1", "mv2", "mv3", "mv4"]
    for i, a in enumerate(ring):
        b = ring[(i + 1) % len(ring)]
        out.append(
            f"New Line.mt{i + 1} bus1={a} bus2={b} linecode=mt length=3 units=km"
        )
    for mv in ring:
        for j in range(lv_per_mv):
            head = f"{mv}_lv{j + 1}"
            out.append(
                f"New Transformer.{head}_tr phases=3 windings=2 buses=[{mv}, {head}] "
                "kVs=[13.2 0.4] kVAs=[630 630] XHL=4 %R=1"
            )
            prev = head
            for k in range(1, lv_buses):
                bus = f"{head}_{k}"
                length = round(rng.uniform(0.03, 0.08), 4)
                out.append(
                    f"New Line.{bus} bus1={prev} bus2={bus} linecode=bt "
                    f"length={length} units=km"
                )
                out.append(
                    f"New Load.{bus} bus1={bus} phases=3 kV=0.4 kW={kw:g} pf=0.95 "
                    "model=1"
                )
                prev = bus
    out += ["Set VoltageBases=[66, 13.2, 0.4]", "CalcVoltageBases", "Solve"]
    return "\n".join(out) + "\n"


def meshed_example_spec(**kw: Any) -> FeederSpec:
    """:func:`meshed_example_dss` as a :class:`FeederSpec` (shape residential)."""
    net = build_network(DssParser().parse_text(meshed_example_dss(**kw)))
    return FeederSpec(tag="mesh", net=net, shape="residential")
