# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--fuel-day-limits``: daily fuel limits as native elements.

The daily gas caps (``Gas_MaxOpDay<X>_<owner>``) and the daily fuel caps of
the solution (``FueMaxOffDay_<fuel>``) are ``daily_sum`` user constraints:
``sum heat_rate * generation * hours <= cap``.  gtopt has the same limit as
``Fuel.max_offtake_day`` [fuel unit/day] and, for several fuels, as
``FuelGroup.max_offtake_day`` [group unit/day], so ``native`` (default)
writes those fields and removes the rows.  ``constraints`` keeps the rows.

The fuel rows with a PLEXOS ``RHS Day`` (``Diesel_OffTakeDay``) are written
by the parser as one row per block with 1/24 of the cap.  PLEXOS adds the
burn of the calendar day (the slack it reports is the same in the 24 hours
of a day), which is what ``native`` writes.

``max_offtake_day`` is a rate: a day gets ``sum value * hours / 24``.  The
limit ``C`` of a window of ``h`` hours is thus written ``C * 24 / h`` on its
blocks, which gives back exactly ``C``.

A row stays a user constraint when the field would not say the same:

* the units of a fuel do not share one ratio coefficient / heat rate (the
  weight of the fuel in the group);
* a unit burns fuel by segments or without load, which the row does not see;
* another unit that can run burns the same fuel and is not in the row;
* its blocks are not the days gtopt cuts, or some block of the horizon has
  no limit.

