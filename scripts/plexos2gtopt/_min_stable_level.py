# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--min-stable-level``: minimum outputs dropped later in the horizon.

An operator may enforce the technical minimums only in the first days of
the horizon and write (almost) zero in the later ones to make the MIP
easier: the CEN PCP week of 2026-05-25 does it for 762 units from day 3 on
(``KELAR-TG1_DIE``: 87.39 MW, then 0.01 MW).  A unit can then be ON at
0.01 MW and offer its whole range as reserve, which no machine can do.

* ``csv``: the ``Gen_MinStableLevel.csv`` values as they are.
* ``carry``: a unit whose minimum is zero during a WHOLE day keeps the
  hourly minimums of its last day with one.  A day with any minimum of its
  own (a smaller one included) is never changed, nor the days before the
  first one with a minimum.

``carry`` is a default of the ``cen`` source profile
(:mod:`._source_profile`).  A unit that cannot reach the carried minimum
stays off, and the usual clamp to its capacity still applies afterwards.
"""

from __future__ import annotations

import logging
from collections.abc import Mapping
from typing import Final

from .plexos_csv import DEFAULT_PERIODS

_LOG = logging.getLogger(__name__)

CSV: Final = "csv"
CARRY: Final = "carry"

#: Values of ``--min-stable-level``; the first is the default.
MIN_STABLE_LEVEL_MODES: Final[tuple[str, ...]] = (CSV, CARRY)

#: MW up to which a minimum counts as dropped (CEN writes 0 or 0.01).
DROPPED_MW: Final = 0.011


def carry_dropped_levels(
    levels: Mapping[str, list[float]], periods: int = DEFAULT_PERIODS
) -> tuple[dict[str, list[float]], dict[str, int]]:
    """``(levels, days filled per unit)`` with the dropped days filled.

    Units without a dropped day are returned as they are.
    """
    out = dict(levels)
    filled: dict[str, int] = {}
    for name, series in levels.items():
        last: list[float] | None = None
        new: list[float] = []
        for first in range(0, len(series), periods):
            day = series[first : first + periods]
            if max(day) > DROPPED_MW:
                last = day
            elif last is not None:
                day = last[: len(day)]
                filled[name] = filled.get(name, 0) + 1
            new += day
        if name in filled:
            out[name] = new
    return out, filled


def apply_min_stable_level_mode(
    levels: dict[str, list[float]], mode: str
) -> dict[str, list[float]]:
    """Minimum outputs under ``--min-stable-level`` *mode* (logged)."""
    if mode == CSV:
        return levels
    if mode != CARRY:
        raise ValueError(
            f"--min-stable-level {mode!r}: expected one of "
            f"{', '.join(MIN_STABLE_LEVEL_MODES)}"
        )
    out, filled = carry_dropped_levels(levels)
    if filled:
        _LOG.info(
            "min stable level: %d unit(s) with a minimum dropped to zero later "
            "in the horizon keep the one of their last day with a minimum "
            "(%d unit-days; --min-stable-level csv keeps the file)",
            len(filled),
            sum(filled.values()),
        )
    return out
