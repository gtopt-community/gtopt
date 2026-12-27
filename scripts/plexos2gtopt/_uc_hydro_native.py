# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--plexos-hydro-ucs``: hydro rules of PLEXOS as rules on the water.

PLEXOS writes some river rules as limits on the power of a plant.  With
``flow`` they leave the PLEXOS user constraints and become limits on the
water [m³/s], turbined plus spilled:

* smallest flow below a plant: ``PANGUEcaudal_min_diario`` (daily mean),
  ``ANGOSTURAeco`` and ``MACHICURAmin`` (every hour).  The limit is the MW of
  the row over the production factor of the units: 691 MWh per day at
  0.72 MW/(m³/s) are the 40 m³/s of the order.
* largest net drawdown of a lake in a day: ``RALCOramp_max_e1`` / ``e2``.
  Their right-hand side is ``24 * factor * (inflow + drawdown)``
  (``Hydro_MaxRampDay.csv``), so the drawdown is that flow less the natural
  inflow plus the water that leaves the lake by other arcs (its ecological
  flow).  A limit that does not change in the week was made with the inflow of
  its first day, and so is the drawdown.  Spilled water lowers the lake too
  and counts.

The numbers come from the PLEXOS rows: nothing is fixed here but their names.
The power stays as the measure of the turbined flow (``generation / factor``),
which the daily case maps to its own units.  A row that cannot be changed
exactly stays as PLEXOS has it, and the report says why.
"""

from __future__ import annotations

import logging
import re
from collections.abc import Mapping
from dataclasses import dataclass
from typing import Any

from ._ralco_budget import _peak, _spill_refs

logger = logging.getLogger(__name__)

HYDRO_UC_MODES = ("flow", "plexos")

HOURS_PER_DAY = 24
#: Production factors of one plant that differ by less than this are equal.
_SAME = 1e-9

_NUM = r"\d+(?:\.\d+)?(?:[eE][+-]?\d+)?"
_TERM_RE = re.compile(
    rf"(?P<sign>[+-]?)\s*(?:(?P<coeff>{_NUM})\s*\*\s*)?"
    r"(?P<ref>\w+\([\"'](?P<name>[^\"']+)[\"']\)\.(?P<attr>\w+))\s*"
)
_ROW_RE = re.compile(rf"^(?P<lhs>.*?)(?P<op><=|>=)\s*(?P<rhs>-?{_NUM})\s*$", re.S)


@dataclass(frozen=True)
class _Rule:
    """A PLEXOS row and the rule of the river that replaces it."""

    name: str
    text: str
    drawdown: bool = False


RULES: dict[str, _Rule] = {
    "PANGUEcaudal_min_diario": _Rule(
        "PANGUE_caudal_min_diario", "smallest daily mean flow below Pangue"
    ),
    "PANGUEmin": _Rule("PANGUE_caudal_min", "smallest flow below Pangue"),
    "ANGOSTURAeco": _Rule(
        "ANGOSTURA_caudal_ecologico", "ecological flow below Angostura"
    ),
    "MACHICURAmin": _Rule("MACHICURA_caudal_min", "smallest flow below Machicura"),
    "RALCOramp_max_e1": _Rule(
        "RALCO_descenso_diario", "largest net drawdown of Ralco in a day", True
    ),
    "RALCOramp_max_e2": _Rule(
        "RALCO_descenso_diario_reserva",
        "largest net drawdown of Ralco in a day, reserves included",
        True,
    ),
}


class _Keep(ValueError):
    """Why a row stays as PLEXOS has it."""


@dataclass(frozen=True)
class _Term:
    coeff: float
    ref: str
    name: str


def _parse(expression: str) -> tuple[list[_Term], str, float]:
    row = _ROW_RE.match(expression)
    if row is None:
        raise _Keep("not a plain linear row")
    terms: list[_Term] = []
    lhs, at = row["lhs"].strip(), 0
    while at < len(lhs):
        m = _TERM_RE.match(lhs, at)
        if m is None or (terms and not m["sign"]):
            raise _Keep("not a plain linear row")
        coeff = float(m["coeff"] or 1.0) * (-1.0 if m["sign"] == "-" else 1.0)
        terms.append(_Term(coeff, m["ref"], m["name"]))
        at = m.end()
    return terms, row["op"], float(row["rhs"])


def _hours(value: Any) -> list[float]:
    """The hourly values of a one-stage field, or its single number."""
    while isinstance(value, list) and value and isinstance(value[0], list):
        if len(value) != 1:
            raise _Keep("more than one stage or scenario")
        value = value[0]
    if isinstance(value, list):
        return [float(v) for v in value]
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return [float(value)]
    raise _Keep("a schedule that is not in the case")


def _day_mean(value: Any, day: int) -> float:
    hours = _hours(value)
    if len(hours) == 1:
        return hours[0]
    part = hours[day * HOURS_PER_DAY : (day + 1) * HOURS_PER_DAY]
    return sum(part) / len(part)


@dataclass
class _Plant:
    """The units of a row: their factor and the junction they take from."""

    factor: float
    junction: str
    units: list[_Term]
    others: list[_Term]


def _plant(system: Mapping[str, Any], terms: list[_Term]) -> _Plant:
    generators = {g["name"]: g for g in system.get("generator_array") or []}
    turbines = {t.get("generator"): t for t in system.get("turbine_array") or []}
    starts = {w["name"]: w["junction_a"] for w in system.get("waterway_array") or []}
    factors: set[float] = set()
    junctions: set[str] = set()
    units: list[_Term] = []
    others: list[_Term] = []
    for term in terms:
        if not term.ref.startswith("generator("):
            others.append(term)
            continue
        turbine = turbines.get(term.name)
        if turbine is None:
            # a unit in maintenance has no turbine; it gives no water either
            if _peak(generators.get(term.name, {}).get("pmax")):
                raise _Keep(f"{term.name} has power and no turbine")
            units.append(term)
            continue
        factor = turbine.get("production_factor")
        if isinstance(factor, bool) or not isinstance(factor, (int, float)):
            raise _Keep(f"the production factor of {term.name} is not constant")
        junction = turbine.get("junction_a", starts.get(turbine.get("waterway")))
        if factor <= 0.0 or junction is None:
            raise _Keep(f"{term.name} takes no water")
        factors.add(float(factor))
        junctions.add(str(junction))
        units.append(term)
    if not factors:
        raise _Keep("no unit with a turbine")
    if max(factors) - min(factors) > _SAME * max(factors) or len(junctions) != 1:
        raise _Keep("its units have different production factors or intakes")
    return _Plant(max(factors), junctions.pop(), units, others)


def _sum(terms: list[tuple[float, str]]) -> str:
    text = ""
    for coeff, ref in terms:
        sign = " - " if coeff < 0 else " + "
        text += f"{sign if text else sign.strip().strip('+')}{abs(coeff):.12g} * {ref}"
    return text


def _limits(row: Mapping[str, Any], rhs: float, days: int) -> list[float]:
    """The right-hand side of every day; an hourly row has one value."""
    if row.get("rhs") is None:
        return [rhs] * days
    hours = _hours(row["rhs"])
    if len(set(hours)) == 1:
        return [hours[0]] * days
    out = []
    for d in range(days):
        part = set(hours[d * HOURS_PER_DAY : (d + 1) * HOURS_PER_DAY])
        if len(part) != 1:
            raise _Keep("its limit changes inside a day")
        out.append(part.pop())
    return out


def _lake(system: Mapping[str, Any], junction: str) -> dict[str, Any] | None:
    lakes = system.get("reservoir_array") or []
    return next((r for r in lakes if r.get("junction") == junction), None)


def _smallest_flow(
    system: Mapping[str, Any], row: dict[str, Any], op: str, rhs: float, plant: _Plant
) -> dict[str, float]:
    """``factor * (turbined + spilled) >= MW`` -> ``turbined + spilled >= m³/s``."""
    if op != ">=":
        raise _Keep("not a smallest value")
    scale = {t.coeff for t in plant.units}
    if len(scale) != 1 or min(scale) <= 0.0:
        raise _Keep("its units have different coefficients")
    per_flow = scale.pop() * plant.factor
    lake = _lake(system, plant.junction)
    spill = _spill_refs(system, lake) if lake is not None else []
    for term in plant.others:
        if not re.match(r"(waterway|reservoir|junction)\(", term.ref):
            raise _Keep(f"it also has {term.ref}")
        # PLEXOS already counts this spill: the same water, once
        if term.ref not in spill:
            spill.append(term.ref)
    daily = bool(row.get("daily_sum"))
    given = set(_hours(row["rhs"])) if row.get("rhs") is not None else {rhs}
    if len(given) != 1:
        raise _Keep("its limit changes with time")
    flow = given.pop() / per_flow / (HOURS_PER_DAY if daily else 1)
    terms = [(1.0 / plant.factor, t.ref) for t in plant.units]
    terms += [(1.0, ref) for ref in spill]
    bound = flow * (HOURS_PER_DAY if daily else 1)
    row["expression"] = f"{_sum(terms)} >= {bound:.12g}"
    row.pop("rhs", None)
    return {"m3s": round(flow, 4)}


def _drawdown(
    system: Mapping[str, Any], row: dict[str, Any], op: str, rhs: float, plant: _Plant
) -> dict[str, float]:
    """``energy <= 24 factor (inflow + drawdown)`` -> ``net extraction <= drawdown``."""
    if op != "<=" or not row.get("daily_sum"):
        raise _Keep("not a daily budget")
    if any(t.coeff != 1.0 for t in plant.units):
        raise _Keep("its units have different coefficients")
    lake = _lake(system, plant.junction)
    if lake is None:
        raise _Keep("its plant has no lake")
    if any(not t.ref.startswith("reserve_provision(") for t in plant.others):
        raise _Keep("it has terms that are neither units nor reserves")
    inflows = [
        f for f in system.get("flow_array") or [] if f.get("junction") == plant.junction
    ]
    if any(f.get("direction", 1) != 1 for f in inflows):
        raise _Keep("an outflow at the lake")
    fixed = []
    for arc in system.get("waterway_array") or []:
        if plant.junction == arc.get("junction_b"):
            raise _Keep(f"{arc['name']} brings water to the lake")
        spill = str(arc["name"]).lower().startswith("vert_")
        if plant.junction != arc.get("junction_a") or spill:
            continue
        if arc.get("fmin") != arc.get("fmax"):
            raise _Keep(f"the flow of {arc['name']} is not fixed")
        fixed.append(arc)

    given = _hours(row["rhs"]) if row.get("rhs") is not None else [rhs]
    days = max(1, len(given) // HOURS_PER_DAY)
    limits = _limits(row, rhs, days)
    held = len(set(limits)) == 1
    out = []
    for d, limit in enumerate(limits):
        at = 0 if held else d
        inflow = sum(_day_mean(f["discharge"], at) for f in inflows)
        other = sum(_day_mean(a["fmin"], at) for a in fixed)
        out.append(limit / HOURS_PER_DAY / plant.factor + other - inflow)
    if min(out) < 0.0:
        raise _Keep(f"its limit is below the inflow ({min(out):.2f} m3/s)")

    name = lake["name"]
    terms = [(1.0, f'reservoir("{name}").extraction')]
    capacity = _peak(lake.get("spillway_capacity"))
    if lake.get("spillway_cost") is not None and capacity != 0.0:
        terms.append((1.0, f'reservoir("{name}").drain'))
    terms += [(t.coeff / plant.factor, t.ref) for t in plant.others]
    row["expression"] = f"{_sum(terms)} <= {HOURS_PER_DAY * out[0]:.12g}"
    row.pop("rhs", None)
    if not held:
        row["rhs"] = [[HOURS_PER_DAY * v for v in out for _ in range(HOURS_PER_DAY)]]
    return {"m3s": round(out[0], 4), "m3s_min": round(min(out), 4)}


def apply_hydro_rules(
    system: dict[str, Any], mode: str = "flow", *, daily: bool | None = None
) -> dict[str, Any]:
    """Change the hydro rows of *system* in place; return the report.

    *daily*: only the rows on the sum of a day (``True``), only those of every
    hour (``False``) or all of them (``None``).  The converter writes the rows
    of every hour in its AMPL files before the river network is final, and
    keeps the daily ones in the JSON.
    """
    if mode not in HYDRO_UC_MODES:
        raise ValueError(f"--plexos-hydro-ucs: {mode!r} is not in {HYDRO_UC_MODES}")
    report: dict[str, Any] = {"mode": mode, "replaced": {}, "kept": {}}
    if mode == "plexos":
        return report
    rows = system.get("user_constraint_array") or []
    names = {str(r.get("name")) for r in rows}
    for row in rows:
        plexos = str(row.get("name"))
        rule = RULES.get(plexos)
        if rule is None or row.get("active") in (False, 0):
            continue
        if daily is not None and bool(row.get("daily_sum")) is not daily:
            continue
        change = _drawdown if rule.drawdown else _smallest_flow
        try:
            if rule.name in names:
                raise _Keep(f"the case already has {rule.name}")
            if row.get("penalty"):
                raise _Keep("it has a penalty in USD/MWh")
            terms, op, rhs = _parse(str(row.get("expression", "")))
            entry: dict[str, Any] = dict(
                change(system, row, op, rhs, _plant(system, terms))
            )
        except _Keep as why:
            report["kept"][plexos] = str(why)
            logger.warning("--plexos-hydro-ucs: %s stays as in PLEXOS: %s", plexos, why)
            continue
        row["name"] = rule.name
        row["description"] = (
            f"{rule.text}: {entry['m3s']:g} m3/s, turbined and spilled "
            f"(replaces the PLEXOS constraint '{plexos}')"
        )
        report["replaced"][plexos] = {"rule": rule.name, **entry}
    if done := report["replaced"]:
        logger.info(
            "--plexos-hydro-ucs: %s",
            ", ".join(f"{p} -> {e['rule']} {e['m3s']:g} m3/s" for p, e in done.items()),
        )
    return report
