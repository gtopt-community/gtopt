# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Replace PLEXOS user constraints that gtopt models natively.

Three passes over the converted :class:`~.entities.PlexosCase`, run on the
case handed to the writer (the PLEXOS-side comparison keeps the original
rows):

* **Ramps** (:func:`promote_native_ramps`): a hard operational row
  ``α · Σ_g (generation_g − generation_prev_g) <op> R`` (same ``α`` on
  every unit, a constant or per-hour RHS) is a ramp limit on the units'
  total.  One unit whose ``Commitment`` already carries a PLEXOS ramp →
  that ``Commitment.ramp_up`` / ``ramp_down`` is tightened; otherwise
  (several units, or one unit without its own commitment ramp) →
  ``Plant.ramp_up`` / ``ramp_down`` on that unit set (an existing Plant of
  exactly that set is reused).  A single-unit row on a commitment without
  ramps goes to a one-member Plant, not to the Commitment: a commitment
  ramp would turn a cost-free LP-relaxed status binary
  (:mod:`._commitment_policy`) and frees start-ups / shut-downs from the
  limit, while the Plant row is the PLEXOS row exactly.  PLEXOS intervals
  are hourly, so the RHS [MW per interval] is the rate in MW/h.  Rows
  with other terms (``MACHICURArampdownact``: a decision-variable
  activation) stay.
* **Charge sources** (:func:`promote_charge_sources`): the PLEXOS
  ``CRCA_<battery>`` row ``β·battery(B).charge − β·generator(G).generation
  <= 0`` becomes ``Battery.charge_source = G``.  Rows coupling several
  batteries to one plant (``CRCA_BAT_ALFALFAL_VR1``) stay.
* **Never binding** (:func:`drop_never_binding`): ``Σ c_g · generation_g
  <= R`` with every ``c_g > 0`` and ``Σ c_g · peak pmax_g <= R`` in every
  block cannot bind (``COLBUNmax``: 457 MW against a 208.8 MW unit) and is
  dropped.

:mod:`._uc_simplify` and :mod:`._uc_exact_native` run later, on the
assembled gtopt system.

