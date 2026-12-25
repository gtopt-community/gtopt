# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Self-discharge of the PCP batteries in the daily case.

``plexos2gtopt`` wrote ``annual_standing_loss: 0`` on every battery without
a PLEXOS rate until ``--battery-self-discharge`` existed, so a PCP case
converted before that makes every operating battery lossless.  ``lithium``
(default of ``gtopt-daily build --battery-self-discharge``) removes those
zeros: gtopt's 2 %/month applies, as on the PLP batteries.  Kept: pumped
storage, a positive rate, and a 0 the PLEXOS data ship (known from the
converter's provenance file).  The batteries a hard PCP row holds at a SoC the loss
does not allow lose nothing in those stages of the week only.
"""

from __future__ import annotations

import json
import re
from collections.abc import Sequence
from pathlib import Path
from typing import Any

from gtopt_shared.battery_loss import (
    LITHIUM_ANNUAL_STANDING_LOSS,
    PUMPED_STORAGE_TYPE,
    SELF_DISCHARGE_RECORD,
    soc_hold_conflicts,
)

from gtopt_daily.pcp_week import PAMPL_STMT_RX, RHS_CLAUSE_RX

#: ``--battery-self-discharge`` modes, the default first.
BATTERY_SELF_DISCHARGE_MODES: tuple[str, ...] = ("lithium", "pcp")

_FIELD = "annual_standing_loss"


def pcp_battery_rows(pcp: dict[str, Any], pcp_dir: Path) -> list[dict[str, Any]]:
    """The user constraints of the PCP case, JSON and ``.pampl``, as dicts.

    Only what :func:`soc_hold_conflicts` reads: expression, ``rhs``, active
    and soft or hard.  Only rows that name a battery.
    """
    system = pcp["system"]
    rows = [
        u
        for u in system.get("user_constraint_array", [])
        if "battery(" in str(u.get("expression", ""))
    ]
    for fname in system.get("user_constraint_files", []) or []:
        path = pcp_dir / fname
        if not path.exists():  # reported by apply_pcp_base
            continue
        for m in PAMPL_STMT_RX.finditer(path.read_text(encoding="utf-8")):
            head, body = m.group("head"), m.group("body")
            if "battery(" not in body:
                continue
            row: dict[str, Any] = {
                "name": m.group("name"),
                "expression": " ".join(body.split()),
                "active": not head.startswith("inactive"),
            }
            if re.search(r"\bpenalty\b", head):
                row["penalty_mode"] = "soft"
            rhs = RHS_CLAUSE_RX.search(head)
            if rhs is not None:
                row["rhs"] = [[float(x) for x in re.split(r"[,\s]+", rhs[1].strip())]]
            rows.append(row)
    return rows


def _shipped_rates(pcp_dir: Path) -> set[str]:
    """Batteries whose rate the PLEXOS data ship (provenance sidecar)."""
    rates: set[str] = set()
    for path in pcp_dir.glob("*.provenance.json"):
        data = json.loads(path.read_text(encoding="utf-8"))
        rates |= set(data.get(SELF_DISCHARGE_RECORD, {}).get("plexos_rate", {}))
    return rates


def restore_lithium_loss(  # noqa: PLR0913
    pcp: dict[str, Any],
    pcp_dir: Path,
    stage_hours: Sequence[int],
    *,
    loss: float = LITHIUM_ANNUAL_STANDING_LOSS,
    cyclic: bool = True,
    mode: str = BATTERY_SELF_DISCHARGE_MODES[0],
) -> dict[str, Any]:
    """Put the PCP batteries on the default self-discharge, in place.

    *stage_hours* are the hours of the phase-0 stages; *cyclic* when the
    PCP week closes on itself with a free start
    (``--phase0-cycle-close week``).  Returns the report: ``changed`` (an
    explicit 0 removed), ``already_default``, ``kept`` and ``soc_hold``
    (``{battery: {"hours", "stages"}}``, stages 1-based).
    """
    if mode not in BATTERY_SELF_DISCHARGE_MODES:
        raise ValueError(
            f"battery self-discharge {mode!r} not in {BATTERY_SELF_DISCHARGE_MODES}"
        )
    report: dict[str, Any] = {
        "mode": mode,
        "changed": [],
        "already_default": [],
        "kept": {},
        "soc_hold": {},
    }
    shipped = _shipped_rates(pcp_dir)
    batteries = pcp["system"].get("battery_array", [])
    for bat in batteries:
        name, value = str(bat["name"]), bat.get(_FIELD)
        if value is None:
            report["already_default"].append(name)
        elif (
            mode == "pcp"
            or bat.get("type") == PUMPED_STORAGE_TYPE
            or name in shipped
            or not (value == 0 or isinstance(value, list))
        ):
            report["kept"][name] = value
        else:  # the converter's 0, or its per-stage exception
            del bat[_FIELD]
            report["changed"].append(name)
    if mode == "pcp":
        return report
    # the daily build drops the converter's own end-of-week target
    view = [
        {**{k: v for k, v in b.items() if k != "efin"}, "daily_cycle": False}
        for b in batteries
    ]
    first, stages = 0, []
    for hours in stage_hours:
        stages.append({"first_block": first, "count_block": int(hours)})
        first += int(hours)
    held = soc_hold_conflicts(
        {
            "battery_array": view,
            "generator_array": pcp["system"].get("generator_array", []),
        },
        {"block_array": [{"duration": 1.0}] * first, "stage_array": stages},
        pcp_battery_rows(pcp, pcp_dir),
        [*report["changed"], *report["already_default"]],
        loss=loss,
        cyclic=cyclic,
    )
    report["soc_hold"] = {
        h.name: {"hours": h.hours, "stages": [s + 1 for s in h.stages]} for h in held
    }
    return report
