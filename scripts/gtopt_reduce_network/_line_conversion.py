# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every original line as a function of the reduced line that carries it.

``line_conversion.csv`` has one row per original line::

    flow_original = factor * flow_reduced
    loss_original = loss_share * loss_reduced

``factor`` is signed: it is negative when the original line runs against
its reduced line.  It is computed when the case is reduced, where the
reactance (with tap) and the direction of every member are known:

* parallel members share the flow by susceptance, ``b_i / sum(b)`` (the
  split Kirchhoff's voltage law imposes on lines between the same two
  buses; exact there, and the reduction's own assumption for a corridor
  between two clusters);
* series members carry the whole flow;
* HVDC members (no reactance) share it by capacity ``tmax_ab + tmax_ba``;
* the losses are shared by ``r_i * factor_i ** 2`` (by ``factor_i ** 2``
  when no member has a resistance).

``rule`` tells how to read a row:

``kept``
    the line is in the reduced case with its own uid (factor 1).
``member``
    the line is part of the reduced line ``reduced_line_uid``.
``dropped-corridor``
    its corridor was left out of the reduced case (``--drop-lines-below``):
    the flow is 0.
``intra-cluster``
    both ends are in one reduced bus: no reduced line measures its flow, so
    it has no factor.
``not-modelled``
    out of service, or with an end that is not in the case: no output.

The factors use the static data of the reduction (a scheduled field reads
as in ``_topology.build_line_graph``): a member that enters or leaves
service during the horizon keeps one factor for all of it.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, Iterable

from gtopt_reduce_network._busmap import _read_csv, _write_csv

if TYPE_CHECKING:
    from gtopt_reduce_network._aggregate import AggregatedLine
    from gtopt_reduce_network._local_simplify import MergeNode
    from gtopt_reduce_network._topology import LineGraph

KEPT = "kept"
MEMBER = "member"
DROPPED_CORRIDOR = "dropped-corridor"
INTRA_CLUSTER = "intra-cluster"
NOT_MODELLED = "not-modelled"


@dataclass(slots=True, frozen=True)
class LineConversionRow:
    """One original line; ``None`` = there is no such number (see ``rule``)."""

    original_line_uid: int
    reduced_line_uid: int | None
    factor: float | None
    loss_share: float | None
    rule: str


@dataclass(slots=True, frozen=True)
class _Impedance:
    x: float  # inf on HVDC
    r: float
    capacity: float


def _impedance(node: MergeNode, leaves: dict[int, _Impedance]) -> _Impedance:
    """Impedance of a merge node, combined as the reduction does."""
    if node.kind == "line":
        return leaves[node.uid]
    parts = [_impedance(child, leaves) for child, _ in node.children]
    if node.kind == "series":
        return _Impedance(
            x=sum(p.x for p in parts),
            r=sum(p.r for p in parts),
            capacity=min(p.capacity for p in parts),
        )
    x = 1.0 / sum(1.0 / p.x for p in parts)
    return _Impedance(
        x=x,
        r=x**2 * sum(p.r / p.x**2 for p in parts),
        capacity=sum(p.capacity for p in parts),
    )


def _shares(parts: list[_Impedance], *, is_dc: bool) -> list[float]:
    """Flow share of each parallel member (sums to 1)."""
    weights = [p.capacity if is_dc else 1.0 / p.x for p in parts]
    if any(math.isinf(w) for w in weights):  # HVDC members without a limit
        weights = [1.0 if math.isinf(w) else 0.0 for w in weights]
    total = sum(weights)
    if total <= 0.0:  # HVDC members without a scalar capacity
        return [1.0 / len(parts)] * len(parts)
    return [w / total for w in weights]


def _leaf_factors(
    node: MergeNode, factor: float, leaves: dict[int, _Impedance]
) -> list[tuple[int, float]]:
    """``(original uid, signed factor)`` of the lines under *node*."""
    if node.kind == "line":
        return [(node.uid, factor)]
    if node.kind == "series":
        shares = [1.0] * len(node.children)
    else:
        parts = [_impedance(child, leaves) for child, _ in node.children]
        shares = _shares(parts, is_dc=False)
    out: list[tuple[int, float]] = []
    for (child, forward), share in zip(node.children, shares):
        signed = factor * share * (1.0 if forward else -1.0)
        out.extend(_leaf_factors(child, signed, leaves))
    return out


def _corridor_rows(
    corridor: AggregatedLine,
    trees: dict[int, MergeNode],
    leaves: dict[int, _Impedance],
    *,
    in_reduced: bool,
) -> list[LineConversionRow]:
    """The original lines of one corridor."""
    parts = [
        _impedance(trees[u], leaves) if u in trees else leaves[u]
        for u in corridor.absorbed
    ]
    factors: list[tuple[int, float]] = []
    for uid, forward, share in zip(
        corridor.absorbed,
        corridor.absorbed_forward,
        _shares(parts, is_dc=corridor.is_dc),
    ):
        signed = share if forward else -share
        if uid in trees:
            factors.extend(_leaf_factors(trees[uid], signed, leaves))
        else:
            factors.append((uid, signed))
    if not in_reduced:
        return [
            LineConversionRow(uid, None, 0.0, 0.0, DROPPED_CORRIDOR)
            for uid, _ in factors
        ]
    losses = [leaves[uid].r * f**2 for uid, f in factors]
    if sum(losses) <= 0.0:
        losses = [f**2 for _, f in factors]
    total = sum(losses)
    return [
        LineConversionRow(uid, corridor.uid, f, loss / total, MEMBER)
        for (uid, f), loss in zip(factors, losses)
    ]


def build_line_conversion(
    original_line_uids: Iterable[int],
    graph: LineGraph,
    corridors: Iterable[AggregatedLine],
    trees: dict[int, MergeNode],
    reduced_line_uids: Iterable[int],
) -> list[LineConversionRow]:
    """One row per original line, in uid order.

    ``corridors`` are ALL the equivalents the reduction built, also the
    ones it then left out of the reduced case.
    """
    originals = sorted(set(original_line_uids))
    reduced = set(reduced_line_uids)
    leaves = {
        uid: _Impedance(
            x=float(graph.line_x[i]),
            r=float(graph.line_r[i]),
            capacity=float(graph.line_fab[i]) + float(graph.line_fba[i]),
        )
        for i, uid in enumerate(graph.line_uids)
    }
    rows: dict[int, LineConversionRow] = {}
    for corridor in corridors:
        for row in _corridor_rows(
            corridor, trees, leaves, in_reduced=corridor.uid in reduced
        ):
            rows[row.original_line_uid] = row
    for uid in originals:
        if uid in rows:
            continue
        if uid in reduced:
            rows[uid] = LineConversionRow(uid, uid, 1.0, 1.0, KEPT)
        else:
            rule = INTRA_CLUSTER if uid in leaves else NOT_MODELLED
            rows[uid] = LineConversionRow(uid, None, None, None, rule)
    return [rows[uid] for uid in originals]


def save_line_conversion(rows: Iterable[LineConversionRow], path: str | Path) -> None:
    """Write ``line_conversion.csv``."""
    _write_csv(
        Path(path),
        rows,
        ["original_line_uid", "reduced_line_uid", "factor", "loss_share", "rule"],
    )


def load_line_conversion(path: str | Path) -> list[LineConversionRow]:
    """Read ``line_conversion.csv``."""
    return _read_csv(Path(path), LineConversionRow)
