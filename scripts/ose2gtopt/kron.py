# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Kron (Ward) equivalents for ``--reduce-equivalent kron``.

The corridor equivalents of :func:`ose2gtopt.reduce_plp.apply_groups`
put every line cut between two groups in parallel.  Every line inside a
group gets zero impedance.  A long path therefore loses the reactance of
the segments that fall inside a group, and the flow split (PTDF) between
the kept buses changes.

The Kron reduction eliminates the merged buses from the DC susceptance
matrix ``B`` instead:

    B_red = B_KK - B_KM B_MM^-1 B_MK

``B_red`` reproduces the full network's PTDF between the kept buses
exactly, for injections at kept buses.  An injection at a merged bus
``m`` spreads over the kept buses by the participation factors
``P = -B_KM B_MM^-1``, column ``m``.  Each column sums to 1.

* **Branches.**  Every off-diagonal ``B_red[i, j]`` is a branch with
  reactance ``1 / |B_red[i, j]|`` p.u.  A *fill-in* (no line joins its two
  groups) weaker than ``threshold * min(B_red[i, i], B_red[j, j])`` is
  dropped, unless its pair is *forced*, e.g. the pair of a PLP line, or it
  is the only path between two parts of an island.  A corridor of the
  network is never dropped by the threshold.  ``threshold = 0`` keeps
  every branch, and the reduction is then exact.
* **Corridors.**  A branch between two groups that have lines between
  them keeps the corridor equivalent's limits, losses and schedules,
  with the Kron reactance.  A branch without such lines is a fill-in
  branch: unlimited, lossless and always active.
* **Injections.**  An element at a merged bus moves to the kept bus with
  its largest participation factor.  A demand with no other element
  pointing at it is split over every kept bus holding at least
  ``min_share`` of it (renormalised).  Its ``lmax``/``lmin`` are scaled;
  its failure segments are fractions and stay as they are.
* **Resistance.**  ``resistance = "direct"`` keeps the corridor
  equivalent's resistance, the parallel of its member lines, while the
  Kron reactance also holds the series path through merged buses; the
  R/X of a stretched corridor falls and so do its losses.  Fill-in
  branches are lossless.  ``"scaled"`` multiplies a corridor's
  resistance by ``X_kron / X_direct`` (it keeps the members' R/X;
  fill-ins stay lossless).  ``"complex"`` Kron-reduces the complex
  admittance ``Y = 1 / (R + jX)`` on the same kept buses and gives each
  corridor and fill-in branch ``R = Re(1 / -Y_red[i, j])``.  ``"dcloss"``
  keeps gtopt's DC loss form ``sum_l (R_l / X_l^2) (theta_a - theta_b)^2``
  exactly for injections at kept buses: with ``T = [I; theta_m]`` (the
  merged angles follow the kept ones), ``G_red = T^T G T`` and each
  branch gets ``R = -G_red[i, j] * X_kron^2``.  In both modes a negative
  value is set to 0 and counted.  A fill-in with ``R > 0`` gets losses
  when a corridor at one of its buses has them, with that corridor's
  segments and the largest rating there as its loss envelope.
* **Limits.**  ``limits = "sum"`` applies the corridor equivalents'
  rule (``capacity``: the susceptance share by default, or the sum of
  the member limits).  ``limits = "ptdf"`` limits a corridor at the
  flow where its first member reaches its own limit.  Each member's
  share of the corridor flow comes from the full-network PTDF of a
  transfer between the two kept buses.

