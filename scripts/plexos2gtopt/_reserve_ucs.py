# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Drop the PLEXOS reserve user constraints when native reserves cover them.

With ``--reserve-model native`` the converter rebuilds the PLEXOS reserve
requirements as gtopt elements (``ReserveZone`` requirement planes,
fixed-requirement zones, ``InertiaZone``, battery reserve sustain hours).
The PLEXOS rows of the ``reserve`` user-constraint family (provision
coupling, Reserve Units gates, state-of-charge and deployment rows,
requirement definitions) then only duplicate, or fight, the native model.

``--plexos-reserve-ucs {auto,drop,keep}``:

* ``auto`` (default): drop the whole ``reserve`` family when the reserve
  model is native **and** the native passes built something for this case
  (zones, inertia zones or replaced rows).  When they built nothing (a
  PLEXOS system whose reserves the native converter does not cover) the
  rows are kept and a warning names their count, so the reserves are never
  lost;
  The rows that tie a battery's reserve to its stored energy
  (``UP/DOWNStorageBound_<bat>``) are kept too when the battery has no
  ``reserve_sustain_hours`` (``--bess-reserve uc``): no native row does
  their work;
* ``drop`` / ``keep``: explicit;
* ``--reserve-model uc`` always keeps them (they ARE the reserve model);
* ``--pampl-uc-off`` composes with it (the family filters run after this
  policy); ``--pampl-uc-only`` naming ``reserve`` keeps the family under
  ``auto`` and is an error next to an explicit ``drop``.

``--plexos-reserve-uc-scope {terms,row}`` says what "drop" removes:

* ``terms`` (default): only the reserve terms.  Each PLEXOS reserve row
  loses its reserve provision / zone references and the decision
  variables used only by reserve rows (Reserve Units counters,
  requirement variables); a row that still has non-reserve content keeps
  that remainder (``-flow + provision <= 31.5`` keeps ``-flow <= 31.5``,
  ``energy + 0.986 * provision <= 800`` keeps ``energy <= 800``).  The
  row is dropped when nothing real is left: inactive stubs, equalities
  that define a reserve-only variable, constant remainders, remainders
  that always hold and remainders that would pin non-negative columns at
  0 (``-discharge - charge + 0.3 * provision = 0``);
* ``row``: the whole row goes (the behaviour before the ``terms`` scope).

