# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Pricing nodes (Pnode; CEN "barra de transferencia") of converted cases.

A pricing node is a bus where the market prices energy: every element
is settled at the marginal cost (CMg) of one (``pricing_node``, unset =
its connection bus).  In a PLP / PLEXOS case every bus is a pricing node
(``Bus.pricing_node`` unset means true); the converters only add the
operator key of each bus (``pricing_node_key``, CEN ``BARRA_TRANSF``)
and mark the model-only buses (auxiliary, fictitious, collector) with
``pricing_node: false``.  Both come from the curated, versioned map
``gtopt_shared/data/cen_pricing_nodes.csv`` (sources in its header).

Pure metadata: no LP code reads it.
"""

from __future__ import annotations

import csv
import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.resources import package_data_path

logger = logging.getLogger(__name__)

#: Bundled CEN map (model bus name -> pricing-node key / status).
DEFAULT_PRICING_NODE_MAP: Path = package_data_path(
    "gtopt_shared", "data", "cen_pricing_nodes.csv"
)

#: Map statuses (``status`` column).
STATUSES: frozenset[str] = frozenset({"exact", "rule", "manual", "not_pricing_node"})

#: Below this share of the case's buses found in the map, the case is not
#: one the map describes (another system): nothing is written.
MIN_MATCH_FRACTION: float = 0.5


@dataclass(frozen=True, slots=True)
class PricingNodeEntry:
    """One map row."""

    model_bus: str
    key: str
    status: str
    note: str = ""


@dataclass(slots=True)
class PricingNodeStats:
    """What :func:`annotate_pricing_nodes` wrote."""

    n_buses: int = 0
    matched: int = 0
    keyed: int = 0
    not_pricing: int = 0
    open_rows: list[str] = field(default_factory=list)
    unmatched: list[str] = field(default_factory=list)
    #: generators / demands connected to a ``pricing_node: false`` bus
    #: (their pricing node is unknown until a full network names it)
    elements_at_non_pricing: int = 0
    applied: bool = False


def load_pricing_node_map(
    path: str | Path | None = None,
) -> dict[str, PricingNodeEntry]:
    """Read a pricing-node map CSV (``#`` comment lines allowed).

    Columns: ``model_bus``, ``pricing_node_key``, ``status`` (one of
    :data:`STATUSES`), optional ``kv`` / ``source`` / ``note``.
    """
    src = Path(path) if path is not None else DEFAULT_PRICING_NODE_MAP
    with src.open(encoding="utf-8", newline="") as fh:
        rows = csv.DictReader(line for line in fh if not line.startswith("#"))
        out: dict[str, PricingNodeEntry] = {}
        for row in rows:
            name = (row.get("model_bus") or "").strip()
            status = (row.get("status") or "").strip()
            if not name:
                continue
            if status not in STATUSES:
                raise ValueError(
                    f"{src}: bus {name!r}: status {status!r} is not one of "
                    f"{sorted(STATUSES)}"
                )
            if name in out:
                raise ValueError(f"{src}: bus {name!r} listed twice")
            out[name] = PricingNodeEntry(
                model_bus=name,
                key=(row.get("pricing_node_key") or "").strip(),
                status=status,
                note=(row.get("note") or "").strip(),
            )
    return out


def annotate_pricing_nodes(
    system: dict[str, Any],
    mapping: dict[str, PricingNodeEntry] | None = None,
    *,
    min_match_fraction: float = MIN_MATCH_FRACTION,
) -> PricingNodeStats:
    """Write ``pricing_node_key`` / ``pricing_node: false`` on the buses
    of ``system`` (in place) from ``mapping`` (default: the bundled CEN
    map) and log a summary.

    Elements get no ``pricing_node``: unset already means their
    connection bus, which is a pricing node unless marked ``false``.
    When fewer than ``min_match_fraction`` of the buses are in the map,
    the case is not one the map describes and nothing is written.
    """
    entries = load_pricing_node_map() if mapping is None else mapping
    buses = system.get("bus_array") or []
    stats = PricingNodeStats(n_buses=len(buses))
    found = [(bus, entries.get(str(bus.get("name", "")))) for bus in buses]
    stats.matched = sum(1 for _, e in found if e is not None)
    if not buses or stats.matched < min_match_fraction * len(buses):
        logger.info(
            "pricing nodes: %d of %d buses in the map; not a case the map "
            "describes, nothing written",
            stats.matched,
            len(buses),
        )
        return stats
    stats.applied = True
    non_pricing: set[Any] = set()
    for bus, entry in found:
        if entry is None:
            stats.unmatched.append(str(bus.get("name", "")))
            continue
        if entry.status == "not_pricing_node":
            bus["pricing_node"] = False
            stats.not_pricing += 1
            non_pricing.update((bus.get("uid"), bus.get("name")))
            continue
        if entry.key:
            bus["pricing_node_key"] = entry.key
            stats.keyed += 1
        else:
            stats.open_rows.append(entry.model_bus)
    for arr in ("generator_array", "demand_array"):
        for elem in system.get(arr) or []:
            ref = elem.get("bus")
            if ref is not None and not isinstance(ref, bool) and ref in non_pricing:
                stats.elements_at_non_pricing += 1
    logger.info(
        "pricing nodes: %d buses, %d with a CEN key, %d not pricing nodes "
        "(aux / fictitious / collector), %d open map rows, %d not in the map; "
        "%d generators / demands on a non-pricing bus",
        stats.n_buses,
        stats.keyed,
        stats.not_pricing,
        len(stats.open_rows),
        len(stats.unmatched),
        stats.elements_at_non_pricing,
    )
    if stats.unmatched:
        logger.info("pricing nodes: buses not in the map: %s", stats.unmatched[:30])
    return stats
