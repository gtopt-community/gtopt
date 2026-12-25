# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--ctf-offline``: offline (cold) tertiary reserve, PLEXOS Max Replacement.

PLEXOS lets an uncommitted unit provide CTF up reserve ("en frío") up to
its ``Max Replacement`` [MW], read from ``CFdata/CTF/CTFOFF_<gen>_MR.csv``
(the Data File of the Reserve -> Generators ``Max Replacement`` rows).
On CEN PCP 2026-05-25 five units (EL_PENON, TENO, TRAPEN, VALDIVIA_BL4,
VINALES_BL2) cover 4569 of the 27497 MWh of CTF_RS this way, and the
``CTFOFF_*`` rows that bind in PLEXOS (dual 560 USD/MWh) reference it.

gtopt models it natively (``ReserveProvision.offline``, minuta (A.19)): an
up column without headroom, gated ``r_up <= urmax * (1 - u)`` by the
unit's Commitment.  :func:`add_offline_ctf_provisions` adds one
``<provision>__CTFOFF`` per committed generator with a positive MR series
on the generator's CTF up zones.  ``--ctf-offline off`` keeps the former
model (online CTF only).
"""

from __future__ import annotations

import logging
from collections.abc import Callable
from dataclasses import replace
from typing import Any

from .entities import PlexosCase, ReserveProvisionSpec, generator_is_zero_pmax

logger = logging.getLogger(__name__)

#: ``--ctf-offline`` choices.
CTF_OFFLINE_MODES = ("native", "off")

#: Max Replacement at or below this is CEN's "not offered" placeholder
#: (0.01 MW on 833 of the 05-25 rows): no offline provision.
PLACEHOLDER_MW = 0.01

#: ``(generator) -> per-hour Max Replacement [MW]`` (empty = none).
ReplacementLookup = Callable[[str], tuple[float, ...]]


def _is_up_zone(zone: str) -> bool:
    up = zone.upper()
    return "CTF" in up and "_LW" not in up and "DOWN" not in up


def add_offline_ctf_provisions(
    case: PlexosCase, lookup: ReplacementLookup | None, mode: str = "native"
) -> PlexosCase:
    """Add the offline CTF provisions (see the module docstring)."""
    if mode not in CTF_OFFLINE_MODES:
        raise ValueError(
            f"--ctf-offline must be one of {', '.join(CTF_OFFLINE_MODES)} "
            f"(got {mode!r})"
        )
    if mode == "off" or lookup is None:
        return case
    # The FINAL commitment set: the writer drops the Commitment of a unit
    # at pmax = 0 all horizon (_zero_pmax_generator_names, same predicate).
    dead = {g.name for g in case.generators if generator_is_zero_pmax(g)}
    committed = {c.generator_name for c in case.commitments} - dead
    zones_of: dict[str, list[str]] = {}
    base_of: dict[str, str] = {}
    for rp in case.reserve_provisions:
        if rp.offline:
            continue
        ups = [z for z in rp.reserve_zones if _is_up_zone(z)]
        if not ups:
            continue
        bucket = zones_of.setdefault(rp.generator_name, [])
        bucket.extend(z for z in ups if z not in bucket)
        base = (rp.name or f"provision_{rp.generator_name}").split("__")[0]
        base_of.setdefault(rp.generator_name, base)
    added: list[ReserveProvisionSpec] = []
    no_commitment = 0
    skipped: list[str] = []
    for gen, zones in sorted(zones_of.items()):
        series = tuple(lookup(gen))
        if not any(v > PLACEHOLDER_MW for v in series):
            continue
        if gen not in committed:
            no_commitment += 1
            skipped.append(gen)
            continue
        added.append(
            ReserveProvisionSpec(
                generator_name=gen,
                name=f"{base_of[gen]}__CTFOFF",
                reserve_zones=tuple(zones),
                urmax=max(series),
                urmax_profile=series,
                offline=True,
                type_tag="replacement",
            )
        )
    if not added:
        return case
    logger.info(
        "--ctf-offline native: %d offline (cold) CTF provision(s) from "
        "CFdata/CTF/CTFOFF_*_MR (Max Replacement)%s",
        len(added),
        f"; {no_commitment} unit(s) without a Commitment skipped "
        f"(no on/off state to gate): {', '.join(skipped[:10])}"
        if no_commitment
        else "",
    )
    return replace(case, reserve_provisions=case.reserve_provisions + tuple(added))


def drop_uncommitted_offline(planning: dict[str, Any]) -> list[str]:
    """Remove offline provisions whose generator has no emitted Commitment.

    gtopt rejects an offline (cold) up reserve without a Commitment to gate
    it; this is the last guard on the written ``planning``, whatever step
    dropped the Commitment.  Returns the dropped provision names.
    """
    system = planning.get("system", {})
    provs = system.get("reserve_provision_array")
    if not provs:
        return []
    # A configuration commitment (merged fuel variants) gates its members.
    committed = {
        str(gate["generator"])
        for c in system.get("commitment_array", [])
        for gate in (c, *(c.get("members") or ()))
        if gate.get("generator") is not None
    }
    gens = system.get("generator_array", [])
    by_uid = {str(g.get("uid")): str(g.get("name")) for g in gens}
    kept: list[dict[str, Any]] = []
    dropped: list[str] = []
    for prov in provs:
        gen = str(prov.get("generator"))
        if (
            prov.get("offline")
            and gen not in committed
            and (by_uid.get(gen) not in committed)
        ):
            dropped.append(str(prov.get("name", gen)))
            continue
        kept.append(prov)
    if dropped:
        system["reserve_provision_array"] = kept
        logger.info(
            "offline reserve: %d provision(s) dropped, their generator has no "
            "Commitment (pmax = 0 or no UC data): %s",
            len(dropped),
            ", ".join(dropped[:10]),
        )
    return dropped


__all__ = [
    "CTF_OFFLINE_MODES",
    "PLACEHOLDER_MW",
    "ReplacementLookup",
    "add_offline_ctf_provisions",
    "drop_uncommitted_offline",
]
