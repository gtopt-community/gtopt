# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Correct the ``v0`` of PLP seepage segments whose line is negative.

PLP (and gtopt) select the seepage segment at the
start-of-stage volume and keep its line for the whole stage:

    q_filt = constant_k + slope_k · efin,     q_filt ≥ 0

A segment ``k`` whose zero crossing ``z_k = −constant_k/slope_k`` lies
above its own start volume ``v0_k`` is negative on ``[v0_k, z_k)``: a
stage that starts there must *raise* the reservoir to ``z_k``.  That is
a PLP data artefact (the break-point does not sit at the level where the
fitted line reaches zero), not an operating or agreement rule.

Fix (``--seepage-fix adjust``, the default): such a segment keeps its
slope and constant; only its ``v0`` moves up to the correct level
``z_k``, so the line is never selected where it is negative.  Every
other segment (slopes, constants and break-points) is left exactly as
in PLP.  Each corrected segment emits a WARNING with the original and
corrected ``v0`` and the implied floor relative to the segment start.

What this does **not** remove: with a frozen line, a stage that starts
in segment ``k`` still cannot end below ``z_k`` (the per-stage drawdown
floor reported by ``seepage_audit`` when ``z_k > emin``).  Removing it
while keeping the PLP line values requires changing the line itself or
the LP formulation, not the break-points.

``--seepage-fix raw`` (and ``--legacy-profile cen``) keeps the PLP
segments verbatim.
"""

from __future__ import annotations

import logging
import math
from typing import Any, Sequence

_logger = logging.getLogger(__name__)

DEFAULT_TOLERANCE = 1e-3

SEEPAGE_FIX_MODES = ("adjust", "raw")
DEFAULT_SEEPAGE_FIX = "adjust"

#: ``--seepage-anchor`` modes: where the first segment is anchored at
#: ``q = 0`` (``junction_writer._fix_first_seepage_segment``).
SEEPAGE_ANCHOR_MODES = ("floor", "emin")
DEFAULT_SEEPAGE_ANCHOR = "floor"


def seepage_anchor_volume(
    emin: float, *, mode: str, strict_storage_emin: bool
) -> float:
    """Volume at which the first seepage segment is anchored at ``q = 0``.

    ``floor`` (default): the lowest end-of-stage volume the LP admits —
    ``emin`` under ``strict_storage_emin = true``, else 0 (plp2gtopt
    writes ``strict_storage_emin = false``: the ``efin`` column is then
    bounded below by 0 and ``emin`` is soft).  A line anchored above that
    floor is negative on ``[0, emin)``, so with a positive slope it
    forces ``efin >= emin`` whenever the segment is active (gtopt's
    "hidden volume floor" warning; with ``segment_at_start`` it cannot
    be removed by break-points, the line is frozen for the stage).
    ``emin``: the anchor of plp2gtopt before 2026-12-06, ``q(emin) = 0``.
    """
    if mode not in SEEPAGE_ANCHOR_MODES:
        raise ValueError(
            f"seepage_anchor must be one of {SEEPAGE_ANCHOR_MODES}, got {mode!r}"
        )
    if mode == "emin" or strict_storage_emin:
        return emin
    return 0.0


def _seg(seg: dict[str, Any]) -> tuple[float, float, float]:
    return (
        float(seg.get("volume", 0.0)),
        float(seg.get("slope", 0.0)),
        float(seg.get("constant", 0.0)),
    )


def implied_floor(slope: float, constant: float, qmin: float = 0.0) -> float:
    """Volume below which ``constant + slope·V < qmin`` (−inf if none)."""
    if slope > 0.0:
        return (qmin - constant) / slope
    if slope == 0.0:
        return -math.inf if constant >= qmin else math.inf
    return -math.inf  # decreasing line: a ceiling, not a floor


def _selectable(
    segments: Sequence[dict[str, Any]], emin: float, emax: float
) -> list[int]:
    """Segments selected for some start volume in ``[emin, emax]``."""
    out: list[int] = []
    for k, seg in enumerate(segments):
        lo = -math.inf if k == 0 else _seg(seg)[0]
        hi = _seg(segments[k + 1])[0] if k + 1 < len(segments) else math.inf
        if lo <= emax and hi > emin:
            out.append(k)
    return out


def bad_segments(
    segments: Sequence[dict[str, Any]],
    emin: float,
    emax: float,
    tol: float = DEFAULT_TOLERANCE,
) -> list[int]:
    """Selectable segments ``k ≥ 1`` with a positive slope whose zero
    crossing lies above their effective start ``max(v0_k, emin)``."""
    out: list[int] = []
    for k in _selectable(segments, emin, emax):
        v0, slope, constant = _seg(segments[k])
        if k == 0 or slope <= 0.0:
            continue
        if implied_floor(slope, constant) > max(v0, emin) + tol:
            out.append(k)
    return out


def adjust_seepage_segments(
    name: str,
    segments: list[dict[str, Any]],
    emin: float,
    emax: float,
    *,
    mode: str = DEFAULT_SEEPAGE_FIX,
    tol: float = DEFAULT_TOLERANCE,
) -> list[dict[str, Any]]:
    """Return *segments* with the ``v0`` of every bad segment corrected.

    ``raw`` returns *segments* unchanged.  In ``adjust`` a bad segment's
    ``volume`` becomes its zero crossing (slope and constant kept); a
    crossing at or above the next break-point would leave the segment
    empty, so it is only warned about and kept.
    """
    if mode not in SEEPAGE_FIX_MODES:
        raise ValueError(
            f"seepage_fix must be one of {SEEPAGE_FIX_MODES}, got {mode!r}"
        )
    if mode == "raw" or not segments:
        return segments
    bad = bad_segments(segments, emin, emax, tol)
    if not bad:
        return segments

    new = [dict(seg) for seg in segments]
    for k in bad:
        v0, slope, constant = _seg(segments[k])
        z = implied_floor(slope, constant)
        nxt = _seg(segments[k + 1])[0] if k + 1 < len(segments) else math.inf
        if z >= nxt - tol:
            _logger.warning(
                "Reservoir '%s' seepage segment %d: line %.6g + %.6g·V is "
                "negative over its whole range [%.6g, %.6g) hm³ (zero at "
                "%.6g hm³); v0 not corrected.",
                name,
                k,
                constant,
                slope,
                v0,
                nxt,
                z,
            )
            continue
        new[k]["volume"] = z
        _logger.warning(
            "Reservoir '%s' seepage segment %d: v0 corrected %.6g → %.6g hm³ "
            "(line %.6g + %.6g·V kept; implied floor %.6g hm³ was %.6g hm³ "
            "above the segment start, now 0; emin = %.6g hm³) — PLP data "
            "artefact, --seepage-fix raw keeps the PLP segments.",
            name,
            k,
            v0,
            z,
            constant,
            slope,
            z,
            z - max(v0, emin),
            emin,
        )
    return new
