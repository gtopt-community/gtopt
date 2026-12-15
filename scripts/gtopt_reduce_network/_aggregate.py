# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Aggregate inter-cluster lines after the busmap is fixed.

For each cluster pair ``(u, v)`` enumerated in the original line set we

* combine reactances by series-parallel rule (default) or PTDF-fit
* combine directional capacities (``corridor_capacity``):

  - ``"share"`` (default): the clusters are copper plates, so the AC
    members of a corridor carry the corridor flow by susceptance share
    ``s_ℓ = x_eq / x_ℓ`` and the corridor reaches its limit when the
    first member does: ``F_uv = min_ℓ F_ℓ · x_ℓ / x_eq``.  Exact when the
    members are true parallels (same end buses); under the copper-plate
    assumption otherwise, and never above any member's own limit.
  - ``"sum"``: ``F_uv = Σ F_ℓ`` (the previous rule; optimistic: it lets
    the corridor carry more than its members allow under any split).

  DC (controllable) members always add their capacities.
* combine resistances to preserve loss energy at full load
* under LinDistFlow (``require_equal_rx``) split the AC members of a
  corridor into classes of equal r/x (as local simplify does) and emit
  one equivalent per class: P / Q split by r and x, so unequal r/x have
  no single equivalent
* drop intra-cluster lines and record them in the linemap

