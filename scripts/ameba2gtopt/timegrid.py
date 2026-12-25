# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Time structure of the gtopt case built from an AMEBA case.

AMEBA (this case) has one stage per month of each modeled year
(2020-2030, 2035, 2040, 2050, 2060), each stage one representative day of
24 hourly blocks whose duration is the number of days of the month.

The gtopt case keeps that structure, optionally reduced:

* ``years``: a subset of the modeled years;
* ``months``: representative months, each standing for itself and the
  following months up to the next representative (``1,4,7,10`` = one
  month per quarter);
* ``hours_per_block``: hours of the representative day merged into one
  block (values are averaged over the merged hours).

Every gtopt stage is one representative day (``period_hours = 24``)
whose blocks weigh ``days × hours`` hours.  The stage
``discount_factor`` carries both the present value and the weight of the
years a modeled year stands for:

``fill`` (default)
    a modeled year ``Y_k`` stands for ``Y_k .. Y_{k+1} - 1`` (the last one
    for ``last_year_span`` years), each discounted at the annual rate;
``modeled``
    only the modeled year itself counts, discounted at its calendar date;
``ameba``
    AMEBA's own accounting (``--legacy-profile ameba``): the modeled
    years count once each and are discounted as if they were consecutive
    years -- the ``k``-th modeled year (2035 is the 12th) at
    ``(1 + r)^-(k + d/365)``, ``d`` the days from 1 January to the end of
    the month.  The published ``di_system`` "Stage Block generation cost"
    equals the undiscounted ``di_generation`` cost times exactly this
    factor in all 180 stages.  Investment annuities are paid at the end of
    each modeled year, ``(1 + r)^-(k + 1)``: the congestion rent of every
    line AMEBA builds to an interior capacity is 0.974 of its annuity, the
    ratio of the year-end to the monthly discount.  ``capex_factor``
    carries that ratio to the annual costs of the gtopt case.
