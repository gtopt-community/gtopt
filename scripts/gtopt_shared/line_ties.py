# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Declare bus couplers as explicit zero-impedance ties.

Operator network data model bus couplers, bus sections and the auxiliary
buses of a corridor limit as ordinary branches with a placeholder
reactance (PLP ``plpcnfli.dat``: ``X = 0.1 Ω`` on the ``*_aux`` couplers;
PSR/COES: bus-section links of a fraction of an ohm).  gtopt already
treats a branch whose ``|X|/V²`` is below its tie floor as a
zero-impedance tie (equal bus angles, no flow term), but it cannot tell a
placeholder from a mistyped impedance, so it warns, and its sanity check
flags the branch as a kV-class outlier.

The converters know the source convention, so they write such a branch
as gtopt's documented explicit tie: ``reactance = 0`` (bus angles equal,
the flow limited by ``tmax_ab`` / ``tmax_ba`` only) and lossless.  Uids,
names, buses, ratings and ``active`` are untouched, so a corridor limit
carried by an aux-bus tie stays in force.

A branch is a coupler when its ``|X|/V²`` (``V`` = the line ``voltage``,
1 when absent, as gtopt computes it) is positive and below **either**

* gtopt's tie floor ``max(1e-6, 0.01 × median |X/V²|)``, the median
  over the branches with a scalar reactance ≠ 0 of the same line
  voltage (``PlanningLP::tiny_reactance_level_floors`` defaults,
  ``tiny_reactance_rel_scope = voltage_level``; only the relative part
  when the median itself is below 1e-6, i.e. per-unit or toy data whose
  every branch gtopt would treat as a tie), or
* 1/50 of the median of its kV class, with the class rule of gtopt's
  sanity check (``validate_planning_sanity.cpp``): ``transformer`` when
  both bus voltages are known (> 1 kV) and differ by more than 5 %, else
  the bus (or line) kV; a class needs at least 5 members.  This second
  test also requires an impedance that is not line-like: ``R`` absent or
  0, or ``X/R < 3``.  Overhead HV lines and cables have ``X/R`` of about
  3–8, so a genuine short line (``X/R`` ≥ 3) far below its class median
  keeps its reactance; a branch with an unknown (schedule-backed) ``R``
  is never declared by this test.

The first test only makes explicit what gtopt does anyway (the LP is
unchanged); the second one turns a near-zero branch into an exact tie.

Only scalar reactances are judged (schedule / file-backed values are
left alone).  ``coupler_mode = raw`` keeps the source values verbatim.
"""

from __future__ import annotations

import logging
import math
from collections import defaultdict
from collections.abc import Iterable, MutableMapping, Sequence
from typing import Any

logger = logging.getLogger(__name__)

#: ``--coupler-mode`` choices.
COUPLER_MODES = ("tie", "raw")
#: Clean default: declare couplers as explicit ties.
DEFAULT_COUPLER_MODE = "tie"

#: gtopt ``default_dc_line_reactance_threshold`` (absolute tie floor).
TIE_ABS_FLOOR = 1e-6
#: gtopt ``default_tiny_reactance_rel_threshold``.
TIE_REL_FLOOR = 0.01
#: gtopt ``SanityOptions::default_line_x_outlier_factor``.
CLASS_OUTLIER_FACTOR = 50.0
#: gtopt ``SanityOptions::default_line_x_min_class_size``.
CLASS_MIN_SIZE = 5

#: ``X/R`` at or above which a branch is line-like (class test only).
COUPLER_MAX_XR = 3.0

#: Per-line fields that drive a loss model; dropped from a declared tie.
_LOSS_FIELDS = (
    "resistance",
    "lossfactor",
    "loss_segments",
    "line_losses_mode",
    "loss_allocation_mode",
    "loss_envelope",
)


def _number(value: Any) -> float | None:
    """*value* as a finite float, ``None`` for schedules / names / None."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    out = float(value)
    return out if math.isfinite(out) else None


def _known_kv(value: float | None) -> float | None:
    """A voltage of 1 (or less) is the per-unit placeholder: unknown."""
    return value if value is not None and value > 1.0 else None


