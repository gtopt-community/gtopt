"""Reservoirs without a volume state between stages (``--daily-cycle-reservoirs``).

A pond that turbines its usable volume in less than one day has no use for
a volume carried from month to month or from week to week: its level closes
inside every stage (end = start) and the start level is free.  One rule and
one default for ``plp2gtopt``, ``plexos2gtopt`` and ``gtopt_daily``.
"""

from __future__ import annotations

import argparse
from collections.abc import Iterable, Mapping, MutableMapping
from typing import Any

#: Default ``--daily-cycle-reservoirs`` (owner decision 2026-12-24):
#: PANGUE holds 14.4 hm3 of usable volume, about 0.3 days at full turbine
#: flow, so a volume state between stages has no meaning.  Its spill is
#: free by block (``spill_profile`` auto): the one spill flow per stage is
#: for reservoirs with a state variable.  PEHUENCHE (owner decision
#: 2026-12-25) holds 27.1 hm3, 24.6 h at full turbine flow; its spill goes
#: to COLBUN.
DEFAULT_DAILY_CYCLE_RESERVOIRS = "PANGUE,PEHUENCHE"

#: River of a cyclic reservoir whose source model gives its spill no way to
#: the reservoir below: the PEHUENCHE spill goes to COLBUN (owner decision
#: 2026-12-06; ``plp2gtopt --pehuenche-spill-route direct``).
SPILL_RIVER_JUNCTIONS = {"PEHUENCHE": "COLBUN"}

#: Fields that only have a meaning with a volume state.
STATE_FIELDS = ("eini", "efin", "efin_cost")


def reservoir_key(name: str) -> str:
    """Table key of a reservoir name: upper case, no ``CL_`` prefix."""
    key = name.strip().upper()
    return key[3:] if key.startswith("CL_") else key


def daily_cycle_names(text: str | None) -> frozenset[str]:
    """Keys of a ``NAME[,NAME...]|none`` option; unset = the default."""
    names = DEFAULT_DAILY_CYCLE_RESERVOIRS if text is None else text
    return frozenset(
        reservoir_key(n)
        for n in names.split(",")
        if n.strip() and n.strip().lower() != "none"
    )


def drop_volume_state(
    reservoir: MutableMapping[str, Any], *, daily_cycle: bool = True
) -> None:
    """Close the level of *reservoir* inside every stage, in place.

    ``daily_cycle = True`` is for load-block stages: gtopt then scales the
    balance to one day.  A chronological stage (the PCP week) needs
    ``False``: the cycle is the whole stage, with real time steps.
    """
    reservoir["daily_cycle"] = daily_cycle
    reservoir["use_state_variable"] = False
    for key in STATE_FIELDS:
        reservoir.pop(key, None)


def add_daily_cycle_argument(
    parser: argparse._ActionsContainer, help_text: str
) -> None:
    """Add ``--daily-cycle-reservoirs`` with the shared default."""
    parser.add_argument(
        "--daily-cycle-reservoirs",
        dest="daily_cycle_reservoirs",
        default=DEFAULT_DAILY_CYCLE_RESERVOIRS,
        metavar="NAME[,NAME...]|none",
        help=help_text,
    )


#: Values of ``--typical-day-reservoir``.  gtopt knows the last three;
#: ``auto`` is resolved here (:func:`resolve_auto_bounds`), never written.
AUTO_BOUNDS = "auto"
PERIODIC_BOUNDS = (AUTO_BOUNDS, "first_last", "last", "none")

#: Longest stage [days] whose first and last day both hold the volume limits
#: under ``auto``: they are a large part of a week, a small one of a month.
SHORT_STAGE_DAYS = 10.0

#: Largest volume a plant can move in one day, as a fraction of the useful
#: volume, for the limits inside a typical day not to matter.
SMALL_DAY_FRACTION = 0.01

_HM3_PER_M3S_DAY = 0.0864


