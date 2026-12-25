"""``--daily-cycle-reservoirs``: ponds without a volume state in a PCP case.

Same rule and default (PANGUE) as ``plp2gtopt``.  A PCP bundle is ONE
chronological week with no end-of-day condition, so the cycle is the stage
(the week): ``use_state_variable = false`` closes it (end = start), and
``daily_cycle = false`` keeps gtopt from scaling the balance to one day on
the 111-block layout (blocks longer than one hour on average).
"""

from __future__ import annotations

import logging
from typing import Any

from gtopt_shared.cyclic_reservoirs import (
    DEFAULT_DAILY_CYCLE_RESERVOIRS,
    SPILL_RIVER_JUNCTIONS,
    daily_cycle_names,
    drop_volume_state,
    reservoir_key,
)

logger = logging.getLogger(__name__)


def _river_arc(system: dict[str, Any], name: str) -> str | None:
    """Name of the uncapped ``Vert_`` arc from *name* into its own river."""
    drains = {j["name"] for j in system.get("junction_array", []) if j.get("drain")}
    for arc in system.get("waterway_array", []):
        if (
            str(arc.get("name", "")).startswith("Vert_")
            and arc.get("junction_a") == name
            and arc.get("junction_b") not in drains
            and "fmax" not in arc
        ):
            return str(arc["name"])
    return None


def _add_river_arc(system: dict[str, Any], res: dict[str, Any]) -> str | None:
    """``Vert_`` arc of a pond that PLEXOS spills to the ocean, or ``None``."""
    river = SPILL_RIVER_JUNCTIONS.get(reservoir_key(str(res["name"])))
    if river not in {j["name"] for j in system.get("junction_array", [])}:
        return None
    arcs = system.setdefault("waterway_array", [])
    name = f"Vert_{res['name']}"
    arc: dict[str, Any] = {
        "uid": max((int(a.get("uid", 0)) for a in arcs), default=0) + 1,
        "name": name,
        "junction_a": res.get("junction", res["name"]),
        "junction_b": river,
        "type": "waterway",
        "description": "spill of a cyclic reservoir to its river; fcost [USD/(m3/s)/h]",
    }
    if "spillway_cost" in res:
        arc["fcost"] = res["spillway_cost"]
    arcs.append(arc)
    return name


def apply_cyclic_reservoirs(
    system: dict[str, Any], names: str | None
) -> dict[str, str | None]:
    """Drop the volume state of the listed reservoirs, in place.

    A cyclic pond spills into its own river, not to the sink: with a
    ``Vert_`` arc to the reservoir below, the sink drain is closed and the
    arc (which PLEXOS constraints may name) is the only spill.  Without
    one the arc is made to the junction of ``SPILL_RIVER_JUNCTIONS``, at
    the cost of the drain; else the drain stays, with a warning.  Returns ``{reservoir: arc}``.
    """
    wanted = daily_cycle_names(names)
    done: dict[str, str | None] = {}
    for res in system.get("reservoir_array", []):
        name = str(res["name"])
        if reservoir_key(name) not in wanted:
            continue
        drop_volume_state(res, daily_cycle=False)
        arc = _river_arc(system, name) or _add_river_arc(system, res)
        if arc is not None:
            res.pop("spillway_cost", None)
            res["spillway_capacity"] = 0.0
        elif "spillway_cost" in res:
            logger.warning(
                "cyclic reservoir %s: no Vert_ arc to its river, spill goes "
                "to the sink",
                name,
            )
        done[name] = arc
        logger.info("cyclic reservoir %s: no volume state, spill by %s", name, arc)
    missing = wanted - {reservoir_key(n) for n in done}
    if missing and names not in (None, DEFAULT_DAILY_CYCLE_RESERVOIRS):
        logger.warning(
            "--daily-cycle-reservoirs: not in the case: %s", ", ".join(sorted(missing))
        )
    return done