``B`` is built from every AC line, whatever its ``active`` schedule.
The equivalent is therefore that of the full topology.  An AC island
without a kept bus (one reached from the kept buses only over DC links)
gets one of its buses promoted to kept.
"""

from __future__ import annotations

import copy
from collections import defaultdict
from collections.abc import Collection, Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

import numpy as np
from scipy.sparse import csc_matrix, csr_matrix
from scipy.sparse.csgraph import connected_components
from scipy.sparse.linalg import splu

from gtopt_reduce_network import LinemapRow
from ose2gtopt.builder import CaseBuild
from ose2gtopt.equivalents import (
    PU_LINE_VOLTAGE,
    GroupedNetwork,
    _LineSchedules,
    _r_pu,
    _rating,
    _x_pu,
    apply_groups,
)

__all__ = [
    "KronMatrices",
    "KronReport",
    "RESISTANCE_MODES",
    "complex_kron",
    "dcloss_conductance",
    "kron_matrices",
    "reduce_with_kron",
]

#: default relative threshold below which a Kron fill-in is dropped
DEFAULT_THRESHOLD = 0.01
#: a demand share under this stays with the larger shares
DEFAULT_MIN_SHARE = 0.05
#: demand fields scaled when a demand is split
_SCALED = ("lmax", "lmin")
#: |B_red| below this is no electrical connection at all
_ZERO_B = 1e-12
#: how the Kron branches get their resistance (``--kron-resistance``)
RESISTANCE_MODES = ("direct", "complex", "dcloss", "scaled")


@dataclass
class KronMatrices:
    """``B_red`` on ``kept`` and the participation factors of ``merged``."""

    kept: list[str]
    merged: list[str]
    b_red: np.ndarray  # (K, K)
    participation: np.ndarray  # (K, M): P = -B_KM B_MM^-1
    theta_m: np.ndarray  # (M, K): theta_M = theta_m @ theta_K

    _pinv: np.ndarray | None = field(default=None, repr=False)

    def ptdf_angles(self, a: int, b: int) -> tuple[np.ndarray, np.ndarray]:
        """Angles (kept, merged) of a 1 p.u. transfer kept ``a`` -> ``b``."""
        if self._pinv is None:
            self._pinv = np.linalg.pinv(self.b_red, hermitian=True)
        theta_k = self._pinv[:, a] - self._pinv[:, b]
        return theta_k, self.theta_m @ theta_k


@dataclass
class KronReport:
    """What ``--reduce-equivalent kron`` did."""

    threshold: float
    limits: str
    resistance: str = "direct"
    branches: int = 0
    corridor_branches: int = 0
    fill_in_branches: int = 0
    forced_branches: int = 0
    #: weak branches kept: a corridor of the network, or a fill-in without
    #: which an island would split
    weak_corridors: int = 0
    weak_bridges: int = 0
    dropped_branches: int = 0
    dropped_corridors: int = 0
    #: dropped |B_red| over all off-diagonal |B_red| (0: exact)
    dropped_susceptance_share: float = 0.0
    promoted_buses: list[str] = field(default_factory=list)
    moved_elements: dict[str, int] = field(default_factory=dict)
    #: elements whose largest participation is not their nearest kept bus
    moved_off_nearest: dict[str, int] = field(default_factory=dict)
    #: mean participation of the bus an element moved to (1: no spread)
    mean_dominant_share: dict[str, float] = field(default_factory=dict)
    split_demands: int = 0
    split_demand_parts: int = 0
    #: fill-in branches given a resistance and losses (complex, dcloss)
    lossy_fill_ins: int = 0
    #: Kron branches with Re(Z) < 0 (complex) or g < 0 (dcloss), R = 0
    negative_resistance: int = 0
    #: ``--kron-fill-in-max-x``: the cap [p.u.] (None: no cap)
    fill_in_max_x: float | None = None
    #: fill-ins above the cap dropped, and their |B| share of all branches
    capped_fill_ins: int = 0
    capped_susceptance_share: float = 0.0
    #: fill-ins above the cap kept because dropping them splits an island
    capped_bridges: int = 0
    #: largest |PTDF| change of a remaining branch for a kept-bus injection,
    #: and largest |PTDF| a dropped fill-in had (0: exact)
    ptdf_max_change: float = 0.0
    ptdf_max_dropped: float = 0.0


def _ac_lines(lines: Iterable[Mapping[str, Any]]) -> list[tuple[str, str, float]]:
    """``(bus_a, bus_b, x p.u.)`` of every AC line (not DC, not a loop)."""
    out = []
    for ln in lines:
        x = _x_pu(ln)
        if x is None or ln.get("type") == "dc" or ln["bus_a"] == ln["bus_b"]:
            continue
        out.append((str(ln["bus_a"]), str(ln["bus_b"]), x))
    return out


def _susceptance(
    buses: Sequence[str], edges: Iterable[tuple[str, str, float]]
) -> csr_matrix:
    index = {b: i for i, b in enumerate(buses)}
    rows, cols, vals = [], [], []
    for a, b, x in edges:
        i, j, y = index[a], index[b], 1.0 / x
        rows += [i, j, i, j]
        cols += [i, j, j, i]
        vals += [y, y, -y, -y]
    n = len(buses)
    return csr_matrix((vals, (rows, cols)), shape=(n, n))


def promote_islands(
    buses: Sequence[str],
    edges: Sequence[tuple[str, str, float]],
    kept: Iterable[str],
) -> list[str]:
    """One bus of every AC island without a kept bus (in ``buses`` order)."""
    index = {b: i for i, b in enumerate(buses)}
    graph = _susceptance(buses, edges)
    _n, label = connected_components(graph, directed=False)
    covered = {int(label[index[k]]) for k in kept}
    out = []
    for i, bus in enumerate(buses):
        if int(label[i]) not in covered:
            covered.add(int(label[i]))
            out.append(bus)
    return out


def complex_kron(
    buses: Sequence[str],
    lines: Iterable[Mapping[str, Any]],
    kept: Sequence[str],
) -> np.ndarray:
    """``Y_red`` (K, K) of the AC lines' ``1 / (R + jX)`` on ``kept``.

    ``kept`` in the order of :attr:`KronMatrices.kept`; every AC island
    must hold a kept bus.
    """
    index = {b: i for i, b in enumerate(buses)}
    rows: list[int] = []
    cols: list[int] = []
    vals: list[complex] = []
    for ln in lines:
        x = _x_pu(ln)
        if x is None or ln.get("type") == "dc" or ln["bus_a"] == ln["bus_b"]:
            continue
        i, j = index[str(ln["bus_a"])], index[str(ln["bus_b"])]
        y = 1.0 / complex(_r_pu(ln), x)
        rows += [i, j, i, j]
        cols += [i, j, j, i]
        vals += [y, y, -y, -y]
    n = len(buses)
    ymat = csr_matrix((np.array(vals, dtype=complex), (rows, cols)), shape=(n, n))
    keep = set(kept)
    ki = [index[b] for b in kept]
    mi = [index[b] for b in buses if b not in keep]
    y_kk = ymat[ki][:, ki].toarray()
    if not mi:
        return np.asarray(y_kk)
    y_mm = csc_matrix(ymat[mi][:, mi])
    y_mk = ymat[mi][:, ki].toarray()
    return np.asarray(y_kk - ymat[ki][:, mi] @ splu(y_mm).solve(y_mk))


def dcloss_conductance(
    buses: Sequence[str],
    lines: Iterable[Mapping[str, Any]],
    km: KronMatrices,
) -> np.ndarray:
    """``G_red = T^T G T`` (K, K) of gtopt's DC loss form.

    ``G`` is the Laplacian of ``g = R / X^2`` (p.u.) of the AC lines, so
    that ``theta^T G theta = sum_l R_l f_l^2`` with ``f_l = dtheta / X_l``;
    ``T`` maps the kept angles to all angles (``theta_M = theta_m
    theta_K``).  ``theta_K^T G_red theta_K`` is then the full network's
    loss for any injection at kept buses.
    """
    index = {b: i for i, b in enumerate(buses)}
    rows: list[int] = []
    cols: list[int] = []
    vals: list[float] = []
    for ln in lines:
        x = _x_pu(ln)
        if x is None or ln.get("type") == "dc" or ln["bus_a"] == ln["bus_b"]:
            continue
        i, j = index[str(ln["bus_a"])], index[str(ln["bus_b"])]
        g = _r_pu(ln) / (x * x)
        rows += [i, j, i, j]
        cols += [i, j, j, i]
        vals += [g, g, -g, -g]
    n = len(buses)
    gmat = csr_matrix((vals, (rows, cols)), shape=(n, n))
    ki = [index[b] for b in km.kept]
    mi = [index[b] for b in km.merged]
    tmat = np.zeros((n, len(ki)))
    tmat[ki, np.arange(len(ki))] = 1.0
    if mi:
        tmat[mi, :] = km.theta_m
    g_red = tmat.T @ (gmat @ tmat)
    return np.asarray(0.5 * (g_red + g_red.T))


def _branch_resistances(
    mode: str,
    buses: Sequence[str],
    lines: Sequence[Mapping[str, Any]],
    km: KronMatrices,
) -> np.ndarray | None:
    """(K, K) resistance of every Kron branch (complex, dcloss), else None."""
    n = len(km.kept)
    out = np.zeros((n, n))
    if mode == "complex":
        y_red = complex_kron(buses, lines, km.kept)
        y = -y_red
        mask = np.abs(y) > _ZERO_B
        out[mask] = (1.0 / y[mask]).real
        return out
    if mode == "dcloss":
        g = -dcloss_conductance(buses, lines, km)
        b = -km.b_red
        mask = b > _ZERO_B
        out[mask] = g[mask] / (b[mask] * b[mask])
        return out
    return None


def kron_matrices(
    buses: Sequence[str],
    edges: Sequence[tuple[str, str, float]],
    kept: Sequence[str],
) -> KronMatrices:
    """Kron-reduce the ``B`` of ``edges`` onto ``kept``.

    Every AC island must hold a kept bus (see :func:`promote_islands`).
    """
    keep = set(kept)
    k_list = [b for b in buses if b in keep]
    m_list = [b for b in buses if b not in keep]
    bmat = _susceptance(buses, edges)
    index = {b: i for i, b in enumerate(buses)}
    ki = [index[b] for b in k_list]
    mi = [index[b] for b in m_list]
    b_kk = bmat[ki][:, ki].toarray()
    if not mi:
        return KronMatrices(
            k_list, m_list, b_kk, np.zeros((len(ki), 0)), np.zeros((0, len(ki)))
        )
    b_mm = csc_matrix(bmat[mi][:, mi])
    b_mk = bmat[mi][:, ki].toarray()
    # theta_M = -B_MM^-1 B_MK theta_K
    theta_m = -splu(b_mm).solve(b_mk)
    b_red = b_kk + bmat[ki][:, mi] @ theta_m
    b_red = 0.5 * (b_red + b_red.T)
    return KronMatrices(k_list, m_list, b_red, theta_m.T.copy(), theta_m)


def _demand_refs(system: Mapping[str, Any]) -> set[str]:
    """Names/uids of demands that another element points at."""
    refs: set[str] = set()
    for arr, items in system.items():
        if arr == "demand_array" or not isinstance(items, list):
            continue
        for item in items:
            if not isinstance(item, dict):
                continue
            for key, val in item.items():
                if "demand" in key and isinstance(val, (str, int)):
                    refs.add(str(val))
    return refs


def _split_demand(
    build: CaseBuild,
    dem: dict[str, Any],
    parts: Sequence[tuple[str, float]],
    next_uid: int,
) -> list[dict[str, Any]]:
    """``dem`` keeps ``parts[0]``; returns its copies for the other parts."""
    orig = copy.deepcopy(dem)
    uid = int(orig["uid"])
    copies: list[tuple[dict[str, Any], float]] = []
    for n, (bus, share) in enumerate(parts):
        item = dem
        if n > 0:
            item = copy.deepcopy(orig)
            item["uid"] = next_uid + n - 1
            item["name"] = f"{orig['name']} @{bus}"
            copies.append((item, share))
        item["bus"] = bus
        for fld in _SCALED:
            val = orig.get(fld)
            if isinstance(val, (int, float)) and not isinstance(val, bool):
                item[fld] = float(val) * share
    for (cls, fld), table in build.schedules.cols.items():
        if cls != "Demand" or not isinstance(orig.get(fld), str):
            continue
        scale = fld in _SCALED
        rows = [i for i, u in enumerate(table["uid"]) if int(u) == uid]
        for item, share in copies:
            for i in rows:
                for col, vals in table.items():
                    if col == "uid":
                        vals.append(int(item["uid"]))
                    elif col == "value" and scale:
                        vals.append(float(vals[i]) * share)
                    else:
                        vals.append(vals[i])
        if scale:
            for i in rows:
                table["value"][i] = float(table["value"][i]) * parts[0][1]
    return [item for item, _share in copies]


def _move_injections(
    build: CaseBuild,
    km: KronMatrices,
    group: Mapping[str, str],
    *,
    split_demands: bool,
    min_share: float,
    report: KronReport,
) -> None:
    system = build.planning["system"]
    col = {b: i for i, b in enumerate(km.merged)}
    refs = _demand_refs(system) if split_demands else set()
    moved: dict[str, int] = defaultdict(int)
    off: dict[str, int] = defaultdict(int)
    shares: dict[str, list[float]] = defaultdict(list)
    new_demands: list[dict[str, Any]] = []
    next_uid = 1 + max(
        (int(d["uid"]) for d in system.get("demand_array", [])), default=0
    )
    for arr, items in system.items():
        if arr in ("bus_array", "line_array") or not isinstance(items, list):
            continue
        for item in items:
            if not isinstance(item, dict) or item.get("bus") not in col:
                continue
            p = km.participation[:, col[item["bus"]]]
            best = int(np.argmax(p))
            kind = arr.removesuffix("_array")
            moved[kind] += 1
            shares[kind].append(float(p[best]))
            if km.kept[best] != group[item["bus"]]:
                off[kind] += 1
            parts = [
                (km.kept[i], float(p[i])) for i in np.argsort(-p) if p[i] >= min_share
            ]
            if (
                arr == "demand_array"
                and split_demands
                and len(parts) > 1
                and str(item["name"]) not in refs
                and str(item["uid"]) not in refs
            ):
                total = sum(s for _b, s in parts)
                parts = [(b, s / total) for b, s in parts]
                extra = _split_demand(build, item, parts, next_uid)
                next_uid += len(extra)
                new_demands += extra
                report.split_demands += 1
                report.split_demand_parts += len(parts)
            else:
                item["bus"] = km.kept[best]
    system.setdefault("demand_array", []).extend(new_demands)
    report.moved_elements = dict(sorted(moved.items()))
    report.moved_off_nearest = dict(sorted(off.items()))
    report.mean_dominant_share = {
        k: round(float(np.mean(v)), 4) for k, v in sorted(shares.items())
    }


def _member_ratios(
    km: KronMatrices,
    group: Mapping[str, str],
    lines: Sequence[Mapping[str, Any]],
) -> dict[int, float]:
    """Line uid -> its flow per unit of its corridor's Kron-branch flow."""
    kidx = {b: i for i, b in enumerate(km.kept)}
    midx = {b: i for i, b in enumerate(km.merged)}
    by_pair: dict[tuple[str, str], list[Mapping[str, Any]]] = defaultdict(list)
    for ln in lines:
        x = _x_pu(ln)
        if x is None or ln.get("type") == "dc":
            continue
        ga, gb = group[ln["bus_a"]], group[ln["bus_b"]]
        if ga != gb:
            by_pair[(ga, gb)].append(ln)
    out: dict[int, float] = {}
    for (ga, gb), members in by_pair.items():
        a, b = kidx[ga], kidx[gb]
        y = -km.b_red[a, b]
        if y <= _ZERO_B:
            continue
        theta_k, theta_m = km.ptdf_angles(a, b)
        branch = y * (theta_k[a] - theta_k[b])
        if abs(branch) <= _ZERO_B:
            continue

        def angle(
            bus: str, tk: np.ndarray = theta_k, tm: np.ndarray = theta_m
        ) -> float:
            return float(tk[kidx[bus]] if bus in kidx else tm[midx[bus]])

        for ln in members:
            flow = (angle(ln["bus_a"]) - angle(ln["bus_b"])) / float(_x_pu(ln) or 1.0)
            out[int(ln["uid"])] = flow / branch
    return out


