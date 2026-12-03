# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Structural reading of PLEXOS reserve constraints and AUX batteries.

Two questions are answered from the coefficient memberships of each PLEXOS
``Constraint`` (``Generator -> Constraints``, ``Battery -> Constraints``,
``Reserve -> Constraints``, ...), not from object names:

**Is a constraint reserve modelling?**  (``--plexos-reserve-classification
structural``)  A constraint is put in the ``reserve`` user-constraint family
when

* it has at least one *reserve term*: a membership of a ``Reserve`` object
  (``Provision Coefficient``) or a ``... Reserve Provision Coefficient`` /
  ``Reserve Units Coefficient`` of a Generator or Battery, and
* every other term is *neutral*:

  - ``Battery.Energy Coefficient`` (state-of-charge sufficiency of a
    battery's reserve);
  - ``Decision Variable.Value Coefficient`` (reserve requirement / slack
    variables);
  - unit counts (``Units Generating`` / ``Started`` / ``Shutdown``) when the
    row also counts ``Reserve Units`` (units providing <= units on);
  - any term of an auxiliary battery (below): the fictitious store of the
    reserve-deployment energy.

  A row whose only element terms are on auxiliary batteries is reserve
  modelling too, even when its reserve coefficients are all 0.

A dispatch term of a real element (``Generation``, ``Load``, ``Flow``,
``Offtake``, a reservoir ``End Volume``, a unit count without Reserve Units)
makes the row an operational limit that happens to count reserve headroom:
it keeps its name-based family.  The name patterns of :mod:`.uc_families`
stay the fallback for rows whose structure does not show reserve (e.g.
requirement definitions whose only terms are decision variables) and for
rows the converter synthesises without PLEXOS memberships.

**Is a Battery an auxiliary battery?**  (``--plexos-aux-batteries``)  Some
models pair a battery that offers reserve with a fictitious twin at the same
node (sentinel capacity, very large power, 100 % efficiency, free end) that
only appears in rows ``sum a*r - Gen/Load(twin) = 0``: it stores the
expected reserve-deployment energy.  A Battery is auxiliary when

* its PLEXOS category has an ``AUX`` word, or
* it has the signature: capacity >= :data:`AUX_MIN_CAPACITY_MWH`, at the
  node of a real (non-sentinel) battery, member of at least one constraint
  and only of constraints with a reserve term.

The object name is never used, so other objects with ``AUX`` in their name
(generators, lines, companies) are never matched.
"""

from __future__ import annotations

import logging
import re
from collections.abc import Iterable, Mapping
from dataclasses import dataclass

from .plexos_xml import PlexosDb

logger = logging.getLogger(__name__)

#: ``--plexos-reserve-classification`` values (first = default).
RESERVE_CLASSIFICATION_MODES = ("structural", "legacy")
#: ``--plexos-aux-batteries`` values (first = default).
AUX_BATTERY_MODES = ("drop", "keep")

#: Smallest capacity [MWh] of the auxiliary-battery signature: far above
#: any real battery, at or below the usual 99 999 MWh sentinel.
AUX_MIN_CAPACITY_MWH = 50_000.0

_RESERVE_COEFF = re.compile(r"Reserve (?:Provision|Units) Coefficient$")
_RESERVE_UNITS = "Reserve Units Coefficient"
_UNIT_COUNTS = frozenset(
    {
        "Units Generating Coefficient",
        "Units Started Coefficient",
        "Units Shutdown Coefficient",
    }
)


@dataclass(frozen=True)
class ConstraintTerm:
    """One non-zero coefficient membership ``parent -> Constraint``."""

    parent_class: str
    parent_name: str
    prop: str


def constraint_terms(db: PlexosDb) -> dict[str, tuple[ConstraintTerm, ...]]:
    """``{constraint name: its coefficient terms}`` (non-zero, deduplicated).

    A term counts when any of its ``t_data`` rows is non-zero (dated
    amendments are not resolved: only the structure matters here).  With
    ``--plexos-row-resolution plexos`` a row tagged only with Scenarios
    outside the Model does not exist, so it adds no term.
    """
    cid = db.class_id("Constraint")
    if cid is None:
        return {}
    objs = db.object_by_id()
    props = {p.property_id: p.name for p in db.properties}
    pairs: dict[int, tuple[str, str, str]] = {}
    for m in db.memberships:
        child = objs.get(m.child_object_id)
        parent = objs.get(m.parent_object_id)
        if child is None or parent is None or child.class_id != cid:
            continue
        pcls = db.classes_by_id.get(parent.class_id, "")
        if pcls == "System":
            continue
        pairs[m.membership_id] = (child.name, pcls, parent.name)
    out: dict[str, dict[ConstraintTerm, None]] = {}
    for row in db.data_rows:
        hit = pairs.get(row.membership_id)
        if hit is None or row.value == 0.0:
            continue
        if db.row_resolution != "legacy" and db.row_tier(row) == 2:
            continue
        cname, pcls, pname = hit
        term = ConstraintTerm(pcls, pname, props.get(row.property_id, ""))
        out.setdefault(cname, {})[term] = None
    return {name: tuple(terms) for name, terms in out.items()}


def is_reserve_term(term: ConstraintTerm) -> bool:
    """A reserve provision / Reserve Units term (see the module doc)."""
    return term.parent_class == "Reserve" or bool(_RESERVE_COEFF.search(term.prop))


def _is_aux_term(term: ConstraintTerm, aux: frozenset[str]) -> bool:
    return term.parent_class == "Battery" and term.parent_name in aux


def is_reserve_structure(
    terms: Iterable[ConstraintTerm], aux: frozenset[str] = frozenset()
) -> bool:
    """True when a constraint is reserve modelling by its terms."""
    terms = tuple(terms)
    if not any(is_reserve_term(t) for t in terms):
        # Only auxiliary-battery terms (deployment rows whose reserve
        # coefficients are all 0): still the reserve-deployment store.
        return any(_is_aux_term(t, aux) for t in terms) and all(
            _is_aux_term(t, aux) or t.parent_class == "Decision Variable" for t in terms
        )
    counts_units = any(t.prop == _RESERVE_UNITS for t in terms)
    for t in terms:
        if is_reserve_term(t) or t.parent_class == "Decision Variable":
            continue
        if _is_aux_term(t, aux) or (
            t.parent_class == "Battery" and t.prop == "Energy Coefficient"
        ):
            continue
        if counts_units and t.prop in _UNIT_COUNTS:
            continue
        return False
    return True


def reserve_structure_names(
    terms: Mapping[str, tuple[ConstraintTerm, ...]],
    aux: frozenset[str] = frozenset(),
) -> frozenset[str]:
    """Names of the constraints that are reserve modelling by structure."""
    return frozenset(
        name for name, ts in terms.items() if is_reserve_structure(ts, aux)
    )


def _category_is_aux(category: str) -> bool:
    return "AUX" in re.split(r"[^A-Z0-9]+", category.upper())


def detect_aux_batteries(
    db: PlexosDb,
    terms: Mapping[str, tuple[ConstraintTerm, ...]],
    bus_of: Mapping[int, str],
) -> dict[str, str]:
    """PLEXOS auxiliary batteries: ``{name: reason}`` (see the module doc).

    ``bus_of`` maps a Battery object id to its node name.
    """
    batteries = db.objects_of_class("Battery")
    member_of: dict[str, list[tuple[ConstraintTerm, ...]]] = {}
    for ts in terms.values():
        for name in {t.parent_name for t in ts if t.parent_class == "Battery"}:
            member_of.setdefault(name, []).append(ts)
    capacity = {
        b.object_id: db.static_property("Battery", b.object_id, "Capacity")
        for b in batteries
    }
    real_nodes = {
        bus_of[b.object_id]
        for b in batteries
        if b.object_id in bus_of and capacity[b.object_id] < AUX_MIN_CAPACITY_MWH
    }
    out: dict[str, str] = {}
    for b in batteries:
        category = (
            db.categories_by_id.get(b.category_id, "")
            if b.category_id is not None
            else ""
        )
        if _category_is_aux(category):
            out[b.name] = f"category {category!r}"
            continue
        rows = member_of.get(b.name, [])
        if (
            capacity[b.object_id] >= AUX_MIN_CAPACITY_MWH
            and bus_of.get(b.object_id) in real_nodes
            and rows
            and all(any(is_reserve_term(t) for t in ts) for ts in rows)
        ):
            out[b.name] = (
                f"signature (capacity {capacity[b.object_id]:g} MWh at the node "
                "of a real battery, only in reserve rows)"
            )
    return out


def aux_only_constraints(
    terms: Mapping[str, tuple[ConstraintTerm, ...]], aux: frozenset[str]
) -> frozenset[str]:
    """Constraints whose only element terms are on auxiliary batteries.

    Reserve terms and decision variables do not count as elements: without
    the AUX battery such a row (``sum a*r - Gen(AUX) = 0``) would only pin
    the reserve sum, which is not what PLEXOS formulates.
    """
    out = set()
    for name, ts in terms.items():
        elems = [
            t
            for t in ts
            if not is_reserve_term(t) and t.parent_class != "Decision Variable"
        ]
        if elems and all(_is_aux_term(t, aux) for t in elems):
            out.add(name)
    return frozenset(out)


def aux_mixed_constraints(
    terms: Mapping[str, tuple[ConstraintTerm, ...]], aux: frozenset[str]
) -> frozenset[str]:
    """Constraints with an auxiliary-battery term AND a real element term."""
    only = aux_only_constraints(terms, aux)
    return frozenset(
        name
        for name, ts in terms.items()
        if name not in only and any(_is_aux_term(t, aux) for t in ts)
    )


__all__ = [
    "AUX_BATTERY_MODES",
    "AUX_MIN_CAPACITY_MWH",
    "RESERVE_CLASSIFICATION_MODES",
    "ConstraintTerm",
    "aux_mixed_constraints",
    "aux_only_constraints",
    "constraint_terms",
    "detect_aux_batteries",
    "is_reserve_structure",
    "is_reserve_term",
    "reserve_structure_names",
]
