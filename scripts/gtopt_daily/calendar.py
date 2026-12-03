# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Phase / stage / block layout of the daily ST/MT case.

Two layouts for a programme whose first day is D (``LayoutOptions.mode``):

``splice`` (default, design decision 2026-11-30)
    =======  ====================================  ==========================
    phase    stages                                blocks
    =======  ====================================  ==========================
    0        D .. D+6, one stage per day           24 x 1 h, chronological
                                                   (PCP UC week, MIP)
    1        stage A: week 2 (D+7 .. D+13)         ``week2_blocks``:
                                                   ``typical_day`` = 24
                                                   hour-of-day blocks of 7 h
                                                   (``chunks`` /
                                                   ``hourly`` selectable)
             stage B: bridge D+14 .. month end     PLP load blocks; absent
             (any length >= 1 day)                 when D+14 is a 1st
    2 ..     one phase per calendar month          PLP load blocks
    =======  ====================================  ==========================

    Phase 1 opens the PLP hydrologies; its stages have different lengths
    (allowed inside one phase).  The months are the PLP stages, so
    irrigation agreements, maintenance and the PLP cuts align exactly.

``legacy`` (design doc ``short_medium_term_coupling.md`` section 4.1)
    phase 0 as above; ``stochastic_weeks`` one-week phases of
    ``week_blocks`` chronological chunks; a bridge phase to the end of the
    month (to the next month end when fewer than ``min_bridge_days``
    remain); then calendar months.

Load blocks of the bridge and month stages group the hours by the
**block position** they have inside their base (PLP) stage: hour h
belongs to block k when it lies in the k-th block of its PLP stage.
Where the PLP stages are calendar months this reproduces the PLP blocks
exactly; a bridge takes the same hour bands over its own days (its
data -- inflows, demand, maintenance, rights -- are hour-weighted means
of the PLP month it overlaps, i.e. prorated by the days covered).

All times are naive local wall-clock datetimes on the hourly grid of the
base case (``origin`` = hour 0).  Hours are integer offsets from it.
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass
from datetime import date, datetime, timedelta

HOURS_PER_DAY = 24
HOURS_PER_WEEK = 168

#: Stage kinds, in phase order.
KIND_UC_DAY = "uc_day"
KIND_WEEK = "week"
KIND_BRIDGE = "bridge"
KIND_MONTH = "month"


#: Layout modes.
MODE_SPLICE = "splice"
MODE_LEGACY = "legacy"
LAYOUT_MODES = (MODE_SPLICE, MODE_LEGACY)
#: Block structures of the week-2 stage (splice mode).
WEEK2_BLOCK_MODES = ("typical_day", "chunks", "hourly")


@dataclass(frozen=True)
class LayoutOptions:
    """Knobs of the phase structure."""

    #: ``splice`` (default) or ``legacy``; see the module docstring.
    mode: str = MODE_SPLICE
    #: Week-2 stage blocks in splice mode: ``typical_day`` (24 hour-of-day
    #: blocks of 7 h), ``chunks`` (``week_blocks`` chronological chunks) or
    #: ``hourly`` (168 one-hour blocks).
    week2_blocks: str = "typical_day"
    phase0_days: int = 7
    stochastic_weeks: int = 2
    week_blocks: int = 24
    min_bridge_days: int = 7
    #: Horizon in months after D; ``None`` = up to the end of the base case
    #: (snapped down to a month end), which keeps the base's boundary FCF.
    horizon_months: int | None = None
    #: Mark the stochastic weeks chronological (commitment constraints are
    #: only built on chronological stages).
    chronological_weeks: bool = False

    def validate(self) -> None:
        """Raise ``ValueError`` on an inconsistent option set."""
        if self.mode not in LAYOUT_MODES:
            raise ValueError(f"mode must be one of {LAYOUT_MODES}, got {self.mode}")
        if self.week2_blocks not in WEEK2_BLOCK_MODES:
            raise ValueError(
                f"week2_blocks must be one of {WEEK2_BLOCK_MODES}, "
                f"got {self.week2_blocks}"
            )
        if self.phase0_days < 1:
            raise ValueError("phase0_days must be >= 1")
        if self.stochastic_weeks < 0:
            raise ValueError("stochastic_weeks must be >= 0")
        if self.week_blocks < 1 or HOURS_PER_WEEK % self.week_blocks:
            raise ValueError(
                f"week_blocks must divide {HOURS_PER_WEEK}, got {self.week_blocks}"
            )
        if self.min_bridge_days < 0:
            raise ValueError("min_bridge_days must be >= 0")
        if self.horizon_months is not None and self.horizon_months < 1:
            raise ValueError("horizon_months must be >= 1")


