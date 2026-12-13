# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The equivalent options shared by ``--reduce-network plp`` and ``ose``.

:func:`finish_reduction` folds a grouped network (every bus -> a kept
bus) with the options of :class:`EquivalentOptions`:

* ``merge_aux_sections`` (``--merge-aux-sections``): a kept auxiliary
  bar (``Ancoa Aux S 500``) joins the group of its main bar
  (``Ancoa 500``) when the two are sections of one substation, i.e.
  joined by station jumpers (X <= 1e-4 p.u.);
* ``fold_losses`` (``--reduce-losses fold``): the losses of the lines
  inside each group, which the equivalent drops, are put back at the
  kept bus as a loss demand per stage and block
  (:func:`fold_group_losses`);
* ``equivalent``: ``corridor`` (:func:`~ose2gtopt.equivalents.apply_groups`)
  or ``kron`` (:func:`~ose2gtopt.kron.reduce_with_kron`).

**Loss estimate.**  The flows inside the groups come from a DC power
flow of the full network per stage and block.  Every demand draws its
``lmax``; every generator injects its ``pmax`` (else its ``capacity``)
times one island-wide factor that balances the island's demand
(proportional dispatch).  A line with losses inside a group loses
``R_pu * f^2 / MVA_BASE`` [MW] while it operates; ``loss_scale``
multiplies the result.  The actual dispatch is more concentrated than a
proportional one, so the estimate is low; ``loss_scale`` calibrates it
(e.g. against one full-network solve).
"""

from __future__ import annotations

import csv
from collections import defaultdict, deque
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
from scipy.sparse import csc_matrix, csr_matrix
from scipy.sparse.csgraph import connected_components
from scipy.sparse.linalg import splu

from gtopt_reduce_network import CORRIDOR_CAPACITY_RULES, LinemapRow
from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS, price_loss_overflow
from ose2gtopt.builder import CaseBuild
from ose2gtopt.equivalents import (
    MVA_BASE,
    STATION_X_PU,
    GroupedNetwork,
    _LineSchedules,
    _on,
    _rating,
    _r_pu,
    _stage_blocks,
    _value,
    _x_pu,
    apply_groups,
)
from ose2gtopt.intra_limits import (
    FlowgateContext,
    coupler_corridor_limits,
    intra_group_flowgates,
    snapshot_network,
)
from ose2gtopt.kron import RESISTANCE_MODES, reduce_with_kron

__all__ = [
    "LOSS_ENVELOPES",
    "EnvelopeSizing",
    "EquivalentOptions",
    "aux_sections",
    "finish_reduction",
    "fold_group_losses",
    "limited_line_buses",
    "proxy_flows",
    "read_line_list",
    "size_loss_envelopes",
]

_AUX = "aux"
#: section words that may follow "Aux" (Ancoa Aux S 500, Charrua Aux N)
_SECTION_WORDS = frozenset({"n", "s", "e", "o", "a", "b", "i", "ii", "iii", "iv"})


LOSS_ENVELOPES = ("inherit", "proxy")


@dataclass(frozen=True)
class EquivalentOptions:
    """How the grouped network becomes equivalents."""

    equivalent: str = "kron"
    kron_threshold: float = 0.01
    #: ``--kron-resistance``: direct | complex | scaled
    kron_resistance: str = "direct"
    limits: str = "sum"
    #: ``--corridor-capacity``: limits of the corridor equivalents without
    #: a PTDF ratio: ``"share"`` (first member to bind under the
    #: susceptance split) or ``"sum"`` of the members (a relaxation)
    corridor_capacity: str = "share"
    fold_losses: bool = False
    loss_scale: float = 1.0
    merge_aux_sections: bool = False
    #: ``"auto"`` or a CSV of lines: keep the ends of limited lines that
    #: can bind inside a group (:func:`limited_line_buses`)
    keep_limited: str | None = None
    limited_threshold: float = 0.8
    limited_margin: float = 1.0
    #: ``--equivalent-loss-envelope``: ``inherit`` (the PWL envelope of the
    #: members / adjacent corridors) or ``proxy`` (sized from the proxy-flow
    #: range of each equivalent, :func:`size_loss_envelopes`)
    loss_envelope: str = "inherit"
    #: ``--equivalent-loss-margin``: proxy envelope = margin * max |proxy flow|
    loss_envelope_margin: float = 1.5
    #: ``--equivalent-loss-overflow-cost``: ``loss_overflow_cost`` [$/MWh]
    #: of every lossy equivalent whose flow may pass its ``loss_envelope``
    #: (unlimited corridors, Kron fill-ins, proxy-sized envelopes): that
    #: loss is physical, so the default is the small guard
    #: :data:`~gtopt_shared.loss_overflow.LOSS_OVERFLOW_EPS`; None: gtopt's
    #: default (``demand_fail_cost``, the behaviour before 1.4.0)
    loss_overflow_cost: float | None = LOSS_OVERFLOW_EPS
    #: ``--coupler-limits``: a limited station coupler inside a group, in
    #: series with one corridor, caps it per block
    #: (:func:`~ose2gtopt.intra_limits.coupler_corridor_limits`)
    coupler_limits: bool = False
    #: ``--coupler-share``: least |alpha| of the corridor a coupler follows
    coupler_share: float = 0.95
    #: ``--kron-fill-in-max-x``: drop Kron fill-ins above this X [p.u.]
    kron_fill_in_max_x: float | None = None
    #: ``--merge-station-couplers``: kept buses joined by a station coupler
    #: become one, unless the coupler is limited and can bind
    #: (:func:`station_coupler_merges`)
    merge_station_couplers: bool = False
    #: ``--flowgates``: ``"auto"``, ``"iterate"`` or a CSV of lines; each
    #: flagged limited line inside a group becomes a user constraint on the
    #: reduced line flows (:func:`~ose2gtopt.intra_limits.intra_group_flowgates`).
    #: ``"iterate"`` starts from ``flowgate_seed`` and leaves the context
    #: for :mod:`ose2gtopt.flowgate_iterate` in ``extra["flowgate_context"]``
    flowgates: str | None = None
    #: ``--flowgate-seed``: round-0 lines of ``flowgates = "iterate"``
    #: (``"auto"`` or a CSV of lines; None = no flowgate in round 0)
    flowgate_seed: str | None = None
    #: ``--flowgate-prune``: drop flowgate terms with |alpha| below this
    flowgate_prune: float = 1e-4
    #: ``--flowgate-injections``: correct the flowgates for the injections
    #: moved from merged buses (generator, demand, battery terms)
    flowgate_injections: bool = False

    def __post_init__(self) -> None:
        if self.equivalent not in ("corridor", "kron"):
            raise ValueError(
                f"equivalent must be corridor|kron, got {self.equivalent!r}"
            )
        if self.kron_resistance not in RESISTANCE_MODES:
            raise ValueError(
                "kron_resistance must be "
                f"{'|'.join(RESISTANCE_MODES)}, got {self.kron_resistance!r}"
            )
        if self.kron_resistance != "direct" and self.equivalent != "kron":
            raise ValueError("--kron-resistance needs --reduce-equivalent kron")
        if self.kron_fill_in_max_x is not None and self.equivalent != "kron":
            raise ValueError("--kron-fill-in-max-x needs --reduce-equivalent kron")
        if self.corridor_capacity not in CORRIDOR_CAPACITY_RULES:
            raise ValueError(
                f"corridor_capacity must be {'|'.join(CORRIDOR_CAPACITY_RULES)}, "
                f"got {self.corridor_capacity!r}"
            )
        if self.limits == "ptdf" and self.equivalent != "kron":
            raise ValueError("--equivalent-limits ptdf needs --reduce-equivalent kron")
        if self.flowgate_seed is not None and self.flowgates != "iterate":
            raise ValueError("a flowgate seed needs flowgates = 'iterate'")
        if self.flowgate_prune < 0:
            raise ValueError(
                f"the flowgate prune must be >= 0, got {self.flowgate_prune}"
            )
        if not 0 < self.coupler_share <= 1:
            raise ValueError(
                f"the coupler share must be in (0, 1], got {self.coupler_share}"
            )
        if self.limited_threshold <= 0 or self.limited_margin <= 0:
            raise ValueError("the limited-line threshold and margin must be > 0")
        if self.loss_scale < 0:
            raise ValueError(f"the loss scale must be >= 0, got {self.loss_scale}")
        if self.loss_envelope not in LOSS_ENVELOPES:
            raise ValueError(
                f"loss_envelope must be {'|'.join(LOSS_ENVELOPES)}, "
                f"got {self.loss_envelope!r}"
            )
        if self.loss_overflow_cost is not None and self.loss_overflow_cost < 0:
            raise ValueError(
                f"the loss overflow cost must be >= 0, got {self.loss_overflow_cost}"
            )
        if self.loss_envelope_margin <= 0:
            raise ValueError(
                f"the loss-envelope margin must be > 0, got {self.loss_envelope_margin}"
            )


@dataclass
class LossFold:
    """What :func:`fold_group_losses` added."""

    loss_scale: float
    groups: int = 0
    #: sum over stages and blocks of the folded loss [MW]
    folded_mw: float = 0.0
    top_groups: dict[str, float] = field(default_factory=dict)


def _main_name(name: str) -> str | None:
    """``Ancoa Aux S 500`` -> ``Ancoa 500``; ``None`` if not an aux bar."""
    words = name.split()
    low = [w.casefold() for w in words]
    if _AUX not in low:
        return None
    i = low.index(_AUX)
    j = i + 1 if i + 1 < len(low) - 1 and low[i + 1] in _SECTION_WORDS else i
    rest = words[:i] + words[j + 1 :]
    return " ".join(rest) if rest else None


def aux_sections(
    buses: Iterable[str],
    lines: Iterable[Mapping[str, Any]],
    kept: Iterable[str],
) -> dict[str, str]:
    """Kept aux bar -> its main bar, when station jumpers join the two."""
    names = set(buses)
    jumpers: dict[str, set[str]] = defaultdict(set)
    for ln in lines:
        x = _x_pu(ln)
        if x is not None and x <= STATION_X_PU:
            jumpers[str(ln["bus_a"])].add(str(ln["bus_b"]))
            jumpers[str(ln["bus_b"])].add(str(ln["bus_a"]))
    out: dict[str, str] = {}
    for bus in kept:
        main = _main_name(bus)
        if main is None or main not in names:
            continue
        seen, todo = {bus}, deque([bus])
        while todo:
            node = todo.popleft()
            for nxt in jumpers[node] - seen:
                seen.add(nxt)
                todo.append(nxt)
        if main in seen:
            out[bus] = main
    return out


def _scalar(item: Mapping[str, Any], fld: str, fallback: str | None) -> float:
    """A scalar field (else ``fallback``); 0 when neither is a number."""
    for name in (fld, fallback):
        val = item.get(name) if name else None
        if isinstance(val, (int, float)) and not isinstance(val, bool):
            return float(val)
    return 0.0


def _schedule_index(
    build: CaseBuild, cls: str, fld: str, col: Mapping[tuple[int, int], int]
) -> dict[int, np.ndarray]:
    """uid -> values per (stage, block) of a schedule; scenarios averaged."""
    table = build.schedules.cols.get((cls, fld))
    if not table:
        return {}
    sums: dict[int, np.ndarray] = defaultdict(lambda: np.zeros(len(col)))
    counts: dict[int, np.ndarray] = defaultdict(lambda: np.zeros(len(col)))
    blocks = table.get("block")
    for n, (stage, uid, value) in enumerate(
        zip(table["stage"], table["uid"], table["value"])
    ):
        keys = (
            [col[(int(stage), int(blocks[n]))]]
            if blocks is not None
            else [i for (s, _b), i in col.items() if s == int(stage)]
        )
        for i in keys:
            sums[int(uid)][i] += float(value)
            counts[int(uid)][i] += 1.0
    return {u: sums[u] / np.maximum(counts[u], 1.0) for u in sums}


def _injections(
    build: CaseBuild, index: Mapping[str, int], pairs: Sequence[tuple[int, int]]
) -> tuple[np.ndarray, np.ndarray]:
    """(demand, generation capacity) per bus and (stage, block) [MW]."""
    system = build.planning["system"]
    col = {p: i for i, p in enumerate(pairs)}
    dem = np.zeros((len(index), len(pairs)))
    gen = np.zeros((len(index), len(pairs)))
    for arr, cls, fld, fallback, out in (
        ("demand_array", "Demand", "lmax", None, dem),
        ("generator_array", "Generator", "pmax", "capacity", gen),
    ):
        sched = _schedule_index(build, cls, fld, col)
        for item in system.get(arr, []):
            bus = item.get("bus")
            if bus not in index:
                continue
            val = item.get(fld)
            if isinstance(val, str):
                vals = sched.get(int(item["uid"]), np.zeros(len(pairs)))
            else:
                vals = np.full(len(pairs), _scalar(item, fld, fallback))
            out[index[bus]] += vals
    return dem, gen


def proxy_flows(
    build: CaseBuild, uids: Iterable[int] | None = None
) -> tuple[list[tuple[int, int]], dict[int, np.ndarray]]:
    """DC flows [MW] per (stage, block) of a proportional dispatch.

    Every demand draws its ``lmax``; every generator injects its ``pmax``
    (else its ``capacity``) times one factor per island that balances
    the island's demand.  Returns the (stage, block) pairs and, for the
    AC lines of ``uids`` (all when ``None``), their flows from ``bus_a``
    to ``bus_b``, whatever their operation.
    """
    system = build.planning["system"]
    buses = [str(b["name"]) for b in system["bus_array"]]
    index = {b: i for i, b in enumerate(buses)}
    pairs = _stage_blocks(build.planning)
    lines = [
        ln
        for ln in system.get("line_array", [])
        if _x_pu(ln) is not None
        and ln.get("type") != "dc"
        and ln["bus_a"] != ln["bus_b"]
    ]
    want = None if uids is None else set(uids)
    rows, cols, vals = [], [], []
    for ln in lines:
        i, j, y = index[ln["bus_a"]], index[ln["bus_b"]], 1.0 / float(_x_pu(ln) or 1)
        rows += [i, j, i, j]
        cols += [i, j, j, i]
        vals += [y, y, -y, -y]
    bmat = csr_matrix((vals, (rows, cols)), shape=(len(buses), len(buses)))
    _n, label = connected_components(bmat, directed=False)
    dem, gen = _injections(build, index, pairs)
    theta = np.zeros((len(buses), len(pairs)))
    for comp in np.unique(label):
        members = np.flatnonzero(label == comp)
        if len(members) < 2:
            continue
        d, g = dem[members], gen[members]
        cap = g.sum(axis=0)
        share = np.divide(d.sum(axis=0), cap, out=np.zeros_like(cap), where=cap > 0)
        inj = (g * share - d) / MVA_BASE
        sub = csc_matrix(bmat[members][:, members])[1:, 1:]
        theta[members[1:]] = splu(csc_matrix(sub)).solve(inj[1:])
    flows = {
        int(ln["uid"]): (theta[index[ln["bus_a"]]] - theta[index[ln["bus_b"]]])
        / float(_x_pu(ln) or 1)
        * MVA_BASE
        for ln in lines
        if want is None or int(ln["uid"]) in want
    }
    return pairs, flows


@dataclass
class EnvelopeSizing:
    """What :func:`size_loss_envelopes` changed."""

    margin: float
    #: lossy equivalents (more than one member, or Kron fill-ins)
    equivalents: int = 0
    #: of them, the ones whose envelope shrank
    sized: int = 0
    #: sum of their envelopes [MW] before and after
    envelope_before_mw: float = 0.0
    envelope_after_mw: float = 0.0


def size_loss_envelopes(
    build: CaseBuild,
    net: GroupedNetwork,
    margin: float,
    overflow_cost: float | None = None,
) -> EnvelopeSizing:
    """Fit each lossy equivalent's loss PWL to its proxy-flow range.

    An equivalent (a corridor of several members, or a Kron fill-in)
    inherits the envelope of its members or adjacent corridors, usually
    far above the flows it carries, so its secant segments overstate the
    losses at the operating point.  Its ``loss_envelope`` becomes
    ``margin`` times the largest |flow| of :func:`proxy_flows` on the
    reduced network, never above the inherited envelope.  Single-member
    lines keep their own (OSE2000) envelope.  Flow above the envelope
    stays allowed up to ``tmax``: gtopt prices that loss as its overflow
    tier, at ``overflow_cost`` [$/MWh] when given (``loss_overflow_cost``
    of the line), else at gtopt's default (the ``demand_fail_cost``).
    :func:`finish_reduction` passes ``EquivalentOptions.loss_overflow_cost``
    (default the small guard ``LOSS_OVERFLOW_EPS``): the loss above the
    envelope is physical loss, not a limit violation.
    """
    report = EnvelopeSizing(margin=margin)
    members: dict[int, int] = defaultdict(int)
    for row in net.linemap:
        if row.equivalent_line_uid is not None:
            members[int(row.equivalent_line_uid)] += 1
    sched = _LineSchedules(build)
    target = {
        int(ln["uid"]): ln
        for ln in build.planning["system"].get("line_array", [])
        if ln.get("use_line_losses")
        and ln.get("type") != "dc"
        and members.get(int(ln["uid"]), 0) != 1
        and _x_pu(ln) is not None
        and ln["bus_a"] != ln["bus_b"]
    }
    report.equivalents = len(target)
    if not target or not _stage_blocks(build.planning):
        return report
    _pairs, flows = proxy_flows(build, target)
    for uid, ln in target.items():
        old = _rating(ln, sched)
        peak = float(np.max(np.abs(flows[uid]))) if uid in flows else 0.0
        new = margin * peak
        if old is None or new <= 0 or new >= old:
            continue
        ln["loss_envelope"] = round(new, 3)
        if overflow_cost is not None:
            ln["loss_overflow_cost"] = overflow_cost
        report.sized += 1
        report.envelope_before_mw += old
        report.envelope_after_mw += new
    report.envelope_before_mw = round(report.envelope_before_mw, 1)
    report.envelope_after_mw = round(report.envelope_after_mw, 1)
    return report


def fold_group_losses(
    build: CaseBuild, group: Mapping[str, str], loss_scale: float = 1.0
) -> LossFold:
    """Add each group's estimated internal line losses as a demand."""
    report = LossFold(loss_scale=loss_scale)
    system = build.planning["system"]
    index = {str(b["name"]): i for i, b in enumerate(system["bus_array"])}
    inner = {
        int(ln["uid"]): ln
        for ln in system.get("line_array", [])
        if ln.get("use_line_losses")
        and _x_pu(ln) is not None
        and ln.get("type") != "dc"
        and ln["bus_a"] != ln["bus_b"]
        and group[ln["bus_a"]] == group[ln["bus_b"]]
    }
    if not inner or not _stage_blocks(build.planning):
        return report
    pairs, flows = proxy_flows(build, inner)
    sched = _LineSchedules(build)
    stages = np.array([s for s, _b in pairs])
    loss: dict[str, np.ndarray] = defaultdict(lambda: np.zeros(len(pairs)))
    for uid, ln in inner.items():
        flow = flows[uid]
        on = np.array([_on(ln, sched, int(s)) for s in stages])
        loss[group[ln["bus_a"]]] += on * _r_pu(ln) * flow * flow / MVA_BASE
    demands = system.setdefault("demand_array", [])
    uid = 1 + max((int(d["uid"]) for d in demands), default=0)
    totals: dict[str, float] = {}
    for rep in sorted(loss, key=index.__getitem__):
        mw = loss[rep] * loss_scale
        if not np.any(mw > 0):
            continue
        demands.append(
            {"uid": uid, "name": f"losses {rep}", "bus": rep, "lmax": "lmax"}
        )
        for (stage, block), value in zip(pairs, mw):
            build.schedules.add(
                "Demand", "lmax", uid, float(value), stage=stage, block=block
            )
        totals[rep] = float(mw.sum())
        uid += 1
    report.groups = len(totals)
    report.folded_mw = round(sum(totals.values()), 3)
    report.top_groups = {
        k: round(v, 3) for k, v in sorted(totals.items(), key=lambda kv: -kv[1])[:10]
    }
    return report


