# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Radial MV feeder trees from transformer points and a street graph.

The SEC transformer layer gives, per distribution transformer, the pole
coordinates, the kVA and the feeder id, but no conductor segments.  Per
feeder the MV route is reconstructed as an (approximate, Mehlhorn) Steiner
tree that joins the feeder head and the feeder's transformers over a
candidate graph made of

* the street graph (MV lines in towns run along streets), and
* straight links between nearby transformers (k nearest neighbours),
  penalised by ``street_penalty`` when both ends sit on a street, so that
  in town the route prefers the streets and in the open country it runs
  straight from pole to pole, as rural lines do.

The tree is pruned of non-terminal leaves, rooted at the head (radial
operation) and its degree-2 junctions are contracted into segments.
"""

from __future__ import annotations

import itertools
import math
from collections.abc import Iterable, Sequence
from dataclasses import dataclass, field

import networkx as nx
import numpy as np
from networkx.algorithms.approximation import steiner_tree
from scipy.spatial import cKDTree

from gridrecon2gtopt.geo import LocalProjection, iter_linestrings

#: OSM highway values never used as an MV route.
EXCLUDED_HIGHWAYS = frozenset(
    {"proposed", "construction", "abandoned", "razed", "platform"}
)


@dataclass(frozen=True)
class Terminal:
    """A point the feeder must reach (an MV/LV transformer)."""

    uid: str
    x: float
    y: float
    kva: float
    customers: float = 0.0


@dataclass(frozen=True)
class TreeParams:
    """Knobs of the candidate graph."""

    snap_max_m: float = 120.0  # a terminal farther than this from a street is rural
    knn: int = 6  # straight links per terminal
    street_penalty: float = (
        1.6  # weight factor of a straight link between two street points
    )
    margin_m: float = 600.0  # street graph clipped to the feeder bbox + margin
    #: street components without any terminal: "drop" them before the
    #: components are joined (fast; they can only act as bridges), or
    #: "keep" them (the old behaviour, quadratic in the component count)
    street_islands: str = "drop"


@dataclass
class FeederTree:
    """Radial tree of one feeder: nodes with coordinates, parent->child edges."""

    feeder: str
    head: str
    xy: dict[str, tuple[float, float]] = field(default_factory=dict)
    kva: dict[str, float] = field(default_factory=dict)  # terminal kVA per node
    customers: dict[str, float] = field(default_factory=dict)
    edges: list[tuple[str, str, float]] = field(
        default_factory=list
    )  # (parent, child, m)

    @property
    def length_km(self) -> float:
        """Route length [km]."""
        return sum(e[2] for e in self.edges) / 1000.0

    def downstream_kva(self) -> dict[str, float]:
        """kVA fed through each node (its own plus its subtree)."""
        children: dict[str, list[str]] = {}
        for a, b, _ in self.edges:
            children.setdefault(a, []).append(b)
        out: dict[str, float] = {}
        stack: list[tuple[str, bool]] = [(self.head, False)]
        while stack:
            n, done = stack.pop()
            if done:
                out[n] = self.kva.get(n, 0.0) + sum(out[c] for c in children.get(n, []))
            else:
                stack.append((n, True))
                stack.extend((c, False) for c in children.get(n, []))
        return out

    def depth_km(self) -> dict[str, float]:
        """Route distance [km] from the head to each node."""
        dist = {self.head: 0.0}
        for a, b, m in self.edges:  # edges are stored in BFS order
            dist[b] = dist[a] + m / 1000.0
        return dist


def street_graph(
    features: list[dict],  # GeoJSON features
    proj: LocalProjection,
    *,
    excluded: frozenset[str] = EXCLUDED_HIGHWAYS,
) -> nx.Graph:
    """Undirected street graph; nodes keyed by rounded coordinates."""
    g = nx.Graph()
    for coords, props in iter_linestrings(features):
        if str(props.get("highway", "")) in excluded:
            continue
        keys = []
        for lon, lat in coords:
            key = f"s{lon:.7f},{lat:.7f}"
            if key not in g:
                x, y = proj.xy(lon, lat)
                g.add_node(key, x=float(x), y=float(y))
            keys.append(key)
        for a, b in itertools.pairwise(keys):
            if a == b:
                continue
            ax, ay = g.nodes[a]["x"], g.nodes[a]["y"]
            bx, by = g.nodes[b]["x"], g.nodes[b]["y"]
            d = math.hypot(ax - bx, ay - by)
            g.add_edge(a, b, length=d, w=d)
    return g


def _clip(g: nx.Graph, xs: np.ndarray, ys: np.ndarray, margin: float) -> nx.Graph:
    x0, x1 = xs.min() - margin, xs.max() + margin
    y0, y1 = ys.min() - margin, ys.max() + margin
    keep = [
        n for n, d in g.nodes(data=True) if x0 <= d["x"] <= x1 and y0 <= d["y"] <= y1
    ]
    # Built in the street graph's own order: ``g.subgraph(keep)`` iterates
    # its node filter, a set, so node / edge order followed the per-process
    # string hash and so did the Steiner tie-breaks.
    inside = set(keep)
    out = nx.Graph()
    out.add_nodes_from((n, g.nodes[n]) for n in keep)
    out.add_edges_from(
        (a, b, dict(d)) for a, b, d in g.edges(keep, data=True) if b in inside
    )
    return out


def _drop_islands(g: nx.Graph, terminals: set[str]) -> None:
    """Remove the connected components that hold no terminal."""
    for comp in list(nx.connected_components(g)):
        if terminals.isdisjoint(comp):
            g.remove_nodes_from(comp)


def _connect_components(g: nx.Graph) -> None:
    """Join the components with straight links (MST over component gaps).

    Components and their nodes are ordered (largest first, then by node
    name): ``nx.connected_components`` yields sets, whose order follows the
    per-process string hash, so the joins (and the case) changed from run
    to run.
    """
    comps = sorted(
        (sorted(c, key=str) for c in nx.connected_components(g)),
        key=lambda c: (-len(c), str(c[0])),
    )
    while len(comps) > 1:
        main = comps[0]
        mxy = np.array([(g.nodes[n]["x"], g.nodes[n]["y"]) for n in main])
        tree = cKDTree(mxy)
        gaps = []
        for ci, comp in enumerate(comps[1:], start=1):
            cxy = np.array([(g.nodes[n]["x"], g.nodes[n]["y"]) for n in comp])
            d, idx = tree.query(cxy)
            j = int(np.argmin(d))
            gaps.append((float(d[j]), ci, comp[j], main[int(idx[j])]))
        dist, ci, a, b = min(gaps, key=lambda t: t[0])
        g.add_edge(a, b, length=dist, w=dist)
        comps[0] = main + comps[ci]
        del comps[ci]


def _steiner(g: nx.Graph, term_ids: Sequence[str]) -> nx.Graph:
    """Steiner tree (Mehlhorn) + MST of *g* over *term_ids*, reproducible.

    networkx keeps node sets inside the Steiner and MST algorithms, so with
    string labels the tie-break between equal-weight routes (co-located
    transformers at distance 0) followed the per-process string hash and
    the case changed from run to run.  The algorithms run on integer
    labels (insertion order; ints hash to themselves) and the result is
    mapped back.
    """
    gi = nx.convert_node_labels_to_integers(g, label_attribute="label")
    index = {d["label"]: i for i, d in gi.nodes(data=True)}
    st = steiner_tree(gi, [index[t] for t in term_ids], weight="w", method="mehlhorn")
    st = nx.minimum_spanning_tree(st, weight="w")
    out = nx.relabel_nodes(st, {i: gi.nodes[i]["label"] for i in st.nodes})
    for n in out.nodes:
        out.nodes[n].pop("label", None)
    return out


def build_feeder_tree(
    feeder: str,
    head_xy: tuple[float, float],
    terminals: Sequence[Terminal],
    streets: nx.Graph | None,
    params: TreeParams | None = None,
) -> FeederTree:
    """Radial route of one feeder (see the module docstring)."""
    params = params or TreeParams()
    head = f"head:{feeder}"
    pts = [(head, head_xy[0], head_xy[1])] + [(t.uid, t.x, t.y) for t in terminals]
    xs = np.array([p[1] for p in pts])
    ys = np.array([p[2] for p in pts])
    g = (
        _clip(streets, xs, ys, params.margin_m)
        if streets is not None and streets.number_of_nodes()
        else nx.Graph()
    )
    on_street: set[str] = set()
    has_streets = g.number_of_nodes() > 0
    snodes = list(g.nodes)
    d = np.full(len(pts), np.inf)
    idx = np.zeros(len(pts), dtype=int)
    if has_streets:
        sxy = np.array([(g.nodes[n]["x"], g.nodes[n]["y"]) for n in snodes])
        d, idx = cKDTree(sxy).query(np.column_stack([xs, ys]))
    for i, (uid, x, y) in enumerate(pts):
        g.add_node(uid, x=float(x), y=float(y))
        if d[i] <= params.snap_max_m:
            g.add_edge(uid, snodes[int(idx[i])], length=float(d[i]), w=float(d[i]))
            on_street.add(uid)
    k = min(params.knn + 1, len(pts))
    if k > 1:
        ptree = cKDTree(np.column_stack([xs, ys]))
        dd, ii = ptree.query(np.column_stack([xs, ys]), k=k)
        for i, pt in enumerate(pts):
            for dist, j in zip(np.atleast_1d(dd[i])[1:], np.atleast_1d(ii[i])[1:]):
                a, b = pt[0], pts[int(j)][0]
                both = a in on_street and b in on_street
                w = float(dist) * (params.street_penalty if both else 1.0)
                if not g.has_edge(a, b) or g.edges[a, b]["w"] > w:
                    g.add_edge(a, b, length=float(dist), w=w)
    if params.street_islands == "drop":
        _drop_islands(g, {p[0] for p in pts})
    elif params.street_islands != "keep":
        raise ValueError(
            f"street_islands must be 'drop' or 'keep', got {params.street_islands!r}"
        )
    _connect_components(g)
    term_ids = [p[0] for p in pts]
    if len(term_ids) == 1:
        st = nx.Graph()
        st.add_node(head)
    else:
        st = _steiner(g, term_ids)
    # prune non-terminal leaves
    terms = set(term_ids)
    leaves = [n for n in st.nodes if st.degree(n) <= 1 and n not in terms]
    while leaves:
        st.remove_nodes_from(leaves)
        leaves = [n for n in st.nodes if st.degree(n) <= 1 and n not in terms]
    return _contract(feeder, head, st, g, terminals)


def _contract(
    feeder: str,
    head: str,
    st: nx.Graph,
    g: nx.Graph,
    terminals: Iterable[Terminal],
) -> FeederTree:
    """Root at the head and merge degree-2 junctions into segments."""
    kva = {t.uid: t.kva for t in terminals}
    cust = {t.uid: t.customers for t in terminals}
    keep = {n for n in st.nodes if n in kva or n == head or st.degree(n) != 2}
    tree = FeederTree(feeder=feeder, head=head)
    tree.xy[head] = (g.nodes[head]["x"], g.nodes[head]["y"])
    # BFS from the head over kept nodes, walking through degree-2 chains
    seen = {head}
    queue = [head]
    while queue:
        a = queue.pop(0)
        for nb in st.neighbors(a):
            if nb in seen:
                continue
            prev, cur, length = a, nb, st.edges[a, nb]["length"]
            seen.add(cur)
            while cur not in keep:
                nxt = next(n for n in st.neighbors(cur) if n != prev)
                length += st.edges[cur, nxt]["length"]
                prev, cur = cur, nxt
                seen.add(cur)
            tree.xy[cur] = (g.nodes[cur]["x"], g.nodes[cur]["y"])
            tree.edges.append((a, cur, float(length)))
            queue.append(cur)
    for n in tree.xy:
        if n in kva:
            tree.kva[n] = kva[n]
            tree.customers[n] = cust[n]
    return tree
