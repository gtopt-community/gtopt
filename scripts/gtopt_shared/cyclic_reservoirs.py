"""Reservoirs without a volume state between stages (``--daily-cycle-reservoirs``).

A pond that turbines its usable volume in less than one day has no use for
a volume carried from month to month or from week to week: its level closes
inside every stage (end = start) and the start level is free.  One rule and
one default for ``plp2gtopt``, ``plexos2gtopt`` and ``gtopt_daily``.
"""

from __future__ import annotations

import argparse
from collections.abc import MutableMapping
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