@dataclass(frozen=True)
class NewStage:
    """One stage of the new layout."""

    phase: int
    kind: str
    start: datetime
    end: datetime  # exclusive
    #: Hours (offsets from the layout origin) of every block, in order.
    blocks: tuple[tuple[int, ...], ...]
    chronological: bool

    @property
    def hours(self) -> int:
        """Stage length in hours."""
        return sum(len(b) for b in self.blocks)

    @property
    def last_hour(self) -> int:
        """Offset of the last hour of the stage."""
        return max(max(b) for b in self.blocks)


@dataclass(frozen=True)
class Layout:
    """The full stage list plus derived phase ranges."""

    origin: datetime
    day: date
    stages: tuple[NewStage, ...]
    #: Base hours after the last stage that the layout drops.
    dropped_tail_hours: int

    @property
    def phases(self) -> list[tuple[int, int]]:
        """``(first_stage, count_stage)`` per phase, phase order."""
        out: list[tuple[int, int]] = []
        for idx, st in enumerate(self.stages):
            if out and self.stages[out[-1][0]].phase == st.phase:
                first, count = out[-1]
                out[-1] = (first, count + 1)
            else:
                out.append((idx, 1))
        return out

    @property
    def end(self) -> datetime:
        """Exclusive end of the horizon."""
        return self.stages[-1].end

    def kinds(self) -> list[str]:
        """Kind of every phase (taken from its first stage)."""
        return [self.stages[first].kind for first, _ in self.phases]


def month_start(d: datetime) -> datetime:
    """First instant of the month of *d*."""
    return datetime(d.year, d.month, 1)


def add_months(d: datetime, n: int) -> datetime:
    """*d* moved by *n* calendar months (day clamped to the month length)."""
    y, m = divmod(d.month - 1 + n, 12)
    year, month = d.year + y, m + 1
    nxt = datetime(year + (month == 12), month % 12 + 1, 1)
    last_day = (nxt - timedelta(days=1)).day
    return d.replace(year=year, month=month, day=min(d.day, last_day))


def next_month_start(d: datetime) -> datetime:
    """First instant of the month after the month of *d*."""
    return add_months(month_start(d), 1)


def _hours_between(origin: datetime, a: datetime, b: datetime) -> range:
    lo = int((a - origin) / timedelta(hours=1))
    hi = int((b - origin) / timedelta(hours=1))
    return range(lo, hi)


def _load_blocks(hours: range, position: Sequence[int]) -> tuple[tuple[int, ...], ...]:
    groups: dict[int, list[int]] = {}
    for h in hours:
        groups.setdefault(position[h], []).append(h)
    return tuple(tuple(groups[k]) for k in sorted(groups))


def build_layout(
    day: date,
    origin: datetime,
    position: Sequence[int],
    options: LayoutOptions | None = None,
) -> Layout:
    """Build the layout for programme day *day*.

    *origin* is hour 0 of the base hourly grid and ``position[h]`` the
    block position (0-based) of base hour *h* inside its base stage; its
    length is the base horizon in hours.
    """
    opt = options or LayoutOptions()
    opt.validate()
    n_hours = len(position)
    base_end = origin + timedelta(hours=n_hours)
    d0 = datetime(day.year, day.month, day.day)
    if d0 < origin:
        raise ValueError(f"day {day} is before the base start {origin:%Y-%m-%d}")

    # Horizon end: a month boundary not after the base end.
    end_limit = base_end
    if opt.horizon_months is not None:
        end_limit = min(end_limit, add_months(d0, opt.horizon_months))
    horizon_end = month_start(end_limit)

    stages: list[NewStage] = []
    t = d0
    phase = 0
    for _ in range(opt.phase0_days):
        nxt = t + timedelta(days=1)
        hrs = _hours_between(origin, t, nxt)
        stages.append(
            NewStage(phase, KIND_UC_DAY, t, nxt, tuple((h,) for h in hrs), True)
        )
        t = nxt
    phase += 1

    if opt.mode == MODE_SPLICE:
        t, phase = _splice_phase1(stages, opt, origin, position, t, horizon_end)
    else:
        t, phase = _legacy_weeks_bridge(
            stages, opt, origin, position, t, horizon_end, phase
        )

    while next_month_start(t) <= horizon_end and t < horizon_end:
        nxt = next_month_start(t)
        stages.append(
            NewStage(
                phase,
                KIND_MONTH,
                t,
                nxt,
                _load_blocks(_hours_between(origin, t, nxt), position),
                False,
            )
        )
        t = nxt
        phase += 1

    if stages[-1].end > base_end:
        raise ValueError(
            f"layout ends {stages[-1].end:%Y-%m-%d}, after the base end "
            f"{base_end:%Y-%m-%d}: the base case is too short for day {day}"
        )
    dropped = int((base_end - stages[-1].end) / timedelta(hours=1))
    return Layout(origin, day, tuple(stages), dropped)