def reduce_with_kron(
    build: CaseBuild,
    group: dict[str, str],
    *,
    forced: Iterable[tuple[str, str]] = (),
    threshold: float = DEFAULT_THRESHOLD,
    limits: str = "sum",
    split_demands: bool = True,
    min_share: float = DEFAULT_MIN_SHARE,
    corridor_limits: Mapping[tuple[str, str], tuple[float, float]] | None = None,
    resistance: str = "direct",
    fill_in_max_x: float | None = None,
    capacity: str = "share",
) -> tuple[GroupedNetwork, KronReport]:
    """Fold onto the groups of ``group`` with Kron equivalents, in place."""
    if limits not in ("sum", "ptdf"):
        raise ValueError(f"limits must be sum|ptdf, got {limits!r}")
    if resistance not in RESISTANCE_MODES:
        raise ValueError(
            f"resistance must be {'|'.join(RESISTANCE_MODES)}, got {resistance!r}"
        )
    if threshold < 0:
        raise ValueError(f"the Kron threshold must be >= 0, got {threshold}")
    if fill_in_max_x is not None and fill_in_max_x <= 0:
        raise ValueError(f"the fill-in X cap must be > 0, got {fill_in_max_x}")
    report = KronReport(threshold=threshold, limits=limits, resistance=resistance)
    system = build.planning["system"]
    buses = [str(b["name"]) for b in system["bus_array"]]
    lines = list(system.get("line_array", []))
    edges = _ac_lines(lines)
    reps = set(group.values())
    report.promoted_buses = promote_islands(buses, edges, reps)
    if report.promoted_buses:
        _n, label = connected_components(_susceptance(buses, edges), directed=False)
        index = {b: i for i, b in enumerate(buses)}
        for rep in report.promoted_buses:
            for bus in buses:
                if label[index[bus]] == label[index[rep]]:
                    group[bus] = rep
        reps = set(group.values())
    km = kron_matrices(buses, edges, sorted(reps, key=buses.index))
    r_red = _branch_resistances(resistance, buses, lines, km)
    _move_injections(
        build,
        km,
        group,
        split_demands=split_demands,
        min_share=min_share,
        report=report,
    )
    ratios = _member_ratios(km, group, lines) if limits == "ptdf" else None
    net = apply_groups(
        build,
        group,
        corridor_limits=corridor_limits,
        member_ratio=ratios,
        capacity=capacity,
    )
    pinned = set(map(frozenset, forced))
    _kron_branches(build, net, km, pinned, report, r_red)
    if fill_in_max_x is not None:
        cap_fill_ins(build, net, km.kept, fill_in_max_x, pinned, report)
    return net, report


