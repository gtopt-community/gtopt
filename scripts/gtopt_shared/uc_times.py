# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Minimum up time of a ``commitment_array`` entry, by start type.

A commitment has one ``min_up_time`` [h] or one per start type
(``hot_min_up_time``, ``warm_min_up_time``, ``cold_min_up_time``; an unset
one is ``min_up_time``).  Tools that need ONE number read it here, with the
same rules as ``gtopt::Commitment`` (``include/gtopt/commitment.hpp``).
"""

from __future__ import annotations

from collections.abc import Mapping
from typing import Any

#: Start types, hottest first.
START_TYPES: tuple[str, ...] = ("hot", "warm", "cold")
#: Minimum up time fields by start type, in :data:`START_TYPES` order.
MIN_UP_BY_TYPE: tuple[str, ...] = tuple(f"{t}_min_up_time" for t in START_TYPES)


def _hours(commitment: Mapping[str, Any], key: str) -> float | None:
    """Numeric field of *commitment*, or None when unset."""
    value = commitment.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def has_min_up_by_type(commitment: Mapping[str, Any]) -> bool:
    """Whether a minimum up time by start type is set."""
    return any(_hours(commitment, key) is not None for key in MIN_UP_BY_TYPE)


def min_up_times(commitment: Mapping[str, Any]) -> tuple[float | None, ...]:
    """Minimum up times [h] after a hot / warm / cold start (None = none)."""
    base = _hours(commitment, "min_up_time")
    own = (_hours(commitment, key) for key in MIN_UP_BY_TYPE)
    return tuple(base if t is None else t for t in own)


def longest_min_up_time(commitment: Mapping[str, Any]) -> float:
    """Longest minimum up time over the start types [h]; 0 when unset."""
    return max((t for t in min_up_times(commitment) if t is not None), default=0.0)


def initial_min_up_time(commitment: Mapping[str, Any]) -> float:
    """Minimum up time [h] of the start before the horizon.

    The one of ``initial_start_type``; the longest when it is unset.
    """
    kind = commitment.get("initial_start_type")
    if kind in START_TYPES:
        return min_up_times(commitment)[START_TYPES.index(kind)] or 0.0
    return longest_min_up_time(commitment)


def cyclic_min_up_time(commitment: Mapping[str, Any], cycle_hours: float) -> float:
    """Longest minimum up time [h] a unit cycling in *cycle_hours* can need.

    Within the cycle the unit is offline for less than *cycle_hours*, so a
    start type that begins at or beyond it never occurs.
    """
    hot = _hours(commitment, "hot_start_time")
    cold = _hours(commitment, "cold_start_time")
    if not has_min_up_by_type(commitment) or hot is None or cold is None or cold < hot:
        return longest_min_up_time(commitment)
    possible = (hot > 0.0, hot < min(cycle_hours, cold), cold < cycle_hours)
    times = min_up_times(commitment)
    return max((t or 0.0 for t, ok in zip(times, possible) if ok), default=0.0)