Every replaced / dropped row is reported (name, target, reason) for the
provenance sidecar.
"""

from __future__ import annotations

import dataclasses
import logging
import math
import re
from collections.abc import Iterable
from typing import Any

from .entities import (
    BatterySpec,
    CommitmentSpec,
    GeneratorSpec,
    PlantSpec,
    PlexosCase,
    UserConstraintSpec,
)
from .uc_families import uc_family

logger = logging.getLogger(__name__)

#: One LHS term: optional sign, optional ``coef *``, ``kind("name").attr``.
_TERM_RE = re.compile(
    r"\s*(?P<sign>[+-])?\s*"
    r"(?:(?P<coef>(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?)\s*\*\s*)?"
    r"(?P<kind>[a-z_]+)\(\s*[\"'](?P<name>[^\"']+)[\"']\s*\)"
    r"\.(?P<attr>[A-Za-z_]+)\s*"
)
_OP_RE = re.compile(r"(<=|>=|==|=)")
_NUM_RE = re.compile(r"^\s*([+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?)\s*$")

#: Relative tolerance of the never-binding comparison.
_TOL = 1e-9


@dataclasses.dataclass(frozen=True)
class LinearRow:
    """``Σ coef · kind(name).attr  op  rhs`` (terms merged by reference)."""

    terms: dict[tuple[str, str, str], float]
    op: str
    rhs: float


def parse_linear(expression: str) -> LinearRow | None:
    """Parse a plain linear row of the gtopt constraint grammar.

    ``None`` for anything else (block filters, functions, several
    operators, a non-numeric RHS, ...).
    """
    parts = _OP_RE.split(expression)
    if len(parts) != 3:
        return None
    lhs, op, rhs_text = parts
    m_rhs = _NUM_RE.match(rhs_text)
    if m_rhs is None:
        return None
    terms: dict[tuple[str, str, str], float] = {}
    pos = 0
    first = True
    while pos < len(lhs):
        m = _TERM_RE.match(lhs, pos)
        if m is None or m.end() == pos:
            return None
        if not first and m["sign"] is None:
            return None  # two terms without an operator between them
        coef = float(m["coef"]) if m["coef"] is not None else 1.0
        if m["sign"] == "-":
            coef = -coef
        key = (m["kind"], m["name"], m["attr"])
        terms[key] = terms.get(key, 0.0) + coef
        pos = m.end()
        first = False
    if not terms:
        return None
    return LinearRow(terms=terms, op="=" if op == "==" else op, rhs=float(m_rhs[1]))


def _plain_hard(uc: UserConstraintSpec) -> bool:
    """A hard, active, per-block operational row with no special mode."""
    return (
        uc.active is not False
        and uc.penalty == 0.0
        and not uc.penalty_mode
        and not uc.daily_sum
        and not uc.scope
        and not uc.constraint_type
        and uc.directive is None
        and uc_family(uc.name, uc.family or None) == "operational"
    )


def _rhs_values(uc: UserConstraintSpec, row: LinearRow) -> tuple[float, ...]:
    """The per-hour RHS (``rhs_profile``) or the scalar as a 1-tuple."""
    return tuple(float(v) for v in uc.rhs_profile) or (row.rhs,)


# ── ramps ─────────────────────────────────────────────────────────────────


@dataclasses.dataclass(frozen=True)
class RampRow:
    """A pure ramp row: one direction on the sum of ``units``.

    ``values`` [MW/h] is a 1-tuple for a constant limit, else per hour.
    """

    name: str
    units: tuple[str, ...]
    direction: str  # "up" | "down"
    values: tuple[float, ...]


def classify_ramp(uc: UserConstraintSpec) -> RampRow | None:
    """``uc`` as a ramp limit on a unit sum, or ``None``."""
    if not _plain_hard(uc):
        return None
    row = parse_linear(uc.expression)
    if row is None or row.op == "=":
        return None
    cur: dict[str, float] = {}
    prev: dict[str, float] = {}
    for (kind, name, attr), coef in row.terms.items():
        if kind != "generator":
            return None
        if attr == "generation":
            cur[name] = coef
        elif attr == "generation_prev":
            prev[name] = coef
        else:
            return None
    if not cur or set(cur) != set(prev):
        return None
    alphas = set(cur.values())
    if len(alphas) != 1 or any(prev[g] != -c for g, c in cur.items()):
        return None
    alpha = alphas.pop()
    if alpha == 0.0:
        return None
    rhs = _rhs_values(uc, row)
    # α > 0:  α·Σ(p − p_prev) ≤ R  → up,   v = R/α
    #         α·Σ(p − p_prev) ≥ R  → down, v = −R/α
    # α < 0 (β = −α):  β·Σ(p_prev − p) ≤ R → down, v = R/β
    #                  β·Σ(p_prev − p) ≥ R → up,   v = −R/β
    upward = (alpha > 0.0) == (row.op == "<=")
    sign = 1.0 if row.op == "<=" else -1.0
    values = _collapse(tuple(sign * v / abs(alpha) for v in rhs))
    if any(v < 0.0 or not math.isfinite(v) for v in values):
        return None
    return RampRow(
        name=uc.name,
        units=tuple(cur),
        direction="up" if upward else "down",
        values=values,
    )


def _ramp_min(
    old: tuple[float, ...] | None, new: tuple[float, ...]
) -> tuple[float, ...] | None:
    """Elementwise tightest of two limits (1-tuples broadcast).

    ``old is None``: unset.  ``None`` back when the lengths cannot be
    combined (two different per-hour lengths).
    """
    if old is None:
        return _collapse(new)
    if len(old) == 1 or len(new) == 1 or len(old) == len(new):
        n = max(len(old), len(new))
        a = old * n if len(old) == 1 else old
        b = new * n if len(new) == 1 else new
        return _collapse(tuple(min(x, y) for x, y in zip(a, b, strict=True)))
    return None


def _collapse(values: tuple[float, ...]) -> tuple[float, ...]:
    """A constant profile as a 1-tuple."""
    return values[:1] if len(set(values)) == 1 else values


def _commitment_limit(
    scalar: float, profile: tuple[float, ...]
) -> tuple[float, ...] | None:
    """A Commitment ramp as values (``None``: unset — 0 means unset there)."""
    if profile:
        return tuple(profile)
    return (scalar,) if scalar > 0.0 else None


def _has_ramp(cmt: CommitmentSpec) -> bool:
    """The commitment already carries a PLEXOS ramp limit of its own."""
    return (
        cmt.ramp_up > 0.0
        or cmt.ramp_down > 0.0
        or bool(cmt.ramp_up_profile)
        or bool(cmt.ramp_down_profile)
    )


def _set_commitment_ramp(
    cmt: CommitmentSpec, direction: str, values: tuple[float, ...]
) -> CommitmentSpec | None:
    """``cmt`` with the tightened ramp; ``None`` when it cannot hold it."""
    if direction == "up":
        old = _commitment_limit(cmt.ramp_up, cmt.ramp_up_profile)
    else:
        old = _commitment_limit(cmt.ramp_down, cmt.ramp_down_profile)
    merged = _ramp_min(old, values)
    if merged is None:
        return None
    if len(merged) == 1:
        if merged[0] <= 0.0:
            return None  # a scalar 0 reads as "no ramp" on a CommitmentSpec
        fields: dict[str, Any] = {f"ramp_{direction}": merged[0]}
        fields[f"ramp_{direction}_profile"] = ()
    else:
        fields = {f"ramp_{direction}_profile": merged}
    return dataclasses.replace(cmt, **fields)


def _set_plant_ramp(
    plant: PlantSpec, direction: str, values: tuple[float, ...]
) -> PlantSpec | None:
    """``plant`` with the tightened ramp; ``None`` when lengths clash."""
    if direction == "up":
        old = plant.ramp_up_profile or (
            (plant.ramp_up,) if plant.ramp_up is not None else None
        )
    else:
        old = plant.ramp_down_profile or (
            (plant.ramp_down,) if plant.ramp_down is not None else None
        )
    merged = _ramp_min(old, values)
    if merged is None:
        return None
    return dataclasses.replace(plant, **_plant_ramp_fields(direction, merged))


def _plant_ramp_fields(direction: str, values: tuple[float, ...]) -> dict[str, Any]:
    """PlantSpec fields of one ramp direction (scalar or per-hour)."""
    if len(values) == 1:
        return {f"ramp_{direction}": values[0], f"ramp_{direction}_profile": ()}
    return {f"ramp_{direction}": None, f"ramp_{direction}_profile": values}


@dataclasses.dataclass
class NativeReport:
    """Rows replaced or dropped by this module (provenance sidecar)."""

    ramps: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    charge_sources: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    never_binding: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    eliminated: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    open_hours: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    #: Rows of :mod:`._uc_exact_native`: replaced, and kept with the reason.
    exact: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    left: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    mode: str = "ramps"  #: ``--plexos-native-ucs`` that made the report

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready form."""
        exact = (
            {"exact_to_native": self.exact, "native_shape_kept": self.left}
            if self.mode == "all"
            else {}
        )
        return {
            "ramps_to_native": self.ramps,
            "charge_sources_to_native": self.charge_sources,
            "never_binding_dropped": self.never_binding,
            "auxiliary_variables_eliminated": self.eliminated,
            "open_hours_tightened": self.open_hours,
            **exact,
        }