def _reduced_ptdf(
    buses: Sequence[str], lines: Sequence[Mapping[str, Any]]
) -> np.ndarray:
    """Dense PTDF (line x bus) of a small network, one reference per island."""
    index = {b: i for i, b in enumerate(buses)}
    edges = [
        (index[ln["bus_a"]], index[ln["bus_b"]], float(_x_pu(ln) or 1)) for ln in lines
    ]
    n = len(buses)
    bmat = np.zeros((n, n))
    for i, j, x in edges:
        bmat[i, i] += 1 / x
        bmat[j, j] += 1 / x
        bmat[i, j] -= 1 / x
        bmat[j, i] -= 1 / x
    _n, label = connected_components(bmat != 0, directed=False)
    theta = np.zeros((n, n))
    for comp in np.unique(label):
        members = np.flatnonzero(label == comp)
        if len(members) < 2:
            continue
        sub = bmat[np.ix_(members[1:], members[1:])]
        theta[np.ix_(members[1:], members[1:])] = np.linalg.inv(sub)
    out = np.zeros((len(edges), n))
    for k, (i, j, x) in enumerate(edges):
        out[k] = (theta[i] - theta[j]) / x
    return out


def cap_fill_ins(
    build: CaseBuild,
    net: GroupedNetwork,
    kept: Sequence[str],
    max_x: float,
    pinned: set[frozenset[str]],
    report: KronReport,
) -> None:
    """Drop Kron fill-ins with X above ``max_x`` p.u. (an approximation).

    A weak fill-in (a large Kron reactance) carries little of any transfer
    but stretches gtopt's ``X/V^2`` range.  Fill-ins are dropped from the
    largest X down, except pinned pairs and bridges (a drop that would split
    an island).  The report gives the dropped |B| share and how much the
    PTDFs of the remaining branches move for kept-bus injections.
    """
    report.fill_in_max_x = max_x
    members = {r.equivalent_line_uid for r in net.linemap}
    ac = [
        ln
        for ln in net.lines
        if ln.get("type") != "dc"
        and _x_pu(ln) is not None
        and ln["bus_a"] != ln["bus_b"]
    ]
    cand = sorted(
        (
            ln
            for ln in ac
            if int(ln["uid"]) not in members
            and float(_x_pu(ln) or 0) > max_x
            and frozenset((ln["bus_a"], ln["bus_b"])) not in pinned
        ),
        key=lambda ln: -float(_x_pu(ln) or 0),
    )
    if not cand:
        return
    index = {b: i for i, b in enumerate(kept)}

    def islands(lines: Iterable[Mapping[str, Any]]) -> int:
        rows = [index[ln["bus_a"]] for ln in lines]
        cols = [index[ln["bus_b"]] for ln in lines]
        graph = csr_matrix((np.ones(len(rows)), (rows, cols)), shape=(len(kept),) * 2)
        return int(connected_components(graph, directed=False)[0])

    base = islands(ac)
    remaining = list(ac)
    dropped: list[Mapping[str, Any]] = []
    for ln in cand:
        trial = [x for x in remaining if x is not ln]
        if islands(trial) > base:
            report.capped_bridges += 1
            continue
        remaining = trial
        dropped.append(ln)
    if not dropped:
        return
    before = _reduced_ptdf(kept, ac)
    after = _reduced_ptdf(kept, remaining)
    pos = {id(ln): k for k, ln in enumerate(ac)}
    stay = [pos[id(ln)] for ln in remaining]
    gone = [pos[id(ln)] for ln in dropped]
    report.ptdf_max_change = round(float(np.max(np.abs(before[stay] - after))), 6)
    report.ptdf_max_dropped = round(float(np.max(np.abs(before[gone]))), 6)
    total = sum(1 / float(_x_pu(ln) or 1) for ln in ac)
    cut = sum(1 / float(_x_pu(ln) or 1) for ln in dropped)
    report.capped_fill_ins = len(dropped)
    report.capped_susceptance_share = round(cut / total, 6) if total > 0 else 0.0
    gone_uids = {int(ln["uid"]) for ln in dropped}
    lines = [ln for ln in net.lines if int(ln["uid"]) not in gone_uids]
    build.planning["system"]["line_array"] = lines
    net.lines[:] = lines
    report.fill_in_branches -= len(dropped)
    report.branches -= len(dropped)
    build.summary["line_array"] = len(lines)


