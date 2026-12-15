# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--infeasible-schedule``: hard schedule rows the elements cannot meet.

PLEXOS Data-File schedules (``GEN_BAT_<bat>`` = 12.4852 MW in hours 16-19
of CEN PCP 2026-05-25) can force a value on an element that the same
bundle makes unavailable (``Gen_Rating = 0`` -> ``pmax 0``) or that its
energy cannot sustain (``eini 0``, no charging).  PLEXOS prices such a
row with a penalty or ignores the element; emitted hard it makes the
gtopt LP infeasible at presolve (``0 >= 12.604``).

:func:`check_infeasible_schedules` bounds the left-hand side of every
hard, per-block ``>=`` / ``=`` user constraint whose terms are all on
bounded, non-negative columns (``generator.generation``,
``battery.charge`` / ``.discharge``, ``commitment.status``): the largest
value it can take per hour is ``sum c * ub`` over its positive terms.
An hour whose right-hand side exceeds it is infeasible.  For a row on a
single battery discharge term it also checks the energy the forced
discharge needs against the stored energy when the battery cannot
charge.  Rows with other accessors, period sums or block domains are not
checked (no cheap bound).

Modes: ``drop`` (default) neutralises the infeasible hours of a ``>=``
row (never-binding right-hand side; a row with a scalar right-hand side,
or an equality, is dropped),
``soft`` keeps the row with a VOLL-scale penalty (``demand_fail_cost``
per MW of violation and hour, the energy equivalent of unserved load),
``keep`` only warns (former behaviour).  Every hit is logged as a
WARNING with its name, hours and values.
"""

from __future__ import annotations

import logging
import re
from dataclasses import dataclass, field, replace

from .entities import PlexosCase, UserConstraintSpec, generator_is_zero_pmax

logger = logging.getLogger(__name__)

#: ``--infeasible-schedule`` choices; the first is the default.
INFEASIBLE_SCHEDULE_MODES = ("drop", "soft", "keep")

#: Right-hand side that never binds a ``>=`` row (the writer's sentinel).
NEVER_BINDING = -100000.0
#: Values at or beyond this magnitude are "no limit" sentinels.
_OPEN = 1e4 - 1.0
_TOL = 1e-6
_DEFAULT_VOLL = 1000.0

_TERM_RE = re.compile(
    r'([+-])?\s*([0-9.]+(?:[eE][+-]?\d+)?)\s*\*\s*(\w+)\("([^"]+)"\)\.(\w+)'
)
_OP_RE = re.compile(r"(>=|<=|=)\s*(-?[0-9.]+(?:[eE][+-]?\d+)?)\s*;?\s*$")


@dataclass
class ScheduleHit:
    """One infeasible schedule row."""

    name: str
    hours: list[int] = field(default_factory=list)
    rhs: float = 0.0
    lhs_max: float = 0.0
    reason: str = "capacity"
    equality: bool = False


def _hourly(scalar: float, profile: tuple[float, ...], n: int) -> list[float]:
    if profile:
        vals = list(profile[:n])
        return vals + [vals[-1]] * (n - len(vals))
    return [scalar] * n


class _Bounds:  # pylint: disable=too-few-public-methods
    """Hourly upper bound of the supported accessors."""

    def __init__(self, case: PlexosCase, n: int) -> None:
        self.n = n
        self.gen = {g.name: g for g in case.generators}
        self.bat = {b.name: b for b in case.batteries}
        self.committed = {c.generator_name for c in case.commitments}

    def upper(self, cls: str, name: str, attr: str) -> list[float] | None:
        """Per-hour upper bound (``None``: unsupported / unknown element)."""
        if cls == "generator" and attr == "generation":
            g = self.gen.get(name)
            if g is None:
                return None
            if generator_is_zero_pmax(g):
                return [0.0] * self.n
            if g.pmax_segments:
                return None
            return _hourly(g.pmax, g.pmax_profile, self.n)
        if cls == "battery" and attr in ("charge", "discharge"):
            b = self.bat.get(name)
            if b is None:
                return None
            scalar = b.pmax_discharge if attr == "discharge" else b.pmax_charge
            if b.out_of_service:
                return [0.0] * self.n
            return _hourly(scalar, b.power_profile, self.n)
        if cls == "commitment" and attr == "status":
            return [1.0] * self.n
        return None


def _row_check(  # pylint: disable=too-many-return-statements
    uc: UserConstraintSpec, bounds: _Bounds
) -> ScheduleHit | None:
    expr = uc.expression
    if uc.penalty > 0.0 or uc.active is False or uc.daily_sum or "for(" in expr:
        return None
    op_m = _OP_RE.search(expr)
    if op_m is None or op_m.group(1) == "<=":
        return None
    lhs = expr[: op_m.start()]
    terms = list(_TERM_RE.finditer(lhs))
    if not terms or len(terms) != lhs.count("*"):
        return None
    n = bounds.n
    lhs_max = [0.0] * n
    battery_terms: list[tuple[str, float]] = []
    for t in terms:
        coef = float(t.group(2)) * (-1.0 if t.group(1) == "-" else 1.0)
        ub = bounds.upper(t.group(3), t.group(4), t.group(5))
        if ub is None:
            return None
        if coef > 0.0:
            lhs_max = [a + coef * u for a, u in zip(lhs_max, ub, strict=True)]
        if t.group(3) == "battery" and t.group(5) == "discharge":
            battery_terms.append((t.group(4), coef))
    scalar = float(op_m.group(2))
    rhs = list(uc.rhs_profile[:n]) if uc.rhs_profile else [scalar] * n
    hours = [
        h
        for h, (r, m) in enumerate(zip(rhs, lhs_max, strict=False))
        if abs(r) < _OPEN and r > m + _TOL
    ]
    eq = op_m.group(1) == "="
    if hours:
        return ScheduleHit(
            uc.name,
            hours,
            max(rhs[h] for h in hours),
            min(lhs_max[h] for h in hours),
            equality=eq,
        )
    if len(terms) == 1 and len(battery_terms) == 1:
        bat = bounds.bat[battery_terms[0][0]]
        coef = battery_terms[0][1]
        if bat.pmax_charge <= 0.0 or bat.out_of_service:
            forced = [h for h, r in enumerate(rhs) if 0.0 < r < _OPEN]
            need = sum(rhs[h] / coef for h in forced) / max(bat.output_efficiency, 1e-9)
            have = max(bat.eini - bat.emin, 0.0)
            if forced and need > have + _TOL:
                return ScheduleHit(
                    uc.name, forced, need, have, reason="energy", equality=eq
                )
    return None


def check_infeasible_schedules(
    case: PlexosCase, mode: str = "drop", voll: float | None = None
) -> tuple[PlexosCase, list[ScheduleHit]]:
    """Detect (and per ``mode`` relax) the infeasible hard schedule rows."""
    if mode not in INFEASIBLE_SCHEDULE_MODES:
        raise ValueError(
            f"--infeasible-schedule must be one of "
            f"{', '.join(INFEASIBLE_SCHEDULE_MODES)} (got {mode!r})"
        )
    n = max(1, case.bundle.n_days) * 24
    bounds = _Bounds(case, n)
    penalty = voll if voll and voll > 0.0 else _DEFAULT_VOLL
    hits: list[ScheduleHit] = []
    out: list[UserConstraintSpec] = []
    for uc in case.user_constraints:
        hit = _row_check(uc, bounds)
        if hit is None:
            out.append(uc)
            continue
        hits.append(hit)
        unit = "MWh needed vs stored" if hit.reason == "energy" else "MW vs max LHS"
        logger.warning(
            "infeasible schedule %s (%s): forces %.4g %s %.4g in %d hour(s) "
            "(first h%d); --infeasible-schedule %s",
            uc.name,
            hit.reason,
            hit.rhs,
            unit,
            hit.lhs_max,
            len(hit.hours),
            hit.hours[0] + 1,
            mode,
        )
        if mode == "keep":
            out.append(uc)
        elif mode == "soft":
            out.append(replace(uc, penalty=penalty))
        elif uc.rhs_profile and not hit.equality:
            prof = list(uc.rhs_profile)
            for h in hit.hours:
                prof[h] = NEVER_BINDING
            out.append(replace(uc, rhs_profile=tuple(prof)))
        # drop of a scalar-RHS or equality row: not emitted
    if not hits:
        return case, hits
    return replace(case, user_constraints=tuple(out)), hits


__all__ = [
    "INFEASIBLE_SCHEDULE_MODES",
    "NEVER_BINDING",
    "ScheduleHit",
    "check_infeasible_schedules",
]
