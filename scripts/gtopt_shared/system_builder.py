# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typed builders for gtopt ``System`` array items.

Every converter assembles the same JSON items -- generators, unit
commitments, reserve zones and provisions -- and each used to do it with
hand-written dict literals.  The gtopt modelling conventions that those
literals must respect are collected here so they live in one place:

* :func:`element` builds one item of any ``System`` array.  It checks every
  key against the C++ JSON contract snapshot
  (:mod:`gtopt_shared.json_contracts`), so a typo or a stale key fails at
  conversion time instead of being rejected by gtopt's strict parser, and
  it drops ``None`` values (an unset optional field).  Keys keep the
  caller's order, so a converter that adopts the builder writes the same
  bytes as before.
* :func:`checked_item` runs the same key check on an item a converter
  assembled itself and returns it untouched (same object, same order,
  ``None`` kept) -- the zero-risk adoption path.
* :func:`commitment`, :func:`reserve_zone`, :func:`reserve_provision`,
  :func:`generator` and :func:`demand` are thin wrappers that name the
  required references of each element.
* :func:`reserve_prefix` maps a reserve direction to the ``ur`` / ``dr``
  key prefix (``urreq``, ``drmax``, ``ur_provision_factor``, ...).
* :func:`committed_pmin_violations` / :func:`check_commitment_pmin`
  enforce the unit-commitment ``pmin`` convention: ``Generator.pmin`` is
  gtopt's *always-on* floor, so the minimum stable output of a committed
  unit belongs on ``Commitment.pmin`` (it only binds while the unit is
  on).  A positive ``Generator.pmin`` on a committed unit forces it on in
  every block -- the ``sienna2gtopt`` reserve bug that motivated the change.