Rows the native passes wrote or rewrote themselves (requirement-cost link
rows, rewritten definitions) are native-owned and never dropped, whatever
their family.  The decision variables only the dropped rows used are then
pruned like any other orphan (``--[no-]plexos-prune-orphan-dv``).
"""

from __future__ import annotations

import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from typing import Any

from ._drop_reserves import (
    _CMP_RE,
    _split_outside_quotes,
    dv_refs,
    has_reserve_ref,
    strip_reserve_terms,
    zero_sign_kind,
)
from ._empty_uc import constant_feasible, constant_operands
from .entities import PlexosCase
from .uc_families import uc_family

logger = logging.getLogger(__name__)

#: ``--plexos-reserve-ucs`` values (first = default).
RESERVE_UC_MODES = ("auto", "drop", "keep")

#: ``--plexos-reserve-uc-scope`` values (first = default).
RESERVE_UC_SCOPES = ("terms", "row")


@dataclass(frozen=True)
class NativeFootprint:
    """What the native reserve passes built for one case."""

    #: Active user constraints the native passes added or rewrote.
    owned: frozenset[str] = frozenset()
    #: New reserve zones + new inertia zones.
    n_zones: int = 0
    #: PLEXOS rows the native passes replaced (made inactive).
    n_replaced: int = 0

    @property
    def built(self) -> bool:
        """True when the native passes changed the reserve model."""
        return bool(self.n_zones or self.n_replaced or self.owned)


def native_footprint(before: PlexosCase, after: PlexosCase) -> NativeFootprint:
    """Compare the case before / after the native reserve passes."""
    if before is after:
        return NativeFootprint()
    old_ucs = {uc.name: uc for uc in before.user_constraints}
    owned: set[str] = set()
    replaced = 0
    for uc in after.user_constraints:
        prev = old_ucs.get(uc.name)
        if uc.active is False:
            if prev is not None and prev.active is not False:
                replaced += 1
            continue
        if prev is None or prev.expression != uc.expression:
            owned.add(uc.name)
    old_zones = {z.name for z in before.reserves}
    old_inertia = {z.name for z in before.inertia_zones}
    n_zones = sum(z.name not in old_zones for z in after.reserves) + sum(
        z.name not in old_inertia for z in after.inertia_zones
    )
    return NativeFootprint(frozenset(owned), n_zones, replaced)


def _is_reserve(
    uc: Mapping[str, Any], families: Mapping[str, str], owned: frozenset[str]
) -> bool:
    name = str(uc.get("name", ""))
    return name not in owned and uc_family(name, families.get(name) or None) == (
        "reserve"
    )


def resolve_reserve_uc_drop(
    mode: str,
    *,
    reserve_model: str,
    footprint: NativeFootprint,
    n_reserve_ucs: int,
    only: frozenset[str] | None = None,
) -> bool:
    """Whether to drop the ``reserve`` family (see the module doc)."""
    if mode not in RESERVE_UC_MODES:
        raise ValueError(
            f"invalid --plexos-reserve-ucs {mode!r}; "
            f"expected one of {', '.join(RESERVE_UC_MODES)}"
        )
    if only is not None and "reserve" in only:
        if mode == "drop" and reserve_model == "native" and n_reserve_ucs:
            raise ValueError(
                "--pampl-uc-only names the 'reserve' family but "
                "--plexos-reserve-ucs drop removes it; pass one of them"
            )
        if mode == "auto" and n_reserve_ucs:
            logger.info(
                "reserve UCs: --pampl-uc-only names 'reserve'; %d PLEXOS "
                "reserve user constraint(s) kept",
                n_reserve_ucs,
            )
        return False
    if reserve_model != "native":
        if mode == "drop":
            logger.warning(
                "reserve UCs: --plexos-reserve-ucs drop ignored with "
                "--reserve-model %s (the user constraints are the reserve "
                "model); %d kept",
                reserve_model,
                n_reserve_ucs,
            )
        return False
    if mode == "keep" or n_reserve_ucs == 0:
        return False
    if mode == "auto" and not footprint.built:
        logger.warning(
            "reserve UCs: the native reserve model built nothing for this "
            "case; %d PLEXOS reserve user constraint(s) kept "
            "(--plexos-reserve-ucs drop removes them)",
            n_reserve_ucs,
        )
        return False
    return True


def split_reserve_ucs(
    uc_arr: Sequence[Mapping[str, Any]],
    families: Mapping[str, str],
    owned: frozenset[str],
) -> tuple[list[Any], list[Any]]:
    """``(kept, reserve)``: the ``reserve``-family rows not native-owned."""
    kept: list[Any] = []
    reserve: list[Any] = []
    for uc in uc_arr:
        (reserve if _is_reserve(uc, families, owned) else kept).append(uc)
    return kept, reserve


def _residual(
    uc: Mapping[str, Any], reserve_dvs: frozenset[str]
) -> tuple[str | None, str]:
    """``(expression, why)``: the non-reserve remainder of a PLEXOS
    reserve row, or ``(None, why)`` when nothing real is left."""
    if uc.get("active") is False:
        return None, "inactive"
    expr = str(uc.get("expression", ""))
    parts = _split_outside_quotes(expr, _CMP_RE)
    if len(parts) == 3 and parts[1] in ("=", "==") and dv_refs(expr) & reserve_dvs:
        return None, "defines a reserve-only variable"
    if not has_reserve_ref(expr, reserve_dvs):
        return expr, "no reserve term"
    new_expr, _ = strip_reserve_terms(expr, reserve_dvs)
    parsed = constant_operands(new_expr)
    if parsed is not None:
        rhs = [float(v) for v in _flatten(uc.get("rhs") or [])]
        if constant_feasible(*parsed, rhs):
            return None, "reserve terms only"
        return None, "reserve terms only; infeasible with reserves at 0"
    kind = zero_sign_kind(new_expr, uc.get("rhs"))
    if kind == "pins":
        return None, "remainder would pin its columns at 0"
    if kind == "trivial":
        return None, "remainder always holds"
    return new_expr, "stripped"


def _flatten(value: Any) -> list[Any]:
    if isinstance(value, list):
        return [x for v in value for x in _flatten(v)]
    return [value]


def strip_reserve_rows(
    reserve: Sequence[Mapping[str, Any]],
    kept: Sequence[Mapping[str, Any]],
    other_refs: str = "",
) -> tuple[list[dict[str, Any]], dict[str, list[str]]]:
    """``(residual rows, dropped names by reason)`` for ``--plexos-reserve-uc-
    scope terms``.

    A decision variable is reserve-only when only the reserve rows use it:
    no kept row references it and ``other_refs`` (the rest of the
    planning, serialised) does not name it.
    """
    used_elsewhere: set[str] = set()
    for uc in kept:
        used_elsewhere |= dv_refs(str(uc.get("expression", "")))
    reserve_dvs = frozenset(
        name
        for uc in reserve
        for name in dv_refs(str(uc.get("expression", "")))
        if name not in used_elsewhere and f'"{name}"' not in other_refs
    )
    residual: list[dict[str, Any]] = []
    dropped: dict[str, list[str]] = {}
    for uc in reserve:
        expr, why = _residual(uc, reserve_dvs)
        if expr is None:
            dropped.setdefault(why, []).append(str(uc.get("name", "?")))
            continue
        residual.append({**uc, "expression": expr})
    return residual, dropped


def apply_reserve_uc_policy(
    uc_arr: list[dict[str, Any]],
    families: Mapping[str, str],
    *,
    mode: str,
    reserve_model: str,
    footprint: NativeFootprint,
    only: frozenset[str] | None = None,
    scope: str = RESERVE_UC_SCOPES[0],
    other_refs: str = "",
    not_replaced: frozenset[str] = frozenset(),
) -> list[dict[str, Any]]:
    """``uc_arr`` without the PLEXOS reserve rows (or, with the ``terms``
    scope, without their reserve terms) when they are dropped.

    ``not_replaced``: rows no native element replaces, kept under ``auto``.
    """
    if scope not in RESERVE_UC_SCOPES:
        raise ValueError(
            f"invalid --plexos-reserve-uc-scope {scope!r}; "
            f"expected one of {', '.join(RESERVE_UC_SCOPES)}"
        )
    not_replaced = not_replaced if mode == "auto" else frozenset()
    kept, reserve = split_reserve_ucs(uc_arr, families, footprint.owned | not_replaced)
    if not resolve_reserve_uc_drop(
        mode,
        reserve_model=reserve_model,
        footprint=footprint,
        n_reserve_ucs=len(reserve),
        only=only,
    ):
        return uc_arr
    if not_replaced:
        logger.info(
            "reserve UCs: %d battery energy row(s) kept, no native row replaces them: %s",
            len(not_replaced),
            ", ".join(sorted(not_replaced)),
        )
    if scope == "row":
        logger.info(
            "reserve UCs: %d PLEXOS reserve user constraint(s) dropped; "
            "native reserves built %d zone(s), replaced %d row(s), own %d "
            "row(s) (--plexos-reserve-ucs %s, --plexos-reserve-uc-scope row)",
            len(reserve),
            footprint.n_zones,
            footprint.n_replaced,
            len(footprint.owned),
            mode,
        )
        return kept
    residual, dropped = strip_reserve_rows(reserve, kept, other_refs)
    logger.info(
        "reserve UCs: reserve terms stripped from %d PLEXOS reserve user "
        "constraint(s): %d keep their non-reserve remainder, %d dropped "
        "(%s); native reserves built %d zone(s), replaced %d row(s), own "
        "%d row(s) (--plexos-reserve-ucs %s)",
        len(reserve),
        len(residual),
        sum(len(v) for v in dropped.values()),
        ", ".join(f"{len(v)} {k}" for k, v in sorted(dropped.items())) or "none",
        footprint.n_zones,
        footprint.n_replaced,
        len(footprint.owned),
        mode,
    )
    pins = dropped.get("remainder would pin its columns at 0")
    if pins:
        logger.warning(
            "reserve UCs: dropped, the remainder would pin its columns at 0: %s",
            ", ".join(pins[:20]),
        )
    if residual:
        logger.info(
            "reserve UCs: kept without their reserve terms: %s",
            ", ".join(str(u.get("name")) for u in residual[:30]),
        )
    by_name = {str(u.get("name")): u for u in residual}
    reserve_ids = {id(r) for r in reserve}
    out: list[dict[str, Any]] = []
    for uc in uc_arr:
        if id(uc) not in reserve_ids:
            out.append(uc)
        elif (res := by_name.get(str(uc.get("name", "")))) is not None:
            out.append(res)
    return out


__all__ = [
    "RESERVE_UC_MODES",
    "RESERVE_UC_SCOPES",
    "NativeFootprint",
    "apply_reserve_uc_policy",
    "native_footprint",
    "resolve_reserve_uc_drop",
    "split_reserve_ucs",
    "strip_reserve_rows",
]
