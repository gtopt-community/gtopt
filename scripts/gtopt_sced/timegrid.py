# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Interval grid of a sub-hourly dispatch and resampling of hourly series.

The interval length is a parameter: any whole number of minutes that
divides 60 (1, 2, 3, 4, 5, 6, 10, 12, 15, 20, 30, 60).  A look-ahead
window of ``n`` intervals starting at minute ``m`` is the block list
``[dt_h] * n`` with ``dt_h = minutes / 60`` hours: gtopt scales every
power-rate quantity (ramps in MW/h, energy = power x duration, costs in
$/MWh, min up/down in hours) by the block duration, so no unit changes
are needed below one hour.
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass

import numpy as np

VALID_MINUTES = tuple(m for m in range(1, 61) if 60 % m == 0)


def check_interval_minutes(minutes: int) -> int:
    """Validate an interval length [min]: a divisor of 60."""
    if int(minutes) != minutes or minutes not in VALID_MINUTES:
        raise ValueError(
            f"interval length {minutes} min must divide 60 "
            f"(one of {', '.join(map(str, VALID_MINUTES))})"
        )
    return int(minutes)


@dataclass(frozen=True, slots=True)
class IntervalGrid:
    """``count`` intervals of ``minutes`` from ``start_minute``, then
    ``far_count`` coarser intervals of ``far_minutes`` (variable
    granularity: fine near the binding interval, coarse far ahead)."""

    start_minute: float
    minutes: int
    count: int
    far_minutes: int | None = None
    far_count: int = 0

    def __post_init__(self) -> None:
        """Validate the interval lengths and the counts."""
        check_interval_minutes(self.minutes)
        if self.count < 1:
            raise ValueError("a look-ahead window needs at least one interval")
        if self.far_count < 0:
            raise ValueError("far_count must be >= 0")
        if self.far_count > 0:
            if self.far_minutes is None:
                raise ValueError("far_count needs far_minutes")
            check_interval_minutes(self.far_minutes)

    @property
    def dt_hours(self) -> float:
        """Length of the near (binding) intervals [h]."""
        return self.minutes / 60.0

    @property
    def total(self) -> int:
        """Number of intervals (near + far)."""
        return self.count + self.far_count

    def durations_hours(self) -> np.ndarray:
        """Length of every interval [h]."""
        far = (self.far_minutes or self.minutes) / 60.0
        return np.array([self.dt_hours] * self.count + [far] * self.far_count)

    def span_hours(self) -> float:
        """Window length [h]."""
        return float(self.durations_hours().sum())

    def starts_hours(self) -> np.ndarray:
        """Start time of each interval [h from the upstream origin]."""
        d = self.durations_hours()
        return self.start_minute / 60.0 + np.concatenate([[0.0], np.cumsum(d)[:-1]])

    def mids_hours(self) -> np.ndarray:
        """Mid time of each interval [h]."""
        return self.starts_hours() + 0.5 * self.durations_hours()


def block_edges(durations: Sequence[float]) -> np.ndarray:
    """Cumulative edges ``[0, d0, d0+d1, ...]`` of upstream blocks [h]."""
    return np.concatenate([[0.0], np.cumsum(np.asarray(durations, dtype=float))])


def block_index_at(durations: Sequence[float], t_hours: np.ndarray) -> np.ndarray:
    """Index of the upstream block holding each time (clamped to the range)."""
    edges = block_edges(durations)
    idx = np.searchsorted(edges, np.asarray(t_hours, dtype=float), side="right") - 1
    return np.clip(idx, 0, len(durations) - 1)


def resample(
    values: Sequence[float],
    durations: Sequence[float],
    grid: IntervalGrid,
    mode: str = "step",
) -> np.ndarray:
    """Values of an upstream per-block series on the intervals of ``grid``.

    ``step``: the value of the upstream block holding the interval's mid
    point (block averages are kept: the energy of each upstream block is
    reproduced exactly when the intervals tile it).  ``linear``: linear
    interpolation between upstream block mid points, flat beyond the
    first / last mid point (a smooth forecast of a ramping quantity).
    """
    vals = np.asarray(values, dtype=float)
    if len(vals) != len(durations):
        raise ValueError("series and block durations differ in length")
    mids = grid.mids_hours()
    if mode == "step":
        return vals[block_index_at(durations, mids)]
    if mode == "linear":
        edges = block_edges(durations)
        centres = 0.5 * (edges[:-1] + edges[1:])
        return np.interp(mids, centres, vals)
    raise ValueError(f"unknown resample mode {mode!r} (step | linear)")