def _fill_in_losses(
    build: CaseBuild, lines: Iterable[Mapping[str, Any]]
) -> dict[str, tuple[int, float]]:
    """Per bus: (segments, largest rating) of its lossy corridors."""
    sched = _LineSchedules(build)
    out: dict[str, tuple[int, float]] = {}
    for ln in lines:
        if not ln.get("use_line_losses") or ln.get("type") == "dc":
            continue
        rating = _rating(ln, sched)
        if rating is None:
            continue
        seg = int(ln.get("loss_segments", 1))
        for bus in (str(ln["bus_a"]), str(ln["bus_b"])):
            old = out.get(bus, (1, 0.0))
            out[bus] = (max(old[0], seg), max(old[1], rating))
    return out


def _branch_r(r_red: np.ndarray, i: int, j: int, report: KronReport) -> float:
    """The branch's resistance (0 when negative, counted)."""
    r = float(r_red[i, j])
    if r < 0:
        report.negative_resistance += 1
        return 0.0
    return r


def _set_resistance(
    line: dict[str, Any],
    y: float,
    mode: str,
    r_red: np.ndarray | None,
    i: int,
    j: int,
    report: KronReport,
) -> None:
    """A corridor's resistance for its Kron reactance ``1 / y``."""
    if mode == "scaled":
        x_direct = _x_pu(line)
        r = float(line.get("resistance") or 0.0)
        if x_direct and r > 0:
            line["resistance"] = r * (1.0 / y) / x_direct
    elif r_red is not None:
        r = _branch_r(r_red, i, j, report)
        if r > 0:
            line["resistance"] = r
        else:
            line.pop("resistance", None)