@dataclass
class LimitedLines:
    """What ``--keep-limited-lines`` kept."""

    source: str
    threshold: float
    margin: float
    #: limited lines inside a group (the candidates)
    candidates: int = 0
    flagged: list[str] = field(default_factory=list)
    kept_added: list[str] = field(default_factory=list)
    #: FILE entries naming no line of the case
    unknown: list[str] = field(default_factory=list)


def read_line_list(path: str | Path) -> list[str]:
    """Line names / uids of a CSV (``line`` or ``uid`` column, else the first)."""
    with Path(path).open(encoding="utf-8", newline="") as fh:
        rows = list(csv.reader(fh))
    if not rows:
        return []
    head = [h.strip().casefold() for h in rows[0]]
    for name in ("line", "uid"):
        if name in head:
            col = head.index(name)
            return [r[col].strip() for r in rows[1:] if len(r) > col and r[col].strip()]
    return [r[0].strip() for r in rows if r and r[0].strip()]


def _limited(ln: Mapping[str, Any]) -> bool:
    return ln.get("tmax_ab") is not None and ln.get("tmax_ba") is not None


def flag_limited_lines(
    build: CaseBuild,
    group: Mapping[str, str],
    source: str,
    *,
    threshold: float = 0.8,
    margin: float = 1.0,
    couplers: bool = False,
) -> tuple[list[Mapping[str, Any]], int, list[str]]:
    """Limited AC lines inside a group that can bind.

    The candidates are the limited AC lines inside a group, station
    couplers (X <= STATION_X_PU) only with ``couplers``.  ``source =
    "auto"`` flags a candidate whose proxy flow (:func:`proxy_flows`) times
    ``margin`` reaches ``threshold`` of its limit in some (stage, block)
    where it operates.  Any other ``source`` is a CSV of line names or uids
    (e.g. the binding lines of a full-network solve, see ``ose2gtopt
    binding-lines``).  Returns the flagged lines, the number of
    candidates and the CSV entries naming no line of the case.
    """
    lines = build.planning["system"].get("line_array", [])
    cand = {
        int(ln["uid"]): ln
        for ln in lines
        if _x_pu(ln) is not None
        and ln.get("type") != "dc"
        and ln["bus_a"] != ln["bus_b"]
        and group[ln["bus_a"]] == group[ln["bus_b"]]
        and _limited(ln)
        and (couplers or float(_x_pu(ln) or 0) > STATION_X_PU)
    }
    flagged: list[Mapping[str, Any]] = []
    unknown: list[str] = []
    if source == "auto":
        if cand:
            pairs, flows = proxy_flows(build, cand)
            sched = _LineSchedules(build)
            for uid, ln in cand.items():
                for (stage, block), flow in zip(pairs, flows[uid]):
                    if _on(ln, sched, stage) <= 0:
                        continue
                    fld = "tmax_ab" if flow >= 0 else "tmax_ba"
                    cap = _value(ln, fld, sched, stage, block)
                    if cap > 0 and margin * abs(flow) >= threshold * cap:
                        flagged.append(ln)
                        break
    else:
        by_name = {str(ln["name"]): ln for ln in lines}
        by_uid = {str(ln["uid"]): ln for ln in lines}
        for entry in read_line_list(source):
            ln = by_name.get(entry) or by_uid.get(entry)
            if ln is None:
                unknown.append(entry)
            elif int(ln["uid"]) in cand:
                flagged.append(ln)
    return flagged, len(cand), unknown


