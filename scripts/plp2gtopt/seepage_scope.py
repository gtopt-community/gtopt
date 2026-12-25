# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Scope ``seepage_mode = segment_at_start`` to non-convex seepage curves.

gtopt's default seepage formulation, ``max_of_lines`` (#692), evaluates a
piecewise curve at the end-of-stage volume as the UPPER ENVELOPE of its
segment lines::

    q_filt >= c_k + s_k · efin     for every segment k,   q_filt >= 0

That equals the curve only when the curve is convex.  PLP's curve is the
segment selected at the start-of-stage volume (``plp-filtracv.f``
``Filtracv``, lines 64-90; segment choice ``plp-ffiltrac.f``
``FFiltracionesi``, lines 36-44).  For a concave curve the envelope
forces seepage the curve does not have.  CEN 2026-10 ``plpfilemb.dat``:

* ELTORO: ``q >= 15.09 m³/s`` at an empty reservoir (PLP: 0 m³/s), and
  ``q >= 116.5 m³/s`` at 2700 hm³ (PLP: 29.7 m³/s);
* CIPRESES: ``q >= 12.10 m³/s`` at its minimum volume.

In dry stages that forced outflow is a hidden volume floor (infeasible
stages, feasibility cuts on CIPRESES in large interconnected runs).