def _strong_pairs(
    km: KronMatrices,
    corridors: Collection[frozenset[str]],
    forced: Collection[frozenset[str]],
    report: KronReport,
) -> set[tuple[int, int]]:
    """The Kron pairs ``(i, j)``, ``i < j``, that become branches.

    The threshold is only for fill-ins.  It compares a branch with the
    self-susceptance of its buses, and a station coupler (X about 1e-4 pu)
    makes that so large that every line of the station looks negligible, so
    a corridor of the network is never dropped by it.  A weak fill-in stays
    too when it is the only path between two parts of an island.
    """
    diag = np.diag(km.b_red)
    n = len(km.kept)
    root = list(range(n))

    def find(a: int) -> int:
        while root[a] != a:
            root[a] = root[root[a]]
            a = root[a]
        return a

    out: set[tuple[int, int]] = set()
    weak: list[tuple[float, int, int]] = []
    rows, cols = np.nonzero(np.triu(-km.b_red, 1) > _ZERO_B)
    for i, j in zip(rows.tolist(), cols.tolist(), strict=True):
        y = -float(km.b_red[i, j])
        pair = frozenset((km.kept[i], km.kept[j]))
        if y <= report.threshold * min(diag[i], diag[j]):
            if pair in forced:
                report.forced_branches += 1
            elif pair in corridors:
                report.weak_corridors += 1
            else:
                weak.append((y, i, j))
                continue
        out.add((i, j))
        root[find(i)] = find(j)
    for _y, i, j in sorted(weak, key=lambda w: (-w[0], w[1], w[2])):
        if find(i) != find(j):
            root[find(i)] = find(j)
            out.add((i, j))
            report.weak_bridges += 1
    return out