def limited_line_buses(
    build: CaseBuild,
    group: Mapping[str, str],
    source: str,
    *,
    threshold: float = 0.8,
    margin: float = 1.0,
) -> tuple[list[str], LimitedLines]:
    """Buses to keep so that limited lines that can bind stay monitored.

    EXPERIMENTAL (validated on one small case only).  The lines are those
    of :func:`flag_limited_lines` without station couplers; the ends of
    each flagged line become kept buses.
    """
    report = LimitedLines(source=source, threshold=threshold, margin=margin)
    flagged, report.candidates, report.unknown = flag_limited_lines(
        build, group, source, threshold=threshold, margin=margin
    )
    reps = set(group.values())
    added: list[str] = []
    for ln in flagged:
        report.flagged.append(str(ln["name"]))
        for bus in (str(ln["bus_a"]), str(ln["bus_b"])):
            if bus not in reps and bus not in added:
                added.append(bus)
    report.kept_added = added
    return added, report


def _remap(
    group: dict[str, str],
    amap: Mapping[str, str],
    forced: Iterable[tuple[str, str]],
    corridor_limits: Mapping[tuple[str, str], tuple[float, float]] | None,
) -> tuple[list[tuple[str, str]], Mapping[tuple[str, str], tuple[float, float]] | None]:
    """Fold the kept buses of ``amap`` into their targets (``group`` in place)."""
    group.update({b: amap.get(g, g) for b, g in group.items()})
    pairs = [(amap.get(a, a), amap.get(b, b)) for a, b in forced]
    pairs = [(a, b) for a, b in pairs if a != b]
    if corridor_limits is None:
        return pairs, None
    merged: dict[tuple[str, str], tuple[float, float]] = {}
    for (a, b), (ab, ba) in corridor_limits.items():
        key = (amap.get(a, a), amap.get(b, b))
        if key[0] != key[1]:
            old = merged.get(key, (0.0, 0.0))
            merged[key] = (old[0] + ab, old[1] + ba)
    return pairs, merged