When the user did not choose a seepage mode and ``--seepage-auto-scope``
is ``on`` (the default, owner decision 2026-12-06), plp2gtopt emits
``model_options.seepage_mode = segment_at_start`` scoped with
``model_options.seepage_mode_reservoirs`` to exactly the reservoirs whose
converted curve is not convex; every other reservoir keeps
``max_of_lines``.  ``--seepage-auto-scope off`` keeps ``max_of_lines``
everywhere (master behaviour before 2026-12-06) and only warns.  An
explicit ``--seepage-mode`` (and the global ``segment_at_start`` of
``--legacy-profile cen``) takes precedence.
ose2gtopt does the same for its filtration curves.
"""

from __future__ import annotations

import logging
import math
from typing import Any, Sequence

_logger = logging.getLogger(__name__)

DEFAULT_TOLERANCE = 1e-3  # m³/s


def _as_float(value: Any) -> float | None:
    """Scalar value of a JSON field, ``None`` for a schedule."""
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    return None


def _lines(segments: Sequence[dict[str, Any]]) -> list[tuple[float, float, float]]:
    return [
        (
            float(s.get("volume", 0.0)),
            float(s.get("slope", 0.0)),
            float(s.get("constant", 0.0)),
        )
        for s in segments
    ]


def envelope(segments: Sequence[dict[str, Any]], volume: float) -> float:
    """``max(0, max_k c_k + s_k·V)`` [m³/s]: what ``max_of_lines`` forces."""
    return max(
        [0.0] + [c + s * volume for _, s, c in _lines(segments)],
    )


def curve(segments: Sequence[dict[str, Any]], volume: float) -> float:
    """PLP curve [m³/s]: the segment with ``V_k <= V < V_{k+1}`` (segment 0
    also below ``V_0``), clamped at the 0 m³/s lower flow bound."""
    lines = _lines(segments)
    if not lines:
        return 0.0
    k = 0
    for i, (v0, _, _) in enumerate(lines):
        if v0 <= volume:
            k = i
    _, slope, constant = lines[k]
    return max(0.0, constant + slope * volume)


def nonconvex_reason(
    segments: Sequence[dict[str, Any]],
    emin: float | None,
    tol: float = DEFAULT_TOLERANCE,
) -> str | None:
    """Why ``max_of_lines`` misrepresents this curve, or ``None``.

    A curve is flagged when a segment slope is below the previous one
    (concave break), or when the envelope forces more seepage than the
    curve at an empty reservoir (0 hm³) or at the minimum volume
    ``emin`` (scalar; skipped for a schedule).  A convex curve with
    jumps (CEN COLBUN) is not flagged.
    """
    lines = _lines(segments)
    if len(lines) < 2:
        return None
    for k in range(1, len(lines)):
        if lines[k][1] < lines[k - 1][1] - 1e-12:
            v0 = lines[0][0]
            return (
                f"segment {k} slope {lines[k][1]:.6g} m³/s per hm³ is below "
                f"segment {k - 1} slope {lines[k - 1][1]:.6g} (concave); "
                f"max_of_lines would force q >= {envelope(segments, v0):.4g} "
                f"m³/s at {v0:.6g} hm³ where the curve gives "
                f"{curve(segments, v0):.4g} m³/s"
            )
    volumes = [0.0]
    if emin is not None and math.isfinite(emin):
        volumes.append(emin)
    for v in volumes:
        forced = envelope(segments, v)
        given = curve(segments, v)
        if forced > given + tol:
            return (
                f"max_of_lines would force q >= {forced:.4g} m³/s at "
                f"{v:.6g} hm³ where the curve gives {given:.4g} m³/s"
            )
    return None


def _find(items: Sequence[dict[str, Any]], ref: Any) -> dict[str, Any] | None:
    for item in items:
        if ref in (item.get("uid"), item.get("name")):
            return item
    return None


AUTO_SCOPE_MODES = ("on", "off", "convex_hull")
"""``--seepage-auto-scope`` values: ``on`` scopes ``segment_at_start``,
``convex_hull`` scopes gtopt's ``convex_hull`` seepage form (chord below,
curve above: fixed rows, valid SDDP cuts; needs a gtopt that has the
mode), ``off`` keeps ``max_of_lines`` everywhere."""


def scope_seepage_mode(
    planning: dict[str, Any],
    tol: float = DEFAULT_TOLERANCE,
    *,
    enabled: bool = True,
    mode: str = "segment_at_start",
) -> list[str]:
    """Scope ``segment_at_start`` to the non-convex seepage reservoirs.

    Does nothing (returns ``[]``) when ``model_options.seepage_mode`` is
    already set (explicit ``--seepage-mode`` / legacy profile).  Otherwise
    finds the reservoirs whose curve ``nonconvex_reason`` flags and logs
    one WARNING per reservoir with the reason.  With @p enabled
    (``--seepage-auto-scope on``, the default) it sets
    ``seepage_mode = segment_at_start`` and ``seepage_mode_reservoirs`` =
    those names; with ``enabled=False`` (``off``) the options are left
    unchanged (gtopt's ``max_of_lines`` everywhere) and the WARNING
    recommends the scoping.  @p mode is the scoped form:
    ``segment_at_start`` (PLP; the segment is re-selected from the trial
    volume, so SDDP cuts built at one trial are not valid at another) or
    ``convex_hull`` (``--seepage-auto-scope convex_hull``: the convex hull
    of the curve over the volume range, fixed rows, no trial dependence).
    Returns the flagged names (in reservoir-seepage order).
    """
    if (planning.get("options") or {}).get("model_options", {}).get("seepage_mode"):
        return []
    system = planning.get("system", {})
    reservoirs = system.get("reservoir_array", [])
    selected: list[str] = []
    for seep in system.get("reservoir_seepage_array", []):
        segments = seep.get("segments") or []
        rsv = _find(reservoirs, seep.get("reservoir"))
        if not segments or rsv is None:
            continue
        reason = nonconvex_reason(segments, _as_float(rsv.get("emin")), tol)
        if reason is None:
            continue
        name = str(rsv.get("name", rsv.get("uid")))
        if name in selected:
            continue
        selected.append(name)
        if enabled:
            _logger.warning(
                "Reservoir '%s' seepage curve ('%s') is not convex: %s. "
                "Scoping seepage_mode = %s to it (%s); the other "
                "reservoirs keep max_of_lines.",
                name,
                seep.get("name", ""),
                reason,
                mode,
                "segment chosen at the start-of-stage volume, as PLP"
                if mode == "segment_at_start"
                else "convex hull of the curve, fixed rows",
            )
        else:
            _logger.warning(
                "Reservoir '%s' seepage curve ('%s') is not convex: %s. "
                "--seepage-auto-scope off keeps max_of_lines for it; use "
                "--seepage-auto-scope on, or model_options.seepage_mode = "
                "segment_at_start with seepage_mode_reservoirs = ['%s'].",
                name,
                seep.get("name", ""),
                reason,
                name,
            )
    if selected and enabled:
        model_opts = planning.setdefault("options", {}).setdefault("model_options", {})
        model_opts["seepage_mode"] = mode
        model_opts["seepage_mode_reservoirs"] = list(selected)
    return selected


def exclude_hull_reservoirs(planning: dict[str, Any], names: list[str]) -> list[str]:
    """Keep the reservoirs @p names on gtopt's ``convex_hull`` seepage.

    ``--seepage-hull-reservoirs`` (default ``CIPRESES``): when a seepage
    mode other than ``convex_hull`` is set (``--seepage-mode``, the auto
    scope or ``--legacy-profile cen``), ``seepage_mode_reservoirs`` is
    narrowed so those reservoirs fall back to the built-in default.  CEN
    CIPRESES: the frozen steep segment 2 (1.337 m3/s per hm3 from 4.716
    hm3) caps the end-of-stage volume at 19.75 hm3 whenever a stage
    starts below 13 hm3 (Ojos de Agua carries 20.1 m3/s), infeasible in
    PLP too.  Returns the reservoirs moved to ``convex_hull``.
    """
    wanted = {n.strip().upper() for n in names if n.strip()}
    model_opts = (planning.get("options") or {}).get("model_options") or {}
    mode = model_opts.get("seepage_mode")
    if not wanted or not mode or mode == "convex_hull":
        return []
    system = planning.get("system", {})
    reservoirs = system.get("reservoir_array", [])
    with_seepage: list[str] = []
    for seep in system.get("reservoir_seepage_array", []):
        rsv = _find(reservoirs, seep.get("reservoir"))
        if rsv is None:
            continue
        rname = str(rsv.get("name", rsv.get("uid")))
        if rname not in with_seepage:
            with_seepage.append(rname)
    scoped = model_opts.get("seepage_mode_reservoirs")
    if not scoped or "all" in [str(x) for x in scoped]:
        current = list(with_seepage)
    else:
        current = [str(x) for x in scoped]
    moved = [n for n in current if n.upper() in wanted]
    if not moved:
        return []
    keep = [n for n in current if n.upper() not in wanted]
    if keep:
        model_opts["seepage_mode_reservoirs"] = keep
    else:
        model_opts.pop("seepage_mode", None)
        model_opts.pop("seepage_mode_reservoirs", None)
    for n in moved:
        _logger.warning(
            "Reservoir '%s': seepage kept on convex_hull "
            "(--seepage-hull-reservoirs; seepage_mode %s applies to %s).",
            n,
            mode,
            keep or "no reservoir",
        )
    return moved