def _median(values: Sequence[float]) -> float:
    """Upper median (``nth_element`` at ``n // 2``, as gtopt does)."""
    return sorted(values)[len(values) // 2]


def _line_v(line: MutableMapping[str, Any]) -> float | None:
    """gtopt's ``line_repr_voltage``: the line kV, 1 when absent."""
    if "voltage" not in line or line["voltage"] is None:
        return 1.0
    v = _number(line["voltage"])
    return v if v is not None and v != 0.0 else None


def _bus_kv_lookup(buses: Iterable[MutableMapping[str, Any]]) -> dict[Any, float]:
    kv: dict[Any, float] = {}
    for bus in buses:
        v = _known_kv(_number(bus.get("voltage")))
        if v is None:
            continue
        for key in (bus.get("uid"), bus.get("name")):
            if key is not None:
                kv[key] = v
    return kv


def _kv_class(
    line: MutableMapping[str, Any], bus_kv: dict[Any, float], v_line: float
) -> str:
    va = bus_kv.get(line.get("bus_a"))
    vb = bus_kv.get(line.get("bus_b"))
    if va is not None and vb is not None and abs(va - vb) > 0.05 * max(va, vb):
        return "transformer"
    kv = va if va is not None else vb if vb is not None else _known_kv(v_line)
    if kv is None:
        return "p.u."
    return f"{round(kv * 10.0) / 10.0:g} kV"


def _coupler_like(line: MutableMapping[str, Any], x: float) -> bool:
    """No line-like impedance: ``R`` absent / 0, or ``X/R`` below 3."""
    if line.get("resistance") is None:
        return True
    r = _number(line.get("resistance"))
    if r is None:
        return False  # schedule / file-backed R: unknown, keep the line
    return r <= 0.0 or abs(x) / r < COUPLER_MAX_XR


def find_couplers(
    lines: Sequence[MutableMapping[str, Any]],
    buses: Iterable[MutableMapping[str, Any]] = (),
) -> list[int]:
    """Indices into *lines* of the branches to declare as ties."""
    bus_kv = _bus_kv_lookup(buses)
    x_eff: dict[int, float] = {}
    levels: dict[float, list[int]] = defaultdict(list)
    coupler_like: set[int] = set()
    classes: dict[str, list[int]] = defaultdict(list)
    for i, line in enumerate(lines):
        x = _number(line.get("reactance"))
        v = _line_v(line)
        if x is None or x == 0.0 or v is None:
            continue
        x_eff[i] = abs(x) / (v * v)
        levels[round(abs(v), 6)].append(i)
        if _coupler_like(line, x):
            coupler_like.add(i)
        classes[_kv_class(line, bus_kv, v)].append(i)
    if not x_eff:
        return []
    # gtopt's tie floor per line voltage level.  A level whose median
    # branch is itself below gtopt's absolute floor (per-unit / toy data in
    # an Ω field) has no couplers by that floor: only the relative part
    # applies there.
    floor: dict[int, float] = {}
    for members in levels.values():
        median = _median([x_eff[i] for i in members])
        level_floor = TIE_REL_FLOOR * median
        if median >= TIE_ABS_FLOOR:
            level_floor = max(TIE_ABS_FLOOR, level_floor)
        for i in members:
            floor[i] = level_floor
    class_floor: dict[int, float] = {}
    for members in classes.values():
        if len(members) < CLASS_MIN_SIZE:
            continue
        med = _median([x_eff[i] for i in members])
        for i in members:
            if i in coupler_like:
                class_floor[i] = med / CLASS_OUTLIER_FACTOR
    return sorted(
        i for i, xe in x_eff.items() if xe < floor[i] or xe < class_floor.get(i, 0.0)
    )


def declare_ties(
    lines: Sequence[MutableMapping[str, Any]],
    buses: Iterable[MutableMapping[str, Any]] = (),
    *,
    mode: str = DEFAULT_COUPLER_MODE,
) -> list[str]:
    """Rewrite the couplers of *lines* in place as explicit ties.

    Returns the names of the declared ties (empty in ``raw`` mode).  A
    declared tie gets ``reactance = 0`` and ``use_line_losses = false``;
    its loss fields are dropped.  Logs one INFO summary.
    """
    if mode not in COUPLER_MODES:
        raise ValueError(f"coupler_mode must be one of {COUPLER_MODES}, got {mode!r}")
    if mode == "raw":
        return []
    names: list[str] = []
    details: list[str] = []
    for i in find_couplers(lines, buses):
        line = lines[i]
        details.append(f"{line.get('name')} (X={line.get('reactance')} Ω)")
        line["reactance"] = 0.0
        line["use_line_losses"] = False
        for key in _LOSS_FIELDS:
            line.pop(key, None)
        names.append(str(line.get("name")))
    if names:
        logger.info(
            "coupler_mode=tie: %d bus coupler(s) written as explicit "
            "zero-impedance ties (reactance 0, lossless; ratings kept): %s",
            len(names),
            ", ".join(details),
        )
    return names