def promote_native_ramps(
    case: PlexosCase, report: NativeReport | None = None
) -> PlexosCase:
    """Replace the pure ramp user constraints by native ramps."""
    report = report if report is not None else NativeReport()
    commitments = {c.generator_name: i for i, c in enumerate(case.commitments)}
    cmts = list(case.commitments)
    plants = list(case.plants)
    plant_by_set = {frozenset(p.generator_names): i for i, p in enumerate(plants)}
    names = {p.name for p in plants}
    kept: list[UserConstraintSpec] = []
    for uc in case.user_constraints:
        ramp = classify_ramp(uc)
        if ramp is None:
            kept.append(uc)
            continue
        target = ""
        if (
            len(ramp.units) == 1
            and ramp.units[0] in commitments
            and _has_ramp(cmts[commitments[ramp.units[0]]])
        ):
            idx = commitments[ramp.units[0]]
            new_cmt = _set_commitment_ramp(cmts[idx], ramp.direction, ramp.values)
            if new_cmt is not None:
                cmts[idx] = new_cmt
                target = f"Commitment({ramp.units[0]}).ramp_{ramp.direction}"
        if not target:
            key = frozenset(ramp.units)
            if key in plant_by_set:
                idx = plant_by_set[key]
                new_plant = _set_plant_ramp(plants[idx], ramp.direction, ramp.values)
                if new_plant is None:
                    kept.append(uc)
                    continue
                plants[idx] = new_plant
            else:
                name = uc.name
                while name in names:
                    name += "_ramp"
                names.add(name)
                plant_by_set[key] = len(plants)
                plants.append(
                    PlantSpec(
                        name=name,
                        generator_names=ramp.units,
                        **_plant_ramp_fields(ramp.direction, ramp.values),
                    )
                )
                idx = plant_by_set[key]
            target = f"Plant({plants[idx].name}).ramp_{ramp.direction}"
        report.ramps.append(
            {
                "name": uc.name,
                "target": target,
                "units": list(ramp.units),
                "limit_mw_per_h": (
                    ramp.values[0] if len(ramp.values) == 1 else list(ramp.values)
                ),
            }
        )
        logger.info("user constraint %s -> native %s", uc.name, target)
    if not report.ramps:
        return case
    return dataclasses.replace(
        case,
        commitments=tuple(cmts),
        plants=tuple(plants),
        user_constraints=tuple(kept),
    )


