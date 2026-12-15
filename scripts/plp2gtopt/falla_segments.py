# -*- coding: utf-8 -*-

"""Split PLP demands into per-tier "falla" (load-shedding) segments.

PLP models unserved energy at each bus with several *falla* centrals
(``FALLA_<bus>_1 .. FALLA_<bus>_4`` in the CEN cases), each a fictitious
generator whose ``plpcnfce.dat`` ``CosVar`` is the tier cost and whose
``plpmance.dat`` ``PotMax`` schedule is a fixed fraction of the bus
demand (CEN: 5 % / 5 % / 10 % / 80 %).  gtopt has a single ``fcost``
per demand, so by default (``--falla-segments first``) only the
cheapest tier survives.  The cheapest falla cost of the case is the
global ``model_options.demand_fail_cost`` (the VOLL, see
:func:`falla_cost_floor`); a demand gets its own ``fcost`` only where
its bus prices curtailment differently.

With ``--falla-segments all`` each demand on a bus with two or more
falla tiers is replaced by one *sibling demand per tier*:

* name ``<demand>_falla<k>`` (``k`` = 1 for the cheapest tier),
* ``lmax`` = ``f_k`` x original ``lmax`` (same for ``emin``),
* ``fcost`` = tier ``k`` cost (``CosVar`` or its ``plpcosce`` schedule),

where ``f_k = sum(PotMax_k) / sum_j sum(PotMax_j)`` over the tier
``plpmance`` schedules.  The fractions are normalised so the siblings
add up exactly to the original demand, and the curtailment of each
tier stays in the standard ``Demand`` fail output.

The pure naming / uid / fraction helpers live in
:mod:`gtopt_shared.demand_tiers` (shared with ``sddp2gtopt
--deficit-segments``) and are re-exported here for compatibility.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from typing import Any, Dict, Iterable, List, Optional, Tuple

from gtopt_shared.demand_tiers import (
    DEFAULT_TIER_SEGMENTS,
    TIER_SEGMENT_CHOICES,
    split_fractions,
    tier_name,
    tier_uid,
    tier_uid_offset,
)

__all__ = [
    "DEFAULT_FALLA_SEGMENTS",
    "FALLA_SEGMENT_CHOICES",
    "FallaTier",
    "build_falla_tiers",
    "falla_cost_floor",
    "falla_cost_series",
    "split_fractions",
    "tier_name",
    "tier_uid",
    "tier_uid_offset",
]

_logger = logging.getLogger(__name__)

#: CLI choices for ``--falla-segments`` (shared with sddp2gtopt).
FALLA_SEGMENT_CHOICES: Tuple[str, ...] = TIER_SEGMENT_CHOICES
#: Default mode — keeps the historical single-``fcost`` output.
DEFAULT_FALLA_SEGMENTS = DEFAULT_TIER_SEGMENTS

#: Tolerance (absolute, $/MWh) under which a per-demand falla cost is
#: taken as equal to the global ``demand_fail_cost`` and not emitted.
FALLA_COST_ATOL: float = 1e-9


def falla_cost_series(
    falla: Dict[str, Any], cost_parser: Any, stages: List[int]
) -> List[float]:
    """Per-stage cost of one falla central.

    The ``plpcosce.dat`` schedule of the central where it has one, its
    ``plpcnfce.dat`` ``CosVar`` (``gcost``) on every stage it does not
    cover.  Without *stages* the list holds only the base ``gcost``.
    """
    base = float(falla.get("gcost", 0.0))
    if not stages:
        return [base]
    entry = cost_parser.get_cost_by_name(falla.get("name", "")) if cost_parser else None
    if entry is None:
        return [base] * len(stages)
    by_stage: Dict[int, float] = {}
    for stage, cost in zip(entry["stage"].tolist(), entry["cost"]):
        by_stage[int(stage)] = float(cost)  # last row of a stage wins
    return [by_stage.get(int(st), base) for st in stages]


def falla_cost_floor(
    centrals: Iterable[Dict[str, Any]],
    cost_parser: Any = None,
    stages: Iterable[int] = (),
) -> Optional[float]:
    """System VOLL of a PLP case: the cheapest falla cost.

    PLP prices unserved energy with ``falla`` centrals: fictitious
    generators at each load bus (``CenCVar`` = tier cost, optionally a
    ``plpcosce.dat`` schedule).  ``model_options.demand_fail_cost``
    carries the MINIMUM over every falla central and every stage (owner
    decision 2026-12-09); demands whose bus prices curtailment above it
    keep a per-demand ``fcost``.  ``None`` when the case has no falla
    central at all (falla centrals without a bus are ignored, as by the
    demand writer).
    """
    stage_list = list(stages)
    floor: Optional[float] = None
    for central in centrals:
        if central.get("type") != "falla" or int(central.get("bus", 0) or 0) <= 0:
            continue
        low = min(falla_cost_series(central, cost_parser, stage_list))
        if floor is None or low < floor:
            floor = low
    return floor


@dataclass(frozen=True)
class FallaTier:
    """One failure tier of a bus: its PLP central and demand fraction."""

    k: int
    """1-based tier index, ordered by increasing cost."""
    central: Dict[str, Any]
    """The PLP ``falla`` central (``name``, ``gcost``, ``bus``, ...)."""
    fraction: float
    """Share of the bus demand covered by this tier (sums to 1)."""


def build_falla_tiers(
    centrals: Iterable[Dict[str, Any]],
    mance_parser: Any,
) -> Dict[int, List[FallaTier]]:
    """Group PLP falla centrals into per-bus tiers with demand fractions.

    Tier capacity is the sum of the central's ``plpmance.dat`` ``pmax``
    schedule (PLP's ``plpcnfce.dat`` ``PotMax`` is the 9999 placeholder).
    Buses with a single falla central are left out (nothing to split);
    buses whose tiers lack a usable ``plpmance`` schedule are left out
    with a warning and keep the ``first`` behaviour.
    """
    per_bus: Dict[int, List[Dict[str, Any]]] = {}
    for central in centrals:
        if central.get("type") != "falla":
            continue
        bus = int(central.get("bus", 0) or 0)
        if bus <= 0:
            continue
        per_bus.setdefault(bus, []).append(central)

    tiers: Dict[int, List[FallaTier]] = {}
    for bus, fallas in sorted(per_bus.items()):
        if len(fallas) < 2:
            continue
        fallas = sorted(
            fallas, key=lambda c: (float(c.get("gcost", 0.0)), str(c.get("name")))
        )
        caps: List[float] = []
        for central in fallas:
            mance = (
                mance_parser.get_mance_by_name(central.get("name", ""))
                if mance_parser is not None
                else None
            )
            cap = float(sum(mance["pmax"])) if mance is not None else 0.0
            if cap <= 0.0:
                break
            caps.append(cap)
        if len(caps) != len(fallas):
            _logger.warning(
                "falla-segments: bus %d has %d falla tiers but no plpmance "
                "capacity for all of them; keeping the first-tier fcost",
                bus,
                len(fallas),
            )
            continue
        fracs = split_fractions(caps)
        tiers[bus] = [
            FallaTier(k=i + 1, central=c, fraction=f)
            for i, (c, f) in enumerate(zip(fallas, fracs))
        ]
        _logger.debug(
            "falla-segments: bus %d -> %s",
            bus,
            ", ".join(
                f"{t.central.get('name')}={t.fraction:.3f}@{t.central.get('gcost')}"
                for t in tiers[bus]
            ),
        )
    return tiers