One fuel with weight 1 and no daily limit yet takes ``Fuel.max_offtake_day``;
every other row becomes a ``FuelGroup``.
"""

from __future__ import annotations

import logging
import math
import re
from collections.abc import Callable, Collection, Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from .parsers import GAS_DAY_START_HOUR

logger = logging.getLogger(__name__)

#: ``--fuel-day-limits`` choices; the first is the default.
FUEL_DAY_LIMIT_MODES: tuple[str, ...] = ("native", "constraints")

#: At or above this limit [fuel unit] a day has no real cap.
_NO_LIMIT = 1.0e9

_NUM = r"[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?"
_TERM_RX = re.compile(rf'({_NUM})\s*\*\s*generator\("([^"]+)"\)\.generation')
_ROW_RX = re.compile(
    rf"^(?P<lhs>.*?)<=\s*(?P<rhs>{_NUM})\s*"
    r"(?:,\s*for\(\s*block\s+in\s*\{(?P<blocks>[\d,\s]+)\}\s*\)\s*)?$",
    re.S,
)
_DAY_HOURS = 24.0


@dataclass
class DayLimitReport:
    """What :func:`lift_fuel_day_limits` did."""

    #: fuel -> names of the rows it replaces
    native: dict[str, list[str]] = field(default_factory=dict)
    #: fuel group -> names of the rows it replaces
    groups: dict[str, list[str]] = field(default_factory=dict)
    #: row family (its ``directive.scope``, or the row name) -> why it stays
    kept: dict[str, str] = field(default_factory=dict)


@dataclass(frozen=True)
class _Row:
    name: str
    burn: Mapping[str, float]
    #: limit [fuel unit] of the day that ends in each block of the row; only
    #: the blocks of the case (a shorter horizon keeps the rows of the week)
    limit: Mapping[int, float]
    penalty: float
    #: the constant after ``<=``
    tail: float


class _NotNative(ValueError):
    """The row family has to stay a user constraint."""


def _peak(value: Any) -> float:
    if isinstance(value, (list, tuple)):
        return max((_peak(v) for v in value), default=0.0)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return math.inf  # a schedule file or no value: it may run
    return float(value)


def _parse(uc: Mapping[str, Any], block_uids: Sequence[int]) -> _Row:
    m = _ROW_RX.match(str(uc.get("expression", "")).strip())
    if m is None:
        raise _NotNative("not a plain '<=' row")
    terms = _TERM_RX.findall(m["lhs"])
    if not terms or _TERM_RX.sub("", m["lhs"]).replace("+", "").strip():
        raise _NotNative("the row has other terms than generation")
    burn: dict[str, float] = {}
    for coef, name in terms:
        burn[name] = burn.get(name, 0.0) + float(coef)
    blocks = (
        [int(b) for b in m["blocks"].replace(" ", "").split(",") if b]
        if m["blocks"]
        else list(block_uids)
    )
    rhs = uc.get("rhs")
    if rhs is None:
        by_block = dict.fromkeys(block_uids, float(m["rhs"]))
    else:
        flat = [v for row in rhs for v in row] if isinstance(rhs, list) else []
        if len(flat) != len(block_uids):
            raise _NotNative("the rhs is not one value per block")
        by_block = dict(zip(block_uids, map(float, flat), strict=True))
    limit = {b: by_block[b] for b in blocks if b in by_block}
    return _Row(
        name=str(uc.get("name")),
        burn=burn,
        limit=limit,
        penalty=float(uc.get("penalty") or 0.0),
        tail=float(m["rhs"]),
    )


def _day_of_block(
    hours: Mapping[int, float], uids: Iterable[int], start_hour: float
) -> dict[int, int]:
    """Day of each block, the rule of ``gtopt/day_windows.hpp``."""
    out: dict[int, int] = {}
    elapsed = 0.0
    for uid in uids:
        mid = elapsed + 0.5 * hours[uid] - start_hour
        out[uid] = math.floor(mid / _DAY_HOURS + 1e-9)
        elapsed += hours[uid]
    return out


def _day_rates(
    rows: Sequence[_Row], hours: Mapping[int, float], start: float
) -> dict[int, float]:
    """``{block: fuel unit/day}`` when *rows* are the days from *start*."""
    days: dict[int, list[int]] = {}
    for uid, day in _day_of_block(hours, hours, start).items():
        days.setdefault(day, []).append(uid)
    rates: dict[int, float] = {}
    for blocks in days.values():
        owners = [r for r in rows if set(blocks) & set(r.limit)]
        if len(owners) != 1 or not set(blocks) <= set(owners[0].limit):
            raise _NotNative("the rows are not one per day of the horizon")
        row = owners[0]
        # ``daily_sum`` reads the limit of the last block of the day.
        cap = row.limit[blocks[-1]]
        if not 0.0 <= cap < _NO_LIMIT:
            raise _NotNative("a day of the horizon has no limit")
        span = sum(hours[b] for b in blocks)
        rates.update(dict.fromkeys(blocks, cap * _DAY_HOURS / span))
    return rates


def _hourly_rates(row: _Row, hours: Mapping[int, float]) -> dict[int, float]:
    """``{block: fuel unit/day}`` of a row with 1/24 of the cap per block."""
    if set(row.limit) != set(hours):
        raise _NotNative("some block of the horizon has no limit")
    rates: dict[int, float] = {}
    for uid in hours:
        rate = row.limit[uid] * _DAY_HOURS
        if not 0.0 <= rate < _NO_LIMIT:
            raise _NotNative("a day of the horizon has no limit")
        # The text of the row has the cap before the division by 24.
        exact = math.isclose(rate, row.tail, rel_tol=1e-6)
        rates[uid] = row.tail if exact else rate
    return rates


def _check_windows(
    rows: Sequence[_Row], hours: Mapping[int, float], start: float
) -> None:
    """A row with its own block list must be one day, not several."""
    day = _day_of_block(hours, hours, start)
    for row in rows:
        if len({day[b] for b in row.limit}) != 1:
            raise _NotNative("the rows are not one per day of the horizon")


def _fuel_weights(
    rows: Sequence[_Row],
    generators: Mapping[str, Mapping[str, Any]],
    consumers: Mapping[str, Sequence[str]],
    name_of: Mapping[Any, str],
    noload: Collection[str],
) -> dict[str, float]:
    """``{fuel: weight}`` when every row is ``sum weight * burn of fuel``."""
    burn = rows[0].burn
    if any(r.burn != burn or r.penalty != rows[0].penalty for r in rows):
        raise _NotNative("the days have different units or penalties")
    weights: dict[str, float] = {}
    for name, coef in burn.items():
        gen = generators.get(name)
        if gen is None or gen.get("fuel") is None:
            raise _NotNative(f"{name} has no fuel")
        rate = gen.get("heat_rate")
        if not isinstance(rate, (int, float)) or rate <= 0.0 or coef <= 0.0:
            raise _NotNative(f"{name} has no single heat rate")
        if gen.get("heat_rate_segments"):
            raise _NotNative(f"{name} has a heat rate per segment")
        if name in noload:
            raise _NotNative(f"{name} burns fuel without load")
        fuel = name_of.get(gen["fuel"], str(gen["fuel"]))
        weight = coef / rate
        if math.isclose(weight, 1.0, rel_tol=1e-9):
            weight = 1.0
        if not math.isclose(weights.setdefault(fuel, weight), weight, rel_tol=1e-9):
            raise _NotNative(
                f"the coefficient of {name} is not its heat rate times the "
                f"weight of {fuel}"
            )
    for fuel in weights:
        others = [
            g
            for g in consumers.get(fuel, ())
            if g not in burn and _peak(generators[g].get("pmax")) > 0.0
        ]
        if others:
            raise _NotNative(f"{', '.join(others[:3])} burn {fuel} outside the row")
    return weights


def _is_real_week(stage: Mapping[str, Any]) -> bool:
    """A chronological stage from midnight that is no typical period."""
    return bool(
        stage.get("chronological")
        and stage.get("period_hours") is None
        and not stage.get("periodic")
        and not stage.get("start_hour")
    )


def _new_group(
    system: dict[str, Any], scope: str, weights: Mapping[str, float]
) -> dict[str, Any]:
    """Append the ``FuelGroup`` of the row family *scope* to *system*."""
    groups = system.setdefault("fuel_group_array", [])
    group: dict[str, Any] = {
        "uid": max((g["uid"] for g in groups), default=0) + 1,
        "name": scope.replace(":", "_"),
        "fuels": list(weights),
    }
    if set(weights.values()) != {1.0}:
        group["coefficients"] = list(weights.values())
    groups.append(group)
    return group


def lift_fuel_day_limits(
    planning: Mapping[str, Any],
    constraints: Sequence[dict[str, Any]],
    *,
    mode: str = FUEL_DAY_LIMIT_MODES[0],
    selected: Callable[[Mapping[str, Any]], bool] = lambda _uc: True,
    day_budgets: Collection[str] = (),
) -> tuple[list[dict[str, Any]], DayLimitReport]:
    """Move the daily fuel rows of *constraints* to fuels and fuel groups.

    Writes ``planning["system"]`` in place and returns the rows that stay.
    Rows for which *selected* is false are not touched.  *day_budgets* names
    the rows that hold 1/24 of a PLEXOS ``RHS Day`` in every hour.
    """
    if mode not in FUEL_DAY_LIMIT_MODES:
        raise ValueError(
            f"--fuel-day-limits must be one of {', '.join(FUEL_DAY_LIMIT_MODES)} "
            f"(got {mode!r})"
        )
    report = DayLimitReport()
    simulation = planning.get("simulation") or {}
    stages = simulation.get("stage_array") or []
    # One stage of real hours: the only shape where the rows and the field
    # cut the same days.
    if mode != "native" or len(stages) != 1 or not _is_real_week(stages[0]):
        return list(constraints), report

    families: dict[str, list[dict[str, Any]]] = {}
    for uc in constraints:
        if uc.get("active") in (False, 0) or not selected(uc):
            continue
        scope = str((uc.get("directive") or {}).get("scope") or "")
        if uc.get("daily_sum"):
            if (
                scope.startswith(("gas_maxopday:", "fuel:"))
                and uc.get("constraint_type") == "energy"
            ):
                families.setdefault(scope, []).append(uc)
        elif str(uc.get("name")) in day_budgets:
            families.setdefault(str(uc["name"]), []).append(uc)
    if not families:
        return list(constraints), report

    system = planning["system"]
    fuels = {str(f["name"]): f for f in system.get("fuel_array", [])}
    name_of = {f["uid"]: n for n, f in fuels.items() if "uid" in f}
    generators = {str(g["name"]): g for g in system.get("generator_array", [])}
    consumers: dict[str, list[str]] = {}
    for name, gen in generators.items():
        if (ref := gen.get("fuel")) is not None:
            consumers.setdefault(name_of.get(ref, str(ref)), []).append(name)
    unit_of = {g.get("uid"): n for n, g in generators.items()}
    noload = {
        unit_of.get(c.get("generator"), str(c.get("generator")))
        for c in system.get("commitment_array", [])
        if c.get("noload_fuel")
    }
    hours = {
        int(b["uid"]): float(b.get("duration", 1.0)) for b in simulation["block_array"]
    }

    lifted: set[int] = set()
    for scope, ucs in families.items():
        try:
            # A row with no block of the case limits nothing.
            rows = [r for r in (_parse(uc, list(hours)) for uc in ucs) if r.limit]
            if not rows:
                raise _NotNative("no day of the horizon has a limit")
            weights = _fuel_weights(rows, generators, consumers, name_of, noload)
            if not set(weights) <= set(fuels):
                raise _NotNative("the fuel is unknown")
            start = float(GAS_DAY_START_HOUR) if len(ucs) > 1 else 0.0
            if ucs[0].get("daily_sum"):
                if len(ucs) > 1:
                    _check_windows(rows, hours, start)
                rates = _day_rates(rows, hours, start)
            else:
                rates = _hourly_rates(rows[0], hours)
        except _NotNative as why:
            report.kept[scope] = str(why)
            continue
        first = next(iter(weights))
        if weights == {first: 1.0} and "max_offtake_day" not in fuels[first]:
            owner = fuels[first]
            report.native[first] = [r.name for r in rows]
        else:
            owner = _new_group(system, scope, weights)
            report.groups[owner["name"]] = [r.name for r in rows]
        values = [rates[b] for b in hours]
        owner["max_offtake_day"] = values[0] if len(set(values)) == 1 else [values]
        if start:
            owner["offtake_day_start_hour"] = start
        if rows[0].penalty > 0.0:
            owner["max_offtake_day_cost"] = rows[0].penalty
        lifted.update(id(uc) for uc in ucs)

    if lifted:
        logger.info(
            "--fuel-day-limits native: %d daily row(s) -> max_offtake_day of "
            "%d fuel(s) and %d fuel group(s)",
            len(lifted),
            len(report.native),
            len(report.groups),
        )
    for scope, reason in report.kept.items():
        logger.info("--fuel-day-limits: %s stays a constraint: %s", scope, reason)
    return [uc for uc in constraints if id(uc) not in lifted], report