@dataclass
class CouplerMerges:
    """What ``--merge-station-couplers`` merged."""

    #: station couplers between two kept buses
    couplers: int = 0
    #: kept bus -> the kept bus it joined
    merged: dict[str, str] = field(default_factory=dict)
    #: limited couplers left in place because they can bind
    kept_binding: list[str] = field(default_factory=list)


def _main_first(names: Iterable[str]) -> str:
    """The target of a merged station: a non-Aux name, then the first."""
    ordered = list(names)
    plain = [n for n in ordered if _AUX not in [w.casefold() for w in n.split()]]
    return (plain or ordered)[0]


def _flowgate_file(options: EquivalentOptions) -> str | None:
    """The CSV of flowgate lines given (``--flowgates FILE`` or the seed)."""
    source = options.flowgates
    if source == "iterate":
        source = options.flowgate_seed
    return None if source in (None, "auto", "iterate") else source


def station_coupler_merges(
    build: CaseBuild, group: Mapping[str, str], options: EquivalentOptions
) -> tuple[dict[str, str], CouplerMerges]:
    """Merge kept buses joined by a station coupler (X <= STATION_X_PU).

    A coupler between two kept buses becomes a reduced line of ~1e-5 pu,
    which spreads gtopt's ``X/V^2`` range (conditioning).  Its two buses
    become one, except when the coupler is limited and can bind: its
    proxy flow reaches ``limited_threshold`` of its limit (with
    ``limited_margin``), or the ``--flowgates`` FILE names it.  Returns
    the kept-bus map and the report.
    """
    report = CouplerMerges()
    reps = set(group.values())
    lines = build.planning["system"].get("line_array", [])
    couplers = {
        int(ln["uid"]): ln
        for ln in lines
        if _x_pu(ln) is not None
        and ln.get("type") != "dc"
        and ln["bus_a"] != ln["bus_b"]
        and ln["bus_a"] in reps
        and ln["bus_b"] in reps
        and group[ln["bus_a"]] == ln["bus_a"]
        and group[ln["bus_b"]] == ln["bus_b"]
        and float(_x_pu(ln) or 0) <= STATION_X_PU
    }
    report.couplers = len(couplers)
    binding: set[int] = set()
    limited = {u: ln for u, ln in couplers.items() if _limited(ln)}
    if limited:
        ident = {b: b for b in group}
        for ln in (ln for ln in limited.values()):
            ident[ln["bus_a"]] = ident[ln["bus_b"]] = "station"
        flagged, _n, _u = flag_limited_lines(
            build,
            ident,
            "auto",
            threshold=options.limited_threshold,
            margin=options.limited_margin,
            couplers=True,
        )
        binding |= {int(ln["uid"]) for ln in flagged if int(ln["uid"]) in limited}
        gate_file = _flowgate_file(options)
        if gate_file is not None:
            names = set(read_line_list(gate_file))
            binding |= {
                u
                for u, ln in limited.items()
                if str(ln["name"]) in names or str(u) in names
            }
    report.kept_binding = sorted(str(couplers[u]["name"]) for u in binding)
    parent = {b: b for b in reps}

    def find(bus: str) -> str:
        while parent[bus] != bus:
            parent[bus] = parent[parent[bus]]
            bus = parent[bus]
        return bus

    for uid, ln in couplers.items():
        if uid not in binding:
            parent[find(ln["bus_a"])] = find(ln["bus_b"])
    stations: dict[str, list[str]] = defaultdict(list)
    for bus in sorted(reps):
        stations[find(bus)].append(bus)
    amap: dict[str, str] = {}
    for members in stations.values():
        if len(members) > 1:
            target = _main_first(members)
            amap.update({b: target for b in members if b != target})
    report.merged = dict(sorted(amap.items()))
    return amap, report


