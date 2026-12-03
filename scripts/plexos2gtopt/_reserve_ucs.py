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
* ``drop`` / ``keep``: explicit;
* ``--reserve-model uc`` always keeps them (they ARE the reserve model);
* an explicit ``--pampl-uc-only`` / ``--pampl-uc-off`` wins over all of
  this.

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

from .entities import PlexosCase
from .uc_families import uc_family

logger = logging.getLogger(__name__)

#: ``--plexos-reserve-ucs`` values (first = default).
RESERVE_UC_MODES = ("auto", "drop", "keep")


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
    explicit_selection: bool,
) -> bool:
    """Whether to drop the ``reserve`` family (see the module doc)."""
    if mode not in RESERVE_UC_MODES:
        raise ValueError(
            f"invalid --plexos-reserve-ucs {mode!r}; "
            f"expected one of {', '.join(RESERVE_UC_MODES)}"
        )
    if explicit_selection:
        logger.info(
            "reserve UCs: --pampl-uc-only / --pampl-uc-off given; "
            "--plexos-reserve-ucs %s not applied",
            mode,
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


def apply_reserve_uc_policy(
    uc_arr: list[dict[str, Any]],
    families: Mapping[str, str],
    *,
    mode: str,
    reserve_model: str,
    footprint: NativeFootprint,
    explicit_selection: bool,
) -> list[dict[str, Any]]:
    """``uc_arr`` without the PLEXOS reserve rows when they are dropped."""
    kept, reserve = split_reserve_ucs(uc_arr, families, footprint.owned)
    if not resolve_reserve_uc_drop(
        mode,
        reserve_model=reserve_model,
        footprint=footprint,
        n_reserve_ucs=len(reserve),
        explicit_selection=explicit_selection,
    ):
        return uc_arr
    logger.info(
        "reserve UCs: %d PLEXOS reserve user constraint(s) dropped; native "
        "reserves built %d zone(s), replaced %d row(s), own %d row(s) "
        "(--plexos-reserve-ucs %s)",
        len(reserve),
        footprint.n_zones,
        footprint.n_replaced,
        len(footprint.owned),
        mode,
    )
    return kept


__all__ = [
    "RESERVE_UC_MODES",
    "NativeFootprint",
    "apply_reserve_uc_policy",
    "native_footprint",
    "resolve_reserve_uc_drop",
    "split_reserve_ucs",
]