def parse_reservoir_bounds(items: Iterable[str] | None) -> dict[str, str]:
    """``NAME=MODE`` options as ``{reservoir key: mode}``."""
    out: dict[str, str] = {}
    for item in items or ():
        name, sep, mode = item.partition("=")
        mode = mode.strip().lower()
        if not (sep and name.strip()) or mode not in PERIODIC_BOUNDS:
            raise ValueError(
                f"--typical-day-reservoir {item!r}: expected NAME=MODE with MODE "
                f"one of {', '.join(PERIODIC_BOUNDS)}"
            )
        out[reservoir_key(name)] = mode
    return out


def day_volume_is_small(central: Mapping[str, Any]) -> bool:
    """True when a day at full output moves < 1 % of the useful volume.

    ``pmax`` [MW] / ``efficiency`` [MW/(m3/s)] is the plant flow; a central
    without these data is not small.
    """
    rate = float(central.get("efficiency") or 0.0)
    flow = float(central.get("pmax") or 0.0) / rate if rate > 0.0 else 0.0
    useful = float(central.get("emax") or 0.0) - float(central.get("emin") or 0.0)
    return 0.0 < flow * _HM3_PER_M3S_DAY < SMALL_DAY_FRACTION * useful


def stage_bounds(simulation: Mapping[str, Any]) -> list[str]:
    """``auto`` as one ``Reservoir.periodic_bounds`` name per active stage.

    ``first_last`` on a periodic stage of up to 10 repetitions of its typical
    day (a PLP week), ``last`` on a longer one, ``""`` (no effect) on a stage
    that repeats nothing.
    """
    blocks = simulation["block_array"]
    out: list[str] = []
    for stage in simulation["stage_array"]:
        if not stage.get("active", 1):
            continue
        period = stage.get("period_hours")
        if not period or stage.get("periodic") is False:
            out.append("")
            continue
        first = int(stage.get("first_block", 0))
        count = int(stage.get("count_block", -1))
        last = len(blocks) if count < 0 else first + count
        hours = sum(float(b["duration"]) for b in blocks[first:last])
        short = hours / float(period) <= SHORT_STAGE_DAYS + 1e-9
        out.append("first_last" if short else "last")
    return out


def has_volume_state(reservoir: Mapping[str, Any]) -> bool:
    """False for a cyclic reservoir: its limits hold in every block."""
    return not reservoir.get("daily_cycle") and (
        reservoir.get("use_state_variable") is not False
    )


def resolve_auto_bounds(
    system: Mapping[str, Any], simulation: Mapping[str, Any]
) -> list[str]:
    """Replace ``periodic_bounds = auto`` by one name per stage, in place.

    A list is always the result of this rule and a single name a choice, so
    a tool that changes the stages (``gtopt_daily``) can apply the rule again.
    Returns the names of the reservoirs that changed.
    """
    marked = [
        r
        for r in system.get("reservoir_array", [])
        if r.get("periodic_bounds") == AUTO_BOUNDS
    ]
    if marked:
        names = stage_bounds(simulation)
        for reservoir in marked:
            if any(names):
                reservoir["periodic_bounds"] = list(names)
            else:
                del reservoir["periodic_bounds"]
    return [str(r["name"]) for r in marked]


def refresh_auto_bounds(planning: Mapping[str, Any]) -> list[str]:
    """Apply the ``auto`` rule again after the stages of a case changed.

    Reservoirs with a list, and those with no value when the case sets no
    ``model_options.reservoir_periodic_bounds``, get the names of the new
    stages; a single name is a choice and stays.
    """
    model = planning.get("options", {}).get("model_options", {})
    if not model.get("periodic_storage"):
        return []
    rule = "reservoir_periodic_bounds" not in model
    system = planning["system"]
    for reservoir in system.get("reservoir_array", []):
        bounds = reservoir.get("periodic_bounds")
        if not has_volume_state(reservoir):
            reservoir.pop("periodic_bounds", None)
        elif isinstance(bounds, list) or (rule and bounds is None):
            reservoir["periodic_bounds"] = AUTO_BOUNDS
    return resolve_auto_bounds(system, planning["simulation"])