"""

from __future__ import annotations

import math

from dataclasses import dataclass
from typing import Literal

import numpy as np

#: Days of each month (AMEBA uses 365-day years).
MONTH_DAYS = (31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31)

YearWeighting = Literal["fill", "modeled", "ameba"]


@dataclass(frozen=True)
class StageSpec:
    """One gtopt stage: a representative day of one month of one year."""

    uid: int
    year: int
    month: int
    months: tuple[int, ...]  # calendar months the stage stands for
    days: int  # days of those months
    discount_factor: float
    first_block: int


@dataclass(frozen=True)
class TimeGrid:
    """Stages and the hour groups of the representative day."""

    stages: tuple[StageSpec, ...]
    hour_groups: tuple[tuple[int, ...], ...]
    years: tuple[int, ...]
    rep_years: dict[int, tuple[int, ...]]
    #: Multiplier of annual (investment, fixed O&M) costs: 1, or under the
    #: ``ameba`` weighting the year-end over the in-year discount.
    capex_factor: float = 1.0

    @property
    def blocks_per_stage(self) -> int:
        """Blocks of every stage."""
        return len(self.hour_groups)

    def block_durations(self, stage: StageSpec) -> list[float]:
        """Weighted durations [h] of the blocks of *stage*."""
        return [float(stage.days * len(g)) for g in self.hour_groups]

    def stamps(self, stage: StageSpec) -> np.ndarray:
        """Timestamps (``datetime64[m]``) of every hour of every block.

        Shape ``(blocks, hours_per_block)``: hour ``h`` of the first day of
        the stage's month.
        """
        base = np.datetime64(f"{stage.year:04d}-{stage.month:02d}-01T00:00", "m")
        return np.array(
            [[base + np.timedelta64(h, "h") for h in g] for g in self.hour_groups]
        )

    def first_stage_of_year(self, year: int) -> StageSpec:
        """The first stage of *year*."""
        for stage in self.stages:
            if stage.year == year:
                return stage
        raise KeyError(year)


def _parse_hour_groups(hours_per_block: int) -> tuple[tuple[int, ...], ...]:
    if hours_per_block < 1 or 24 % hours_per_block:
        raise ValueError(f"hours per block must divide 24, got {hours_per_block}")
    return tuple(
        tuple(range(h, h + hours_per_block)) for h in range(0, 24, hours_per_block)
    )


def _month_groups(months: tuple[int, ...]) -> dict[int, tuple[int, ...]]:
    reps = sorted(set(months))
    if not reps or reps[0] < 1 or reps[-1] > 12:
        raise ValueError(f"months must be in 1..12, got {list(months)}")
    groups: dict[int, tuple[int, ...]] = {}
    for i, rep in enumerate(reps):
        nxt = reps[i + 1] if i + 1 < len(reps) else reps[0] + 12
        groups[rep] = tuple(((m - 1) % 12) + 1 for m in range(rep, nxt))
    return groups


def represented_years(
    years: tuple[int, ...], weighting: YearWeighting, last_year_span: int
) -> dict[int, tuple[int, ...]]:
    """The calendar years each modeled year stands for."""
    if last_year_span < 1:
        raise ValueError("last_year_span must be >= 1")
    out: dict[int, tuple[int, ...]] = {}
    for i, year in enumerate(years):
        if weighting in ("modeled", "ameba"):
            out[year] = (year,)
        else:
            end = years[i + 1] if i + 1 < len(years) else year + last_year_span
            out[year] = tuple(range(year, end))
    return out


def _month_end_fraction(month: int) -> float:
    """Days from 1 January to the end of *month*, over 365."""
    return sum(MONTH_DAYS[:month]) / 365.0


def ameba_capex_factor(rate: float) -> float:
    """Year-end over the days-weighted in-year (month-end) discount."""
    if not (math.isfinite(rate) and rate > -1.0):
        raise ValueError(f"discount rate must be a finite number > -1, got {rate}")
    inyear = sum(
        MONTH_DAYS[m - 1] / 365.0 * (1.0 + rate) ** -_month_end_fraction(m)
        for m in range(1, 13)
    )
    return (1.0 + rate) ** -1.0 / inyear


def build_time_grid(
    available_years: list[int],
    *,
    years: list[int] | None = None,
    months: list[int] | None = None,
    hours_per_block: int = 1,
    discount_rate: float = 0.0,
    weighting: YearWeighting = "fill",
    last_year_span: int = 1,
) -> TimeGrid:
    """The gtopt time grid for the selected years, months and hours."""
    if not (math.isfinite(discount_rate) and discount_rate > -1.0):
        raise ValueError(
            f"discount rate must be a finite number > -1, got {discount_rate}"
        )
    avail = sorted(set(available_years))
    if not avail:
        raise ValueError("the case has no modeled year (empty stages table)")
    chosen = tuple(sorted(set(years))) if years else tuple(avail)
    missing = [y for y in chosen if y not in avail]
    if missing:
        raise ValueError(f"years {missing} are not modeled by the case ({avail})")
    groups = _month_groups(tuple(months) if months else tuple(range(1, 13)))
    hour_groups = _parse_hour_groups(hours_per_block)
    rep_years = represented_years(chosen, weighting, last_year_span)
    base_year = chosen[0]
    stages: list[StageSpec] = []
    nblocks = len(hour_groups)
    year_index = {y: k for k, y in enumerate(avail)}
    for year in chosen:
        for month, rep_months in groups.items():
            if weighting == "ameba":
                days = [MONTH_DAYS[m - 1] for m in rep_months]
                factor = sum(
                    d
                    * (1.0 + discount_rate)
                    ** -(year_index[year] + _month_end_fraction(m))
                    for d, m in zip(days, rep_months, strict=True)
                ) / sum(days)
                stages.append(
                    StageSpec(
                        uid=len(stages) + 1,
                        year=year,
                        month=month,
                        months=rep_months,
                        days=sum(days),
                        discount_factor=factor,
                        first_block=len(stages) * nblocks,
                    )
                )
                continue
            mid = (month - 1 + 0.5 * len(rep_months)) / 12.0
            factor = sum(
                (1.0 + discount_rate) ** -((y - base_year) + mid)
                for y in rep_years[year]
            )
            stages.append(
                StageSpec(
                    uid=len(stages) + 1,
                    year=year,
                    month=month,
                    months=rep_months,
                    days=sum(MONTH_DAYS[m - 1] for m in rep_months),
                    discount_factor=factor,
                    first_block=len(stages) * nblocks,
                )
            )
    return TimeGrid(
        stages=tuple(stages),
        hour_groups=hour_groups,
        years=chosen,
        rep_years=rep_years,
        capex_factor=(
            ameba_capex_factor(discount_rate) if weighting == "ameba" else 1.0
        ),
    )


def crf(rate: float, life: float) -> float:
    """Capital recovery factor of *rate* over *life* years."""
    if life <= 0:
        raise ValueError(f"economic life must be > 0, got {life}")
    if rate == 0.0:
        return 1.0 / life
    growth = (1.0 + rate) ** life
    return rate * growth / (growth - 1.0)