def finish_reduction(
    build: CaseBuild,
    group: dict[str, str],
    options: EquivalentOptions,
    *,
    inactive: Sequence[int] = (),
    forced: Iterable[tuple[str, str]] = (),
    corridor_limits: Mapping[tuple[str, str], tuple[float, float]] | None = None,
) -> tuple[GroupedNetwork, dict[str, Any]]:
    """Fold ``build`` onto ``group`` (updated in place) with ``options``."""
    extra: dict[str, Any] = {
        "inactive_lines": len(inactive),
        "corridor_capacity": options.corridor_capacity,
    }
    full = (
        snapshot_network(build) if options.coupler_limits or options.flowgates else None
    )
    if options.merge_aux_sections:
        buses = [str(b["name"]) for b in build.planning["system"]["bus_array"]]
        amap = aux_sections(
            buses, build.planning["system"].get("line_array", []), set(group.values())
        )
        amap = {aux: group[main] for aux, main in amap.items() if group[main] != aux}
        forced, corridor_limits = _remap(group, amap, forced, corridor_limits)
        extra["aux_sections"] = dict(sorted(amap.items()))
    if options.merge_station_couplers:
        cmap, merges = station_coupler_merges(build, group, options)
        forced, corridor_limits = _remap(group, cmap, forced, corridor_limits)
        extra["station_couplers"] = asdict(merges)
    gates: list[int] = []
    seed = (
        options.flowgate_seed if options.flowgates == "iterate" else options.flowgates
    )
    if seed:
        flagged, _n, unknown = flag_limited_lines(
            build,
            group,
            seed,
            threshold=options.limited_threshold,
            margin=options.limited_margin,
            couplers=True,
        )
        gates = [int(ln["uid"]) for ln in flagged]
        if unknown:
            extra["flowgates_unknown"] = unknown
    if options.fold_losses:
        extra["losses"] = asdict(
            fold_group_losses(build, group, loss_scale=options.loss_scale)
        )
    if options.equivalent == "kron":
        net, kron = reduce_with_kron(
            build,
            group,
            forced=forced,
            threshold=options.kron_threshold,
            limits=options.limits,
            corridor_limits=corridor_limits,
            resistance=options.kron_resistance,
            fill_in_max_x=options.kron_fill_in_max_x,
            capacity=options.corridor_capacity,
        )
        extra["kron"] = asdict(kron)
    else:
        net = apply_groups(
            build,
            group,
            corridor_limits=corridor_limits,
            capacity=options.corridor_capacity,
        )
    net.linemap.extend(LinemapRow(uid, None, "never-active") for uid in inactive)
    net.linemap.sort(key=lambda r: r.original_line_uid)
    applied: set[int] = set()
    if full is not None and options.coupler_limits:
        couplers, applied = coupler_corridor_limits(
            build, full, group, options.coupler_share
        )
        extra["coupler_limits"] = asdict(couplers)
    if full is not None and options.flowgates:
        extra["flowgates"] = asdict(
            intra_group_flowgates(
                build,
                full,
                group,
                [uid for uid in gates if uid not in applied],
                source=options.flowgates,
                prune=options.flowgate_prune,
                injections=options.flowgate_injections,
            )
        )
        if options.flowgates == "iterate":
            extra["flowgate_context"] = FlowgateContext(
                full=full,
                group=group,
                gated={int(u) for u in gates if u not in applied},
                excluded=applied,
                prune=options.flowgate_prune,
                injections=options.flowgate_injections,
            )
    if options.loss_envelope == "proxy":
        extra["loss_envelope"] = asdict(
            size_loss_envelopes(
                build,
                net,
                options.loss_envelope_margin,
            )
        )
    # Every lossy equivalent whose flow may pass its envelope (unlimited
    # corridors: sum of the members' envelopes; Kron fill-ins: the largest
    # adjacent one; proxy-sized ones) carries physical loss above it, not
    # a limit violation: price it like the unlimited OSE2000 lines it
    # replaces, not at gtopt's default (the VOLL).
    extra["loss_overflow"] = {
        "cost": options.loss_overflow_cost,
        "lines": price_loss_overflow(
            build.planning["system"].get("line_array", []),
            options.loss_overflow_cost,
        ),
    }
    return net, extra