"""

from __future__ import annotations

from collections.abc import Iterable, Mapping
from functools import lru_cache
from typing import Any

from gtopt_shared.json_contracts import array_types, contract_fields

__all__ = [
    "UnknownFieldError",
    "check_commitment_pmin",
    "checked_item",
    "commitment",
    "committed_pmin_violations",
    "demand",
    "element",
    "generator",
    "reserve_prefix",
    "reserve_provision",
    "reserve_zone",
]

#: Reserve direction aliases → JSON key prefix.
_RESERVE_PREFIX: dict[str, str] = {
    "up": "ur",
    "ur": "ur",
    "raise": "ur",
    "down": "dr",
    "dr": "dr",
    "lower": "dr",
}


class UnknownFieldError(ValueError):
    """A key that the gtopt JSON contract of the array does not declare."""


@lru_cache(maxsize=None)
def _allowed_fields(array: str) -> frozenset[str]:
    types = array_types("System")
    if array not in types:
        raise ValueError(f"unknown System array {array!r}")
    return frozenset(contract_fields(types[array]))


def _check_keys(array: str, name: Any, keys: Iterable[str]) -> None:
    allowed = _allowed_fields(array)
    unknown = sorted(k for k in keys if k not in allowed)
    if unknown:
        raise UnknownFieldError(
            f"{array} item {name!r}: unknown field(s) {', '.join(unknown)}"
        )


def checked_item(array: str, item: dict[str, Any]) -> dict[str, Any]:
    """Return ``item`` unchanged after checking its keys against the contract.

    For converters that assemble an item incrementally: the same object is
    returned (no copy, no reordering, ``None`` values kept), so swapping
    ``out.append(entry)`` for ``out.append(checked_item(array, entry))``
    cannot change the output.
    """
    _check_keys(array, item.get("name"), item)
    return item


def element(array: str, uid: int, name: str, /, **fields: Any) -> dict[str, Any]:
    """One item of the ``System`` array ``array`` (e.g. ``"generator_array"``).

    ``uid`` and ``name`` come first, then ``fields`` in the caller's order;
    ``None`` values are dropped.  Raises :class:`UnknownFieldError` for a
    key the C++ contract of ``array`` does not declare, and
    :class:`ValueError` for an unknown ``array``.
    """
    _check_keys(array, name, fields)
    item: dict[str, Any] = {"uid": uid, "name": name}
    item.update((k, v) for k, v in fields.items() if v is not None)
    return item


def generator(uid: int, name: str, bus: int | str, /, **fields: Any) -> dict[str, Any]:
    """A ``generator_array`` item attached to ``bus`` (uid or name)."""
    return element("generator_array", uid, name, bus=bus, **fields)


def demand(uid: int, name: str, bus: int | str, /, **fields: Any) -> dict[str, Any]:
    """A ``demand_array`` item attached to ``bus`` (uid or name)."""
    return element("demand_array", uid, name, bus=bus, **fields)


def commitment(
    uid: int, name: str, generator_ref: int | str, /, **fields: Any
) -> dict[str, Any]:
    """A ``commitment_array`` item of generator ``generator_ref``.

    Put the unit's minimum stable output in ``pmin`` here, never on the
    generator (see :func:`check_commitment_pmin`).
    """
    return element("commitment_array", uid, name, generator=generator_ref, **fields)


def reserve_zone(uid: int, name: str, /, **fields: Any) -> dict[str, Any]:
    """A ``reserve_zone_array`` item (``urreq`` / ``drreq``, costs, ...)."""
    return element("reserve_zone_array", uid, name, **fields)


def reserve_provision(
    uid: int,
    name: str,
    generator_ref: int | str,
    reserve_zones: list[int | str],
    /,
    **fields: Any,
) -> dict[str, Any]:
    """A ``reserve_provision_array`` item of ``generator_ref`` in ``reserve_zones``."""
    return element(
        "reserve_provision_array",
        uid,
        name,
        generator=generator_ref,
        reserve_zones=reserve_zones,
        **fields,
    )


def reserve_prefix(direction: str) -> str:
    """``"ur"`` or ``"dr"`` for a reserve direction (``up``/``down``, ...).

    Case-insensitive; also accepts ``ur``/``dr`` and the PLEXOS-style
    ``raise``/``lower``.
    """
    try:
        return _RESERVE_PREFIX[direction.strip().lower()]
    except KeyError:
        raise ValueError(
            f"unknown reserve direction {direction!r} "
            f"(expected one of {sorted(_RESERVE_PREFIX)})"
        ) from None


def _positive(value: Any) -> bool:
    """True when a schedule value (scalar or nested list) has a value > 0."""
    if isinstance(value, bool):
        return False
    if isinstance(value, int | float):
        return value > 0
    if isinstance(value, list | tuple):
        return any(_positive(v) for v in value)
    # A filename / None: the floor lives in an external file or is unset.
    return False


def committed_pmin_violations(
    generators: Iterable[Mapping[str, Any]],
    commitments: Iterable[Mapping[str, Any]],
) -> list[str]:
    """Names of committed generators that carry a positive ``Generator.pmin``.

    A commitment flagged ``must_run`` is exempt: the unit is on in every
    block, so the always-on floor and the committed floor coincide.
    Generators are matched by uid or by name, as gtopt resolves them.
    """
    committed: set[int | str] = set()
    for uc in commitments:
        if uc.get("must_run"):
            continue
        ref = uc.get("generator")
        if ref is not None:
            committed.add(ref)
    return [
        str(gen.get("name"))
        for gen in generators
        if (gen.get("uid") in committed or gen.get("name") in committed)
        and _positive(gen.get("pmin"))
    ]


def check_commitment_pmin(system: Mapping[str, Any]) -> None:
    """Raise :class:`ValueError` when ``system`` breaks the UC ``pmin`` rule.

    See :func:`committed_pmin_violations`.
    """
    bad = committed_pmin_violations(
        system.get("generator_array", []) or [],
        system.get("commitment_array", []) or [],
    )
    if bad:
        raise ValueError(
            "Generator.pmin is the always-on floor; move the minimum stable "
            "output of these committed units to Commitment.pmin: " + ", ".join(bad)
        )
