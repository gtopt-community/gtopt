# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Two-terminal equivalent of a network corridor.

A case line between bars A and B stands for the reference elements
that connect the reference buses of A with those of B *without passing
through any other bar of the case* (the reduced model keeps a bar at
every node it represents).  :func:`two_terminal` takes the reference
branches, the terminal bus sets and the buses of the other bars,
and returns

* the series impedance ``Z = V_A / I`` with A fed 1 p.u. and B grounded
  (complex nodal solve: series, parallel and meshed corridors alike);
* the transfer capacity of the corridor under DC flow: ``min_k
  rate_k / |f_k|`` for a unit A -> B transfer (the first element to
  reach its rating; KVL-consistent, unlike a max-flow bound);
* the same with a second rating set (``alt_rate``: transformer nominal
  / ONAN capacity) and the N-1 capacity (every element carrying >= 5 %
  of the transfer removed in turn);
* the flow-weighted length of the lines of the corridor (per-km checks).
"""

from __future__ import annotations

import math
from collections import defaultdict, deque
from collections.abc import Hashable, Iterable
from dataclasses import dataclass, field

import numpy as np
from scipy.sparse import csr_matrix
from scipy.sparse.linalg import spsolve

#: Floor of a branch impedance [p.u.] (zero-impedance ties).
Z_FLOOR = 1e-5
#: Elements carrying at least this share of the transfer are "in" the corridor.
FLOW_SHARE_MIN = 0.05


@dataclass(frozen=True)
class Branch:
    """One reference branch (p.u. on 100 MVA, ratings in MVA)."""

    key: Hashable
    name: str
    a: Hashable
    b: Hashable
    r: float
    x: float
    rate: float | None = None
    alt_rate: float | None = None
    length_km: float | None = None
    kind: str = "line"


@dataclass
class Equivalent:
    """Two-terminal equivalent of a corridor."""

    r: float
    x: float
    cap: float | None
    cap_alt: float | None
    cap_n1: float | None
    length_km: float | None
    elements: list[tuple[str, float]] = field(
        default_factory=list
    )  # (name, flow share)
    kinds: set[str] = field(default_factory=set)
    n_nodes: int = 0

    @property
    def n_elements(self) -> int:
        return len(self.elements)


def _component(
    adj: dict[Hashable, list[int]], branches: list[Branch], start: Hashable
) -> set[Hashable]:
    seen = {start}
    todo = deque([start])
    while todo:
        u = todo.popleft()
        for k in adj[u]:
            br = branches[k]
            v = br.b if br.a == u else br.a
            if v not in seen:
                seen.add(v)
                todo.append(v)
    return seen


def _relabel(
    branches: Iterable[Branch],
    terms_a: set[Hashable],
    terms_b: set[Hashable],
    exclude: set[Hashable],
) -> list[Branch]:
    def lab(n: Hashable) -> Hashable:
        if n in terms_a:
            return ("__A__",)
        if n in terms_b:
            return ("__B__",)
        return n

    out = []
    for br in branches:
        a, b = lab(br.a), lab(br.b)
        if a == b or a in exclude or b in exclude:
            continue
        out.append(
            Branch(
                br.key,
                br.name,
                a,
                b,
                br.r,
                br.x,
                br.rate,
                br.alt_rate,
                br.length_km,
                br.kind,
            )
        )
    return out


def _solve(
    nodes: list[Hashable],
    branches: list[Branch],
    src: Hashable,
    sink: Hashable,
    dc: bool,
) -> np.ndarray:
    """Node potentials for 1 p.u. injected at ``src`` and ``sink`` grounded."""
    idx = {n: i for i, n in enumerate(n for n in nodes if n != sink)}
    rows: list[int] = []
    cols: list[int] = []
    vals: list[complex] = []
    for br in branches:
        z = complex(0.0 if dc else br.r, br.x)
        if abs(z) < Z_FLOOR:
            z = complex(0.0, Z_FLOOR)
        y = 1.0 / z
        ia, ib = idx.get(br.a), idx.get(br.b)
        for i, j, v in ((ia, ia, y), (ib, ib, y), (ia, ib, -y), (ib, ia, -y)):
            if i is not None and j is not None:
                rows.append(i)
                cols.append(j)
                vals.append(v)
    n = len(idx)
    mat = csr_matrix((np.array(vals, dtype=complex), (rows, cols)), shape=(n, n))
    rhs = np.zeros(n, dtype=complex)
    rhs[idx[src]] = 1.0
    sol = spsolve(mat.tocsc(), rhs) if n > 1 else rhs / mat[0, 0]
    full = np.zeros(len(nodes), dtype=complex)
    pos = {n: i for i, n in enumerate(nodes)}
    for n_, i in idx.items():
        full[pos[n_]] = np.atleast_1d(sol)[i]
    return full


def _flows(
    nodes: list[Hashable], branches: list[Branch], src: Hashable, sink: Hashable
) -> list[float]:
    theta = _solve(nodes, branches, src, sink, dc=True)
    pos = {n: i for i, n in enumerate(nodes)}
    out = []
    for br in branches:
        x = br.x if abs(br.x) >= Z_FLOOR else Z_FLOOR
        out.append(float(((theta[pos[br.a]] - theta[pos[br.b]]) / complex(0, x)).real))
    return out


def _cap(branches: list[Branch], flows: list[float], alt: bool) -> float | None:
    caps = []
    for br, f in zip(branches, flows, strict=True):
        rate = (br.alt_rate if br.alt_rate else br.rate) if alt else br.rate
        if abs(f) >= 1e-6 and rate and rate > 0:
            caps.append(rate / abs(f))
    return min(caps) if caps else None


def _connected(
    branches: list[Branch], a: Hashable, b: Hashable
) -> list[Hashable] | None:
    adj: dict[Hashable, list[int]] = defaultdict(list)
    for k, br in enumerate(branches):
        adj[br.a].append(k)
        adj[br.b].append(k)
    if a not in adj or b not in adj:
        return None
    comp = _component(adj, branches, a)
    return sorted(comp, key=repr) if b in comp else None


def two_terminal(
    branches: Iterable[Branch],
    terms_a: set[Hashable],
    terms_b: set[Hashable],
    exclude: Iterable[Hashable] = (),
    n1: bool = True,
) -> Equivalent | None:
    """Equivalent of the corridor between two terminal bus sets, or
    ``None`` when B is not reachable from A without crossing ``exclude``
    (or the sets overlap: same bus)."""
    if not terms_a or not terms_b or terms_a & terms_b:
        return None
    src, sink = ("__A__",), ("__B__",)
    brs = _relabel(branches, terms_a, terms_b, set(exclude) - terms_a - terms_b)
    comp = _connected(brs, src, sink)
    if comp is None:
        return None
    keep = set(comp)
    brs = [br for br in brs if br.a in keep]
    volt = _solve(comp, brs, src, sink, dc=False)
    z = volt[comp.index(src)]
    flows = _flows(comp, brs, src, sink)
    in_corr = [
        (br, f) for br, f in zip(brs, flows, strict=True) if abs(f) >= FLOW_SHARE_MIN
    ]
    cap_n1 = None
    if n1:
        cap_n1 = _n1(comp, brs, flows, src, sink)
    length = sum(
        br.length_km * abs(f) for br, f in in_corr if br.length_km and br.kind == "line"
    )
    return Equivalent(
        r=float(z.real),
        x=float(z.imag),
        cap=_cap(brs, flows, alt=False),
        cap_alt=_cap(brs, flows, alt=True),
        cap_n1=cap_n1,
        length_km=length or None,
        elements=sorted(
            ((br.name, round(abs(f), 3)) for br, f in in_corr), key=lambda t: -t[1]
        ),
        kinds={br.kind for br, _ in in_corr},
        n_nodes=len(comp),
    )


def _n1(
    nodes: list[Hashable],
    brs: list[Branch],
    flows: list[float],
    src: Hashable,
    sink: Hashable,
) -> float | None:
    worst: float | None = None
    for k, f in enumerate(flows):
        if abs(f) < FLOW_SHARE_MIN:
            continue
        rest = brs[:k] + brs[k + 1 :]
        comp = _connected(rest, src, sink)
        if comp is None:
            return 0.0
        keep = set(comp)
        rest = [br for br in rest if br.a in keep]
        cap = _cap(rest, _flows(comp, rest, src, sink), alt=False)
        if cap is not None and (worst is None or cap < worst):
            worst = cap
    return worst


def ratio(a: float | None, b: float | None) -> float | None:
    """``a / b`` when both are usable, else ``None``."""
    if a is None or b is None or b == 0 or not math.isfinite(a) or not math.isfinite(b):
        return None
    return a / b