def _week_blocks(wk: list[int], opt: LayoutOptions) -> tuple[tuple[int, ...], ...]:
    """Blocks of a one-week stage (splice ``week2_blocks``)."""
    if opt.week2_blocks == "typical_day":
        return tuple(tuple(wk[k::HOURS_PER_DAY]) for k in range(HOURS_PER_DAY))
    if opt.week2_blocks == "hourly":
        return tuple((h,) for h in wk)
    chunk = HOURS_PER_WEEK // opt.week_blocks
    return tuple(tuple(wk[i : i + chunk]) for i in range(0, len(wk), chunk))


def _splice_phase1(
    stages: list[NewStage],
    opt: LayoutOptions,
    origin: datetime,
    position: Sequence[int],
    t: datetime,
    horizon_end: datetime,
) -> tuple[datetime, int]:
    """Phase 1 = week 2 + the bridge to the month end; returns (t, next phase)."""
    nxt = t + timedelta(days=7)
    wk = list(_hours_between(origin, t, nxt))
    chrono = opt.chronological_weeks
    stages.append(NewStage(1, KIND_WEEK, t, nxt, _week_blocks(wk, opt), chrono))
    t = nxt
    if t != month_start(t):
        bridge_end = next_month_start(t)
        if bridge_end > horizon_end:
            raise ValueError(
                f"horizon end {horizon_end:%Y-%m-%d} leaves no room for the "
                f"bridge ending {bridge_end:%Y-%m-%d}"
            )
        hrs = _hours_between(origin, t, bridge_end)
        stages.append(
            NewStage(1, KIND_BRIDGE, t, bridge_end, _load_blocks(hrs, position), False)
        )
        t = bridge_end
    return t, 2


def _legacy_weeks_bridge(
    stages: list[NewStage],
    opt: LayoutOptions,
    origin: datetime,
    position: Sequence[int],
    t: datetime,
    horizon_end: datetime,
    phase: int,
) -> tuple[datetime, int]:
    """Legacy: one phase per stochastic week, then a bridge phase."""
    chunk = HOURS_PER_WEEK // opt.week_blocks
    for _ in range(opt.stochastic_weeks):
        nxt = t + timedelta(days=7)
        wk = list(_hours_between(origin, t, nxt))
        blocks = tuple(tuple(wk[i : i + chunk]) for i in range(0, len(wk), chunk))
        stages.append(
            NewStage(phase, KIND_WEEK, t, nxt, blocks, opt.chronological_weeks)
        )
        t = nxt
        phase += 1

    if t != month_start(t):  # a bridge only when not already on a month start
        bridge_end = next_month_start(t)
        if (bridge_end - t) < timedelta(days=opt.min_bridge_days):
            bridge_end = next_month_start(bridge_end)
        if bridge_end > horizon_end:
            raise ValueError(
                f"horizon end {horizon_end:%Y-%m-%d} leaves no room for the "
                f"bridge phase ending {bridge_end:%Y-%m-%d}"
            )
        stages.append(
            NewStage(
                phase,
                KIND_BRIDGE,
                t,
                bridge_end,
                _load_blocks(_hours_between(origin, t, bridge_end), position),
                False,
            )
        )
        t = bridge_end
        phase += 1
    return t, phase