# ── co-located charge sources ─────────────────────────────────────────────


def classify_charge_source(uc: UserConstraintSpec) -> tuple[str, str] | None:
    """``(battery, generator)`` of a ``charge ≤ generation`` row, or ``None``."""
    if not _plain_hard(uc):
        return None
    if uc.rhs_profile and any(float(v) != 0.0 for v in uc.rhs_profile):
        return None
    row = parse_linear(uc.expression)
    if row is None or row.rhs != 0.0 or row.op == "=" or len(row.terms) != 2:
        return None
    bat = [(k, c) for k, c in row.terms.items() if k[0] == "battery"]
    gen = [(k, c) for k, c in row.terms.items() if k[0] == "generator"]
    if len(bat) != 1 or len(gen) != 1:
        return None
    (bkey, bcoef), (gkey, gcoef) = bat[0], gen[0]
    if bkey[2] != "charge" or gkey[2] != "generation":
        return None
    if bcoef != -gcoef or bcoef == 0.0:
        return None
    # β·charge − β·gen ≤ 0 (β > 0) or −β·charge + β·gen ≥ 0
    if (bcoef > 0.0) != (row.op == "<="):
        return None
    return bkey[1], gkey[1]


def promote_charge_sources(
    case: PlexosCase, report: NativeReport | None = None
) -> PlexosCase:
    """Replace ``charge ≤ generation`` rows by ``Battery.charge_source``."""
    report = report if report is not None else NativeReport()
    by_name = {b.name: i for i, b in enumerate(case.batteries)}
    gens = {g.name for g in case.generators}
    bats: list[BatterySpec] = list(case.batteries)
    kept: list[UserConstraintSpec] = []
    n0 = len(report.charge_sources)
    for uc in case.user_constraints:
        pair = classify_charge_source(uc)
        if pair is None:
            kept.append(uc)
            continue
        bat, gen = pair
        idx = by_name.get(bat)
        if idx is None or gen not in gens:
            kept.append(uc)  # the strict reference check reports it
            continue
        if bats[idx].charge_source and bats[idx].charge_source != gen:
            kept.append(uc)  # a second source: keep the row
            continue
        bats[idx] = dataclasses.replace(bats[idx], charge_source=gen)
        report.charge_sources.append(
            {"name": uc.name, "battery": bat, "generator": gen}
        )
        logger.info(
            "user constraint %s -> Battery(%s).charge_source = %s", uc.name, bat, gen
        )
    if len(report.charge_sources) == n0:
        return case
    return dataclasses.replace(
        case, batteries=tuple(bats), user_constraints=tuple(kept)
    )


