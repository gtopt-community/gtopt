# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--battery-self-discharge``: standing loss of the PLEXOS batteries.

PLEXOS ``Self Discharge Rate`` defaults to 0 and the CEN PCP ships none, so
mirroring it made every battery lossless.  ``lithium`` (default) leaves
``Battery.annual_standing_loss`` unset on them: gtopt's own 2 %/month
applies.  The one exception is a battery that a hard row holds at a SoC the
loss does not allow (``BAT_ANDES_2A_FV_Export``: SoC >= Capacity with the
charge off); it keeps 0, with a warning.
"""

from __future__ import annotations

import logging
from collections.abc import Iterable, Mapping
from typing import Any

from gtopt_shared.battery_loss import (
    LITHIUM_ANNUAL_STANDING_LOSS,
    soc_hold_conflicts,
)

from .entities import BatterySpec

logger = logging.getLogger(__name__)

#: ``--battery-self-discharge`` modes, the default first.
BATTERY_SELF_DISCHARGE_MODES: tuple[str, ...] = ("lithium", "plexos")


def apply_battery_self_discharge(
    planning: dict[str, Any],
    specs: Iterable[BatterySpec],
    rows: Iterable[Mapping[str, Any]],
    *,
    mode: str = BATTERY_SELF_DISCHARGE_MODES[0],
) -> dict[str, Any]:
    """Keep 0 where the lithium loss is infeasible; return the record.

    *rows* are the hard user constraints the case keeps.  The record
    (provenance sidecar, read by ``gtopt-daily build``) lists the batteries
    by origin of their loss: ``lithium`` / ``plexos_default`` (no PLEXOS
    rate), ``plexos_rate`` (shipped, or the pumped-storage 0) and
    ``soc_hold`` (the exceptions, with their hours).
    """
    if mode not in BATTERY_SELF_DISCHARGE_MODES:
        raise ValueError(f"unknown battery self-discharge mode {mode!r}")
    system = planning["system"]
    entries = {str(b["name"]): b for b in system.get("battery_array", [])}
    rated = {b.name for b in specs if b.annual_standing_loss is not None}
    unset = sorted(set(entries) - rated)
    report: dict[str, Any] = {
        "mode": mode,
        "lithium": [],
        "plexos_default": [],
        "plexos_rate": {
            n: entries[n].get("annual_standing_loss")
            for n in sorted(rated & set(entries))
        },
        "soc_hold": [],
    }
    if mode == "plexos":
        report["plexos_default"] = unset
        return report
    n_stages = len(planning["simulation"]["stage_array"])
    held = soc_hold_conflicts(system, planning["simulation"], rows, unset)
    for hold in held:
        entries[hold.name]["annual_standing_loss"] = (
            0.0
            if len(hold.stages) == n_stages
            else [
                0.0 if s in hold.stages else LITHIUM_ANNUAL_STANDING_LOSS
                for s in range(n_stages)
            ]
        )
        report["soc_hold"].append(
            {
                "name": hold.name,
                "blocks": hold.hours,
                "stages": [s + 1 for s in hold.stages],
            }
        )
        logger.warning(
            "battery %s: a hard SoC floor cannot hold with the %g p.u./year "
            "self-discharge in block(s) %s: annual_standing_loss = 0 in "
            "stage(s) %s",
            hold.name,
            LITHIUM_ANNUAL_STANDING_LOSS,
            hold.hours,
            ", ".join(str(s + 1) for s in hold.stages),
        )
    names = {hold.name for hold in held}
    report["lithium"] = [n for n in unset if n not in names]
    if entries:
        logger.info(
            "battery self-discharge: %d on gtopt's default (%g p.u./year, "
            "2 %%/month lithium), %d with the PLEXOS rate, %d at 0 (SoC held)",
            len(report["lithium"]),
            LITHIUM_ANNUAL_STANDING_LOSS,
            len(report["plexos_rate"]),
            len(held),
        )
    return report