Returns the surviving line list ready to be inserted into the reduced
case JSON.
"""

from __future__ import annotations

import logging
from collections import defaultdict
from dataclasses import dataclass, field

import numpy as np

from gtopt_reduce_network._busmap import LinemapRow

logger = logging.getLogger(__name__)

#: Corridor capacity rules (see the module docstring).
CORRIDOR_CAPACITY_RULES = ("share", "sum")

#: Relative tolerance of the r/x match (same as local simplify).
RX_REL_TOL = 1e-6


def share_capacity(caps: list[float], xs: list[float]) -> float:
    """Capacity of parallel members ``caps`` with reactances ``xs`` when
    the flow splits by susceptance share: ``min_i cap_i · x_i / x_eq``.

    A zero-impedance tie (``x = 0``) takes all the flow: the ties'
    capacities add and the other members never bind.  An unlimited
    member (``inf``) never binds.
    """
    ties = [c for c, x in zip(caps, xs) if x == 0.0]
    if ties:
        return float(sum(ties))
    if len(caps) == 1:
        return float(caps[0])  # exact: c · x / x
    x_eq = 1.0 / sum(1.0 / x for x in xs)
    return min(c * x for c, x in zip(caps, xs)) / x_eq


def same_rx(r1: float, x1: float, r2: float, x2: float) -> bool:
    """r1/x1 == r2/x2 within ``RX_REL_TOL`` (cross-multiplied; r = 0 on
    both matches, a zero-impedance tie matches nothing)."""
    if x1 == 0.0 or x2 == 0.0:
        return False
    lhs = r1 * x2
    rhs = r2 * x1
    return abs(lhs - rhs) <= RX_REL_TOL * max(abs(lhs), abs(rhs))


@dataclass(frozen=True, slots=True)
class CorridorRule:
    """How a corridor's members combine: ``capacity`` (one of
    ``CORRIDOR_CAPACITY_RULES``) and, under LinDistFlow,
    ``require_equal_rx`` (one equivalent per r/x class)."""

    capacity: str = "share"
    require_equal_rx: bool = False

    def __post_init__(self) -> None:
        if self.capacity not in CORRIDOR_CAPACITY_RULES:
            raise ValueError(
                f"corridor_capacity must be one of {CORRIDOR_CAPACITY_RULES}, "
                f"got {self.capacity!r}"
            )


@dataclass(slots=True)
class AggregatedLine:
    """A single equivalent line emitted by aggregation.

    ``reactance`` is ``None`` on DC equivalents (``is_dc=True``): gtopt
    models an HVDC line as a line without reactance, whose KVL row is
    skipped and only the capacity bounds apply.  ``has_transformer``
    marks an AC equivalent with a transformer among its original lines
    (written as ``type: "transformer"``).  ``absorbed_forward[i]`` tells
    whether member ``absorbed[i]`` runs A→B along the equivalent (empty:
    all of them do).
    """

    uid: int
    name: str
    bus_a_uid: int
    bus_b_uid: int
    reactance: float | None
    resistance: float
    tmax_ab: float
    tmax_ba: float
    absorbed: list[int] = field(default_factory=list)
    is_dc: bool = False
    has_transformer: bool = False
    absorbed_forward: list[bool] = field(default_factory=list)


def aggregate_lines(
    surviving_line_uids: list[int],
    surviving_a: list[int],
    surviving_b: list[int],
    surviving_x: list[float],
    surviving_r: list[float],
    surviving_fab: list[float],
    surviving_fba: list[float],
    cluster_of_bus: dict[int, int],
    *,
    rule: str = "series-parallel",
    next_line_uid: int | None = None,
    surviving_is_dc: list[bool] | None = None,
    corridor: CorridorRule | None = None,
) -> tuple[list[AggregatedLine], list[LinemapRow]]:
    """Build the equivalent inter-cluster line list.

    The ``surviving_*`` arrays come from :class:`_local_simplify.SimplifyResult`
    or directly from the original :class:`LineGraph`. Lines whose two
    endpoints land in the same cluster become *intra-cluster* and are
    recorded in the linemap with ``rule="intra-cluster"``.

    AC and DC members of a corridor are aggregated separately: the AC
    members combine reactance in parallel; the DC members (controllable
    HVDC, no X) emit a distinct DC equivalent so the reduced case keeps
    the controllable corridor explicit.  ``corridor``: the capacity rule
    and the LinDistFlow r/x split (:class:`CorridorRule`, default share,
    no split).
    """
    if rule not in ("series-parallel",):
        raise ValueError(f"unknown reactance rule {rule!r}; supported: series-parallel")
    corridor = corridor or CorridorRule()
    dc_flags = (
        surviving_is_dc
        if surviving_is_dc is not None
        else [False] * len(surviving_line_uids)
    )
    groups: dict[tuple[int, int], list[int]] = defaultdict(list)
    intra: list[LinemapRow] = []
    for pos, uid in enumerate(surviving_line_uids):
        a_clu = cluster_of_bus[surviving_a[pos]]
        b_clu = cluster_of_bus[surviving_b[pos]]
        if a_clu == b_clu:
            intra.append(
                LinemapRow(
                    original_line_uid=uid,
                    equivalent_line_uid=None,
                    rule="intra-cluster",
                )
            )
            continue
        a, b = (a_clu, b_clu) if a_clu < b_clu else (b_clu, a_clu)
        groups[a, b].append(pos)

    aggregated: list[AggregatedLine] = []
    line_rows: list[LinemapRow] = []
    next_uid = (
        next_line_uid
        if next_line_uid is not None
        else (max(surviving_line_uids) + 1 if surviving_line_uids else 1)
    )

    for (a_clu, b_clu), positions in sorted(groups.items()):
        positions = sorted(positions)
        ac_pos = [p for p in positions if not dc_flags[p]]
        dc_pos = [p for p in positions if dc_flags[p]]
        ac_sets = (
            _rx_classes(ac_pos, surviving_x, surviving_r)
            if corridor.require_equal_rx and ac_pos
            else [ac_pos]
        )
        if len(ac_sets) > 1:
            logger.info(
                "corridor %d-%d: members %s differ in r/x; under LinDistFlow "
                "%d equivalent lines are kept",
                a_clu,
                b_clu,
                [surviving_line_uids[p] for p in ac_pos],
                len(ac_sets),
            )
        member_sets = [(m, False) for m in ac_sets] + [(dc_pos, True)]
        for k, (member_pos, is_dc) in enumerate(member_sets):
            if not member_pos:
                continue
            new_uid = next_uid
            next_uid += 1
            aggregated.append(
                _aggregate_corridor(
                    member_pos,
                    (a_clu, b_clu),
                    new_uid,
                    is_dc,
                    surviving_line_uids,
                    surviving_a,
                    surviving_x,
                    surviving_r,
                    surviving_fab,
                    surviving_fba,
                    cluster_of_bus,
                    share=corridor.capacity == "share",
                )
            )
            if not is_dc and k > 0:
                aggregated[-1].name += f"_{k + 1}"
            for orig in aggregated[-1].absorbed:
                line_rows.append(
                    LinemapRow(
                        original_line_uid=orig,
                        equivalent_line_uid=new_uid,
                        rule="inter-cluster",
                    )
                )
    return aggregated, line_rows + intra


def _aggregate_corridor(
    positions: list[int],
    clusters: tuple[int, int],
    new_uid: int,
    is_dc: bool,
    surviving_line_uids: list[int],
    surviving_a: list[int],
    surviving_x: list[float],
    surviving_r: list[float],
    surviving_fab: list[float],
    surviving_fba: list[float],
    cluster_of_bus: dict[int, int],
    *,
    share: bool = True,
) -> AggregatedLine:
    """Equivalent line for one corridor's AC (or DC) member set; an AC
    set's capacity follows the susceptance share when ``share``."""
    a_clu, b_clu = clusters
    if is_dc:
        # Controllable HVDC members: no reactance; resistances (when all
        # present) combine as plain parallel resistors.
        x_eq: float | None = None
        rs = [surviving_r[p] for p in positions]
        r_eq = (
            1.0 / float(np.sum([1.0 / r for r in rs]))
            if all(r > 0 for r in rs)
            else 0.0
        )
    else:
        # Reactances combine by parallel rule across all chosen positions
        # (series-parallel reduction across a multi-line corridor between
        # two clusters degenerates to parallel-only since the two endpoints
        # are the boundary nodes); R_eq preserves loss energy at full load.
        x_eq = 1.0 / float(np.sum([1.0 / surviving_x[p] for p in positions]))
        r_eq = (x_eq**2) * float(
            np.sum([surviving_r[p] / (surviving_x[p] ** 2) for p in positions])
        )
    # Directional capacities in the cluster ordering: each original line
    # has its own A→B / B→A meaning.
    forwards: list[bool] = []
    caps_ab: list[float] = []
    caps_ba: list[float] = []
    for p in positions:
        forward = cluster_of_bus[surviving_a[p]] == a_clu
        forwards.append(forward)
        caps_ab.append(surviving_fab[p] if forward else surviving_fba[p])
        caps_ba.append(surviving_fba[p] if forward else surviving_fab[p])
    if share and not is_dc:
        xs = [surviving_x[p] for p in positions]
        fab_sum = share_capacity(caps_ab, xs)
        fba_sum = share_capacity(caps_ba, xs)
    else:
        fab_sum = float(sum(caps_ab))
        fba_sum = float(sum(caps_ba))
    return AggregatedLine(
        uid=new_uid,
        name=f"agg{'dc' if is_dc else ''}_{a_clu}_{b_clu}",
        bus_a_uid=a_clu,
        bus_b_uid=b_clu,
        reactance=x_eq,
        resistance=r_eq,
        tmax_ab=fab_sum,
        tmax_ba=fba_sum,
        absorbed=[surviving_line_uids[p] for p in positions],
        is_dc=is_dc,
        absorbed_forward=forwards,
    )


def _rx_classes(
    positions: list[int], xs: list[float], rs: list[float]
) -> list[list[int]]:
    """``positions`` split into classes of equal r/x (first-member keyed)."""
    classes: list[list[int]] = []
    for p in positions:
        for cls in classes:
            if same_rx(rs[cls[0]], xs[cls[0]], rs[p], xs[p]):
                cls.append(p)
                break
        else:
            classes.append([p])
    return classes