def _kron_branches(
    build: CaseBuild,
    net: GroupedNetwork,
    km: KronMatrices,
    forced: set[frozenset[str]],
    report: KronReport,
    r_red: np.ndarray | None = None,
) -> None:
    """Kron reactances (and resistances) on the corridors; fill-ins."""
    total = 0.0
    dropped = 0.0
    corridor = {
        frozenset((ln["bus_a"], ln["bus_b"])): ln
        for ln in net.lines
        if ln.get("type") != "dc"
    }
    keep_lines: list[dict[str, Any]] = [
        ln for ln in net.lines if ln.get("type") == "dc"
    ]
    drop_uids: set[int] = set()
    next_uid = 1 + max((int(ln["uid"]) for ln in net.lines), default=0)
    lossy = _fill_in_losses(build, net.lines) if r_red is not None else {}
    strong = _strong_pairs(km, corridor.keys(), forced, report)
    n = len(km.kept)
    for i in range(n):
        for j in range(i + 1, n):
            y = -float(km.b_red[i, j])
            pair = frozenset((km.kept[i], km.kept[j]))
            have = corridor.get(pair)
            if y <= _ZERO_B:
                # no Kron coupling: a corridor here only joins the two
                # groups through a kept bus or a regrouped (pinned) bar
                if have is not None:
                    report.dropped_corridors += 1
                    drop_uids.add(int(have["uid"]))
                continue
            total += y
            if (i, j) not in strong:
                dropped += y
                report.dropped_branches += 1
                continue
            if have is not None:
                _set_resistance(have, y, report.resistance, r_red, i, j, report)
                have["reactance"] = 1.0 / y
                have["voltage"] = PU_LINE_VOLTAGE
                keep_lines.append(have)
                report.corridor_branches += 1
                continue
            fill: dict[str, Any] = {
                "uid": next_uid,
                "name": f"{km.kept[i]}->{km.kept[j]} kron",
                "bus_a": km.kept[i],
                "bus_b": km.kept[j],
                "voltage": PU_LINE_VOLTAGE,
                "reactance": 1.0 / y,
            }
            if r_red is not None:
                r = _branch_r(r_red, i, j, report)
                ends = [lossy[b] for b in (km.kept[i], km.kept[j]) if b in lossy]
                if r > 0 and ends:
                    fill["resistance"] = r
                    fill["use_line_losses"] = True
                    fill["loss_segments"] = max(seg for seg, _ in ends)
                    fill["loss_envelope"] = max(env for _, env in ends)
                    report.lossy_fill_ins += 1
            keep_lines.append(fill)
            next_uid += 1
            report.fill_in_branches += 1
    keep_lines.sort(key=lambda ln: int(ln["uid"]))
    report.branches = sum(1 for ln in keep_lines if ln.get("type") != "dc")
    report.dropped_susceptance_share = round(dropped / total, 6) if total > 0 else 0.0
    build.planning["system"]["line_array"] = keep_lines
    net.lines[:] = keep_lines
    if drop_uids:
        for key, table in build.schedules.cols.items():
            if key[0] != "Line":
                continue
            rows = [i for i, u in enumerate(table["uid"]) if int(u) not in drop_uids]
            for col in list(table):
                table[col] = [table[col][i] for i in rows]
        net.linemap[:] = [
            LinemapRow(r.original_line_uid, None, "kron-dropped")
            if r.equivalent_line_uid in drop_uids
            else r
            for r in net.linemap
        ]
    build.summary["line_array"] = len(keep_lines)