# ── never-binding caps ────────────────────────────────────────────────────


def _peak_pmax(g: GeneratorSpec) -> float:
    """Largest available output of ``g`` over the horizon [MW]."""
    if g.pmax_profile:
        return max(*g.pmax_profile, 0.0)
    return max(g.pmax, 0.0)


def never_binding_reason(
    uc: UserConstraintSpec, generators: dict[str, GeneratorSpec]
) -> str | None:
    """Why ``uc`` can never bind, or ``None`` when it may."""
    if uc.active is False or uc.daily_sum or uc.scope or uc.constraint_type:
        return None
    row = parse_linear(uc.expression)
    if row is None or row.op != "<=":
        return None
    total = 0.0
    for (kind, name, attr), coef in row.terms.items():
        if kind != "generator" or attr != "generation" or coef <= 0.0:
            return None
        g = generators.get(name)
        if g is None:
            return None
        total += coef * _peak_pmax(g)
    rhs = min(_rhs_values(uc, row))
    if total > rhs + _TOL * max(1.0, abs(rhs)):
        return None
    return f"sum of coef x peak pmax = {total:g} MW <= rhs {rhs:g}"


def drop_never_binding(
    case: PlexosCase, report: NativeReport | None = None
) -> PlexosCase:
    """Drop generation caps that the units' pmax already satisfies."""
    report = report if report is not None else NativeReport()
    generators = {g.name: g for g in case.generators}
    kept: list[UserConstraintSpec] = []
    n0 = len(report.never_binding)
    for uc in case.user_constraints:
        reason = never_binding_reason(uc, generators)
        if reason is None:
            kept.append(uc)
            continue
        report.never_binding.append({"name": uc.name, "reason": reason})
        logger.info("user constraint %s dropped: never binds (%s)", uc.name, reason)
    if len(report.never_binding) == n0:
        return case
    return dataclasses.replace(case, user_constraints=tuple(kept))


def apply_native_user_constraints(
    case: PlexosCase,
) -> tuple[PlexosCase, NativeReport]:
    """All three passes: ramps, charge sources, never-binding caps."""
    report = NativeReport()
    case = promote_native_ramps(case, report)
    case = promote_charge_sources(case, report)
    case = drop_never_binding(case, report)
    if report.ramps or report.charge_sources or report.never_binding:
        logger.info(
            "native user constraints: %d ramp row(s) -> Commitment / Plant ramps, "
            "%d charge-source row(s) -> Battery.charge_source, %d never-binding "
            "cap(s) dropped",
            len(report.ramps),
            len(report.charge_sources),
            len(report.never_binding),
        )
    return case, report


def native_names(report: NativeReport) -> Iterable[str]:
    """Names of every row the report replaced or dropped."""
    for group in (
        report.ramps,
        report.charge_sources,
        report.never_binding,
        report.exact,
    ):
        for item in group:
            yield str(item["name"])


__all__ = [
    "LinearRow",
    "NativeReport",
    "RampRow",
    "apply_native_user_constraints",
    "classify_charge_source",
    "classify_ramp",
    "drop_never_binding",
    "native_names",
    "never_binding_reason",
    "parse_linear",
    "promote_charge_sources",
    "promote_native_ramps",
]
