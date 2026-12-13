# -*- coding: utf-8 -*-

"""Hydrological reachability of the Colbún 422.3 m savings rule (A25 §6).

``maule_ahorro_cota_colbun_1oct`` (Colbún volume at the end of September
minus the savings balance >= V(422.3 m)) is HARD under ``rules_mode =
hard_first``.  This module computes, per forward scenario (one PLP
hydrology) and per end-of-September stage, an upper bound on what ANY
operating decision can store in Colbún, so that the row is relaxed to
``min(V(422.3), UB)`` only where the hydrology makes the level
physically impossible.  No price is ever attached.

The bound depends only on data the operator does not control: the
case's initial volumes, the natural inflows of the basin, Colbún's
``emax`` and seepage curve, and the mandatory (hard-fixed) releases.  It
never reads the Colbún volume the model chooses.

Recursion (stage ``t``, volumes hm³, flows m³/s, ``λ = 0.0036``)::

    W_{t+1} = min(emax_t + U, W_t + I_t − seepage − M_t),   W_0 = eini + U_0

``W`` is the water that can be in Colbún or above it: Colbún plus the
usable storage of the upstream reservoirs (``U`` = their room above
``emin``, ``U_0`` = what they hold above ``emin`` at the start; both 0
gives the plain Colbún recursion).  ``I_t`` is the natural inflow of the
whole basin that reaches Colbún, ``M_t`` the mandatory releases (the
hard-fixed savings return).  Seepage follows Colbún's ReservoirSeepage
curve evaluated at the lowest Colbún volume the sub-step can have, so it
is never over-counted.  Colbún's bound is ``min(emax_t, W)``.

Design: ``docs/irrigation/analysis/maule_savings_2025_design.md`` §3.6.
"""

from __future__ import annotations

import math
from collections.abc import Sequence
from typing import Any

HM3_PER_M3S_H = 0.0036
#: Natural inflows (``plpaflce.dat`` names) of the basin that reaches
#: Colbún: Laguna del Maule, La Invernada, the intermediate basins, the
#: Melado through Pehuenche and Colbún's own.
DEFAULT_BASIN_INFLOWS = (
    "LMAULE",
    "CIPRESES",
    "B_LaMina",
    "B_M_Isla",
    "B_Maule",
    "CMNTronco",
    "Rio_Melado",
    "COLBUN",
)
#: Seepage sub-steps per stage (the curve is evaluated once per sub-step).
DEFAULT_SUBSTEPS = 4
#: The bound is rounded DOWN to this resolution [hm³] (1000 m³).
UB_RESOLUTION = 1.0e-3
#: ``colbun_level.reachability`` modes.
REACHABILITY_MODES = ("relax", "off")


def seepage_flow(segments: Sequence[dict[str, Any]], volume: float) -> float:
    """Piecewise ReservoirSeepage flow [m³/s] at *volume* [hm³].

    The active segment is the last one whose ``volume`` breakpoint is
    <= *volume*; never negative.  No segments → no seepage.
    """
    if not segments:
        return 0.0
    ordered = sorted(segments, key=lambda seg: float(seg.get("volume", 0.0)))
    active = ordered[0]
    for seg in ordered:
        if float(seg.get("volume", 0.0)) <= volume:
            active = seg
    q = float(active.get("constant", 0.0)) + float(active.get("slope", 0.0)) * volume
    return max(q, 0.0)


def floor_resolution(value: float, step: float = UB_RESOLUTION) -> float:
    """Round *value* down to a multiple of *step* (a bound never grows)."""
    return math.floor(value / step + 1e-9) * step


def colbun_volume_ub(  # noqa: PLR0913
    *,
    eini: float,
    inflow: Sequence[float],
    hours: Sequence[float],
    emax: Sequence[float] | None = None,
    seepage: Sequence[dict[str, Any]] | None = None,
    mandatory: Sequence[float] | None = None,
    upstream_capacity: float = 0.0,
    upstream_initial: float = 0.0,
    substeps: int = DEFAULT_SUBSTEPS,
) -> list[float]:
    """End-of-stage upper bound on Colbún's volume [hm³], one per stage.

    Args:
        eini: Colbún's initial volume [hm³].
        inflow: Basin natural inflow reaching Colbún, stage mean [m³/s].
        hours: Stage durations [h].
        emax: Colbún's maximum volume per stage [hm³] (``None`` or a
            short list: unbounded / the missing stages unbounded).
        seepage: Colbún's ReservoirSeepage segments (``volume`` [hm³],
            ``slope`` [m³/s/hm³], ``constant`` [m³/s]).
        mandatory: Mandatory releases out of Colbún, stage mean [m³/s].
        upstream_capacity: Usable storage room of the upstream
            reservoirs (``emax − emin``) [hm³].
        upstream_initial: Usable water they hold at the start
            (``eini − emin``) [hm³].
        substeps: Seepage sub-steps per stage (>= 1).

    Returns:
        ``min(emax_t, W_t)`` at the end of every stage ``t``.
    """
    if len(hours) < len(inflow):
        raise ValueError("colbun reach: one duration per inflow stage is needed")
    k = max(int(substeps), 1)
    ucap = max(float(upstream_capacity), 0.0)
    segs = list(seepage or [])
    mand = list(mandatory or [])
    caps = list(emax or [])
    water = max(float(eini), 0.0) + min(max(float(upstream_initial), 0.0), ucap)
    out: list[float] = []
    for t, q_in in enumerate(inflow):
        hrs = float(hours[t])
        q_out = float(mand[t]) if t < len(mand) else 0.0
        net = (float(q_in) - q_out) * hrs * HM3_PER_M3S_H / k
        for _ in range(k):
            # lowest Colbún volume of the sub-step: the upstream room
            # holds what it can, the net flow may lower it further
            low = max(min(water, water + net) - ucap, 0.0)
            loss = seepage_flow(segs, low) * hrs * HM3_PER_M3S_H / k
            water = max(water + net - loss, 0.0)
        cap = float(caps[t]) if t < len(caps) and caps[t] is not None else math.inf
        water = min(water, cap + ucap)
        out.append(min(water, cap))
    return out


def reachable_rhs(
    volume: float, ub_volume: float, deduction: float
) -> tuple[float, float]:
    """``(rhs, ub_net)`` of one (scenario, end-of-September) pair.

    ``ub_net = ub_volume − deduction`` rounded down to
    :data:`UB_RESOLUTION`; ``rhs = min(volume, ub_net)``.
    """
    ub_net = floor_resolution(float(ub_volume) - float(deduction))
    return min(float(volume), ub_net), ub_net
