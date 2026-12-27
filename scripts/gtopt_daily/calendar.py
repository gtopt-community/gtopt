# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Phase / stage / block layout of the daily ST/MT case.

Three layouts for a programme whose first day is D (``LayoutOptions.mode``):

``splice`` (default, design decision 2026-11-30)
    =======  ====================================  ==========================
    phase    stages                                blocks
    =======  ====================================  ==========================
    0        D .. D+6, ONE stage (``day``: one     168 x 1 h, chronological
             stage per day, 24 x 1 h each)         (PCP UC week, MIP)
    1        stage A: week 2 (D+7 .. D+13)         ``week2_blocks``:
                                                   ``typical_day`` = 24
                                                   hour-of-day blocks of 7 h
                                                   (``chunks`` /
                                                   ``hourly`` selectable)
             or, with ``workday_holiday``,
             stage A1: working-day typical day     ``workday_grid`` cells
             stage A2: holiday typical day         ``holiday_grid`` cells
             stage B: bridge D+14 .. month end     PLP load blocks; absent
             (any length >= 1 day)                 when D+14 is a 1st
    2 ..     one phase per calendar month          PLP load blocks
    =======  ====================================  ==========================

    Phase 1 opens the PLP hydrologies; its stages have different lengths
    (allowed inside one phase).  A month joins the PLP stages it covers
    (the monthly CEN PLP has 4 stages of 7-9 days per month for its first
    23 months, then monthly ones), always on the 5 PLP hour bands.

``months`` (owner decision 2026-12-21)
    =======  ====================================  ==========================
    phase    stage (ONE per phase)                 blocks
    =======  ====================================  ==========================
    0        the PCP week, D .. D+6                168 x 1 h (``coarsen``
                                                   joins them as the rest)
    1 .. 3   weeks of the first month              typical day
             (``month_weeks`` = 4, the PCP week
             included)
    4        elastic week (``bridge``), 4 to 10    typical day
             days (``elastic_days``), up to a
             month end; more plain weeks come
             first while that is farther, no
             phase when the weeks end on a 1st
    5 ..     one calendar month                    typical day; the first
                                                   ``weekly_months`` have 4
                                                   weekly stages in the phase
    =======  ====================================  ==========================

    ``month_weeks = 2`` with ``elastic_days = None`` is the first version:
    one filler week and one bridge of any length.  The PCP inflow and the
    PLP hydrologies meet in :mod:`gtopt_daily.inflow_condition`.

    Every stage is one typical day; its blocks are contiguous hours.  With
    ``month_blocks = sscc_cne`` they are ONE clock-hour grid: ``month_grid``
    (default ``sscc_cne12``, 12 blocks) for the weeks, the bridge and the
    first ``month_tail_after`` = 23 calendar months of the base (counted
    from its first month: where the CEN monthly PLP goes from weekly to
    monthly stages), then ``month_tail_grid`` (default ``sscc_cne``, the
    original 9 blocks; it wraps midnight, so its stages start at 23 h,
    ``Stage.start_hour = 23``).  A block lasts ``n_days x cell`` hours.  A
    filler week that crosses a month boundary takes both months' data
    (hour-weighted) and the bridge runs to the end of the month where the
    filler ends.  The PLP bands give the energy, not the shape:
    :mod:`gtopt_daily.month_shapes`.

    ``month_blocks`` selects the blocks of every stage (owner decisions
    2026-12-21): ``pet`` (default) = contiguous cells derived from the
    blocks of the PET, 4 in the solar hours, 4 from sunset to the end
    of the evening peak and 4 in the rest of the night, whose cuts change with the calendar month
    (:mod:`gtopt_daily.pet_cuts`); a week or a bridge takes the cuts of
    the month that holds most of its days.  ``sscc_cne`` = the two grids
    ``month_grid`` / ``month_tail_grid``.  ``plp`` = the load blocks of
    the PLP base (its hour-to-block map), with PLP's own values.

    ``month_days = workday_holiday`` (owner decision 2026-12-21) gives the
    weeks, the bridge and the first ``day_type_months`` = 12 calendar
    months two typical days, a working day and a holiday (Saturday, Sunday
    and the Chilean public holidays), of ``day_type_blocks`` = 8 and 5
    contiguous blocks with their own cuts.  They are two stages of the
    phase in one ``cycle_group``, as in ``workday_holiday`` below.

``legacy`` (design doc ``short_medium_term_coupling.md`` section 4.1)
    phase 0 as above; ``stochastic_weeks`` one-week phases of
    ``week_blocks`` chronological chunks; a bridge phase to the end of the
    month (to the next month end when fewer than ``min_bridge_days``
    remain); then calendar months.

``phase0_stages = week`` (owner decision 2026-12-20): phase 0 is ONE
stage ``uc_week_<D>`` of the same hourly blocks instead of one stage per
day.  The week is one monolithic UC MIP whose stages are not cyclic, so
the day partition only adds stage boundaries: per-stage budgets (fuel
offtakes, ``max_starts`` of scope ``horizon`` / ``week``), the commitment
grid cut at midnight.  With one stage they keep their PCP (weekly)
meaning.  Default ``week``: the day layout split the PCP weekly fuel
budget (``Fuel.max_offtake``) into seven equal daily budgets; ``day``
stays reachable by option.

``workday_holiday`` week 2 (owner spec 2026-12-19): the week becomes
two consecutive stages of phase 1, a working-day typical day followed
by a holiday typical day.  The type of each day comes from the hourly
demand (``day_types = demand``, :mod:`gtopt_daily.day_types`) when the
caller passes it, else from the calendar (:func:`is_workday`: Monday to
Friday unless a Chilean holiday or an extra date).  Block k of a typical day holds every
hour of the week's days of that type whose clock hour lies in cell k of
its daily grid (``workday_grid``, default ``sscc_cne12``: 12 cells from
midnight; ``holiday_grid``, default ``sscc_cne``: 9 cells from 23:00, the
cell 23-02 wrapping midnight), so a block lasts ``n_days x cell`` hours
(120 h and 48 h stages).  Both stages carry ``period_hours = 24`` (one
circular day; real time step of a block = its cell length),
``start_hour`` (clock hour of the first cell), ``cycle_weight`` = number
of days of the type (5 / 2, 4 / 3 with a weekday holiday) and one
``cycle_group`` per week: gtopt then chains the ``daily_cycle`` storages
(batteries) over the working days and the holidays and closes the week
(``sum_d w_d * delta_d = 0``).  The week may start on any weekday; the
typical days are circular, so only the day counts matter.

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

import logging
from collections.abc import Collection, Mapping, Sequence
from dataclasses import dataclass
from datetime import date, datetime, timedelta
from typing import Any

from gtopt_daily.pet_cuts import PERIOD_CELLS, cuts_of, day_type_cuts, packaged_cuts
from gtopt_daily.uc_grid import day_cells, parse_day_grid
from gtopt_shared.cl_holidays import chile_holidays as cl_holidays

_LOG = logging.getLogger(__name__)

HOURS_PER_DAY = 24
HOURS_PER_WEEK = 168

#: Stage kinds, in phase order.
KIND_UC_DAY = "uc_day"
#: Phase 0 as ONE stage (``LayoutOptions.phase0_stages = "week"``).
KIND_UC_WEEK = "uc_week"
KIND_WEEK = "week"
KIND_BRIDGE = "bridge"
KIND_MONTH = "month"


#: Layout modes.
MODE_SPLICE = "splice"
MODE_LEGACY = "legacy"
#: PCP week, filler week, variable bridge, calendar months: one phase and
#: one typical-day stage each, all on ``LayoutOptions.month_grid``.
MODE_MONTHS = "months"
LAYOUT_MODES = (MODE_SPLICE, MODE_LEGACY, MODE_MONTHS)
#: Default grids of the ``months`` layout (owner decision 2026-12-21): 12
#: SSCC + CNE blocks up to the switch, the original 9 after it.
DEFAULT_MONTH_GRID = "sscc_cne12"
DEFAULT_MONTH_TAIL_GRID = "sscc_cne"
#: Months of the base, from its first one, before the tail grid.
DEFAULT_MONTH_TAIL_AFTER = 23
#: Block sources of the ``months`` layout (``LayoutOptions.month_blocks``).
BLOCKS_SSCC_CNE = "sscc_cne"
BLOCKS_PLP = "plp"
BLOCKS_PET = "pet"
MONTH_BLOCK_SOURCES = (BLOCKS_PET, BLOCKS_SSCC_CNE, BLOCKS_PLP)
#: Typical days of a stage span of the ``months`` layout.
MONTH_DAY_MODES = ("one", "workday_holiday")
#: Stages of phase 0 (:attr:`LayoutOptions.phase0_stages`): ``day`` = one
#: stage per day (24 hourly blocks each), ``week`` = one stage holding
#: every hourly block of phase 0.
PHASE0_STAGE_MODES = ("day", "week")
#: Block structures of the week-2 stage (splice mode).
WEEK2_BLOCK_MODES = ("typical_day", "chunks", "hourly", "workday_holiday")
#: Day types of the ``workday_holiday`` week.
DAY_WORKDAY = "workday"
DAY_HOLIDAY = "holiday"
#: Default daily grids of the two typical days (``uc_grid.NAMED_GRIDS``).
DEFAULT_WORKDAY_GRID = "sscc_cne12"
DEFAULT_HOLIDAY_GRID = "sscc_cne"


def is_workday(d: date, holidays: Collection[date] = ()) -> bool:
    """Working day: Monday to Friday and not in *holidays*.

    *holidays* (e.g. the official Chilean holidays,
    :meth:`LayoutOptions.holiday_names`) turns a weekday into a holiday;
    a week with one weekday holiday is 4 + 3 days.
    """
    return d.weekday() < 5 and d not in holidays


@dataclass(frozen=True)
class LayoutOptions:
    """Knobs of the phase structure."""

    #: ``splice`` (default), ``legacy`` or ``months``; see the module docstring.
    mode: str = MODE_SPLICE
    #: ``months`` layout: the daily grid of every stage before the tail (a
    #: named grid, ``<p>h`` or the start hours, first break 0).
    month_grid: str = DEFAULT_MONTH_GRID
    #: Grid of the calendar months from month ``month_tail_after`` of the
    #: base on (0 = its first month); None = ``month_grid`` everywhere.
    month_tail_grid: str | None = DEFAULT_MONTH_TAIL_GRID
    month_tail_after: int = DEFAULT_MONTH_TAIL_AFTER
    #: ``months`` layout: block source (:data:`MONTH_BLOCK_SOURCES`):
    #: ``sscc_cne`` = the two grids above; ``plp`` / ``pet`` ignore them.
    month_blocks: str = BLOCKS_PET
    #: Cut table of ``month_blocks = pet``, ``(year, month)`` -> start
    #: hours; None = the packaged one (:mod:`gtopt_daily.pet_cuts`).
    pet_cuts: Mapping[tuple[int, int], tuple[int, ...]] | None = None
    #: Solar, evening-peak and night blocks of the packaged PET cuts.
    pet_blocks: tuple[int, ...] = PERIOD_CELLS
    #: ``months`` layout: ``one`` typical day per phase, or a working day
    #: and a holiday in the weeks, the bridge and the first
    #: ``day_type_months`` calendar months, of ``day_type_blocks`` blocks.
    month_days: str = "one"
    #: ``months`` layout: weekly stages of the first month, the PCP week
    #: included (art. 2-33 of the Chilean operation code asks for a first
    #: month in weekly periods).
    month_weeks: int = 4
    #: A week that crosses a month is two stages of its phase, cut on the 1st,
    #: where the irrigation agreements reset and change.
    split_weeks: bool = True
    #: Phases of the weeks between the PCP week and the first calendar
    #: month (:data:`FIRST_MONTH_PHASES`): ``weeks`` = one phase each;
    #: ``one`` = one phase with the weeks and the elastic week as stages
    #: (the inflows of the whole span are known inside the phase).
    first_month_phase: str = "weeks"
    #: Calendar months after the elastic week split in weekly stages INSIDE
    #: their phase (:data:`WEEK_STARTS`); 0 = every month is one stage.
    #: The operation code asks for weekly periods in the 5 months after
    #: the first one.
    weekly_months: int = 0
    #: Days of the elastic week that ends on a month boundary (shortest,
    #: longest): plain weeks are added while the boundary is farther than
    #: the longest one.  None = one stage of any length up to the month end.
    elastic_days: tuple[int, int] | None = (4, 10)
    day_type_months: int = 12
    day_type_blocks: tuple[int, int] = (8, 5)
    #: Week-2 stage blocks in splice mode: ``typical_day`` (24 hour-of-day
    #: blocks of 7 h), ``chunks`` (``week_blocks`` chronological chunks) or
    #: ``hourly`` (168 one-hour blocks); ``workday_holiday`` (two typical
    #: days, see the module docstring).
    week2_blocks: str = "typical_day"
    #: Daily grids of the working-day / holiday typical days
    #: (``workday_holiday``): a named grid, ``<p>h`` or the start hours.
    workday_grid: str = DEFAULT_WORKDAY_GRID
    holiday_grid: str = DEFAULT_HOLIDAY_GRID
    #: Day types of the typical days: ``demand`` (deduced from the hourly
    #: demand when the days have it, else the calendar) or ``calendar``
    #: (:mod:`gtopt_daily.day_types`).
    day_types: str = "demand"
    #: Calendar day types: the Chilean holiday list
    #: (:mod:`gtopt_shared.cl_holidays`) plus the extra *holidays*.
    chile_holidays: bool = True
    holidays: tuple[date, ...] = ()

    def phase0_stage_hours(self) -> int:
        """Hours of one phase-0 stage: 24 (``day``) or the whole phase."""
        if self.phase0_stages == "week":
            return HOURS_PER_DAY * self.phase0_days
        return HOURS_PER_DAY

    def holiday_names(self, first: date, last: date) -> dict[date, str]:
        """Holidays in [*first*, *last*] of the calendar day types."""
        out = cl_holidays(first, last) if self.chile_holidays else {}
        for d in self.holidays:
            if first <= d <= last:
                out.setdefault(d, "extra holiday (--holiday)")
        return out

    phase0_days: int = 7
    #: Stages of phase 0 (:data:`PHASE0_STAGE_MODES`): ``week`` (default)
    #: = ONE ``uc_week_<date>`` stage of ``24 * phase0_days`` hourly
    #: blocks (the PCP week is one stage, as in the PCP itself: weekly
    #: budgets stay weekly, no per-day stage boundary); ``day`` = one
    #: ``uc_day_<date>`` stage of 24 hourly blocks per day.
    phase0_stages: str = "week"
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
        if self.day_types not in ("demand", "calendar"):
            raise ValueError(
                f"day_types must be demand or calendar, got {self.day_types}"
            )
        for spec in (self.workday_grid, self.holiday_grid):
            parse_day_grid(spec)
        if self.month_blocks not in MONTH_BLOCK_SOURCES:
            raise ValueError(
                f"month_blocks must be one of {MONTH_BLOCK_SOURCES}, "
                f"got {self.month_blocks}"
            )
        if self.month_days not in MONTH_DAY_MODES:
            raise ValueError(
                f"month_days must be one of {MONTH_DAY_MODES}, got {self.month_days}"
            )
        if self.month_days != "one" and self.phase0_stages != "day":
            raise ValueError(
                "month_days workday_holiday needs phase0_stages day: coarsen "
                "groups the PCP week by its daily stages"
            )
        if self.month_weeks < 2:
            raise ValueError("month_weeks must be >= 2 (PCP week and one more)")
        if self.first_month_phase not in FIRST_MONTH_PHASES:
            raise ValueError(
                f"first_month_phase must be one of {FIRST_MONTH_PHASES}, "
                f"got {self.first_month_phase}"
            )
        if self.first_month_phase == "one" and self.month_days != "one":
            raise ValueError("first_month_phase one needs month_days one")
        if self.weekly_months < 0:
            raise ValueError("weekly_months must be >= 0")
        if self.weekly_months and self.month_days != "one":
            raise ValueError(
                "weekly_months needs month_days one: a week of a month is one "
                "typical day"
            )
        if self.elastic_days is not None:
            shortest, longest = self.elastic_days
            if not 1 <= shortest <= longest or longest < shortest + 6:
                raise ValueError(
                    "elastic_days must be SHORTEST,LONGEST with LONGEST >= "
                    f"SHORTEST + 6, got {self.elastic_days}"
                )
        if self.day_type_months < 0:
            raise ValueError("day_type_months must be >= 0")
        parse_day_grid(self.month_grid)
        if self.month_tail_grid is not None:
            parse_day_grid(self.month_tail_grid)
        if self.month_tail_after < 0:
            raise ValueError("month_tail_after must be >= 0")
        if self.phase0_days < 1:
            raise ValueError("phase0_days must be >= 1")
        if self.phase0_stages not in PHASE0_STAGE_MODES:
            raise ValueError(
                f"phase0_stages must be one of {PHASE0_STAGE_MODES}, "
                f"got {self.phase0_stages}"
            )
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
    #: Typical-day stages (``workday_holiday``; ``months`` sets ``breaks``
    #: and, on a wrapping grid, ``start_hour`` only): the day type, the clock hours where the blocks
    #: start (``breaks[k]`` = block k), and the
    #: ``Stage`` fields ``period_hours`` / ``start_hour`` /
    #: ``cycle_group`` / ``cycle_weight``.  ``None`` on other stages.
    day_type: str | None = None
    breaks: tuple[int, ...] | None = None
    period_hours: float | None = None
    start_hour: float | None = None
    cycle_group: int | None = None
    cycle_weight: float | None = None
    #: Hour whose base stage gives the per-stage values; None = the last
    #: hour of the blocks (a typical day of a longer span: the span's).
    end_hour: int | None = None

    @property
    def label(self) -> str:
        """Stage name: kind, day type (typical days), start date."""
        kind = f"{self.kind}_{self.day_type}" if self.day_type else self.kind
        return f"{kind}_{self.start:%Y%m%d}"

    @property
    def hours(self) -> int:
        """Stage length in hours."""
        return sum(len(b) for b in self.blocks)

    @property
    def last_hour(self) -> int:
        """Offset of the last hour of the stage."""
        if self.end_hour is not None:
            return self.end_hour
        return max(max(b) for b in self.blocks)


@dataclass(frozen=True)
class Layout:
    """The full stage list plus derived phase ranges."""

    origin: datetime
    day: date
    stages: tuple[NewStage, ...]
    #: Base hours after the last stage that the layout drops.
    dropped_tail_hours: int
    #: ``LayoutOptions.mode`` that made it.
    mode: str = MODE_SPLICE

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
    day_types: Mapping[date, str] | None = None,
) -> Layout:
    """Build the layout for programme day *day*.

    *origin* is hour 0 of the base hourly grid and ``position[h]`` the
    block position (0-based) of base hour *h* inside its base stage; its
    length is the base horizon in hours.  *day_types* (date -> workday /
    holiday) sets the typical days of ``workday_holiday``; unset days
    follow the calendar.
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
    p0_days = opt.phase0_stage_hours() // HOURS_PER_DAY
    kind0 = KIND_UC_WEEK if opt.phase0_stages == "week" else KIND_UC_DAY
    for _ in range(opt.phase0_days // p0_days):
        nxt = t + timedelta(days=p0_days)
        hrs = _hours_between(origin, t, nxt)
        stages.append(NewStage(phase, kind0, t, nxt, tuple((h,) for h in hrs), True))
        t = nxt
    phase += 1

    if opt.mode == MODE_SPLICE:
        t, phase = _splice_phase1(
            stages, opt, origin, position, t, horizon_end, day_types
        )
    elif opt.mode == MODE_MONTHS:
        t, phase = _month_layout_stages(stages, opt, origin, position, t, horizon_end)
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
    return Layout(origin, day, tuple(stages), dropped, opt.mode)


def _week_blocks(wk: list[int], opt: LayoutOptions) -> tuple[tuple[int, ...], ...]:
    """Blocks of a one-week stage (splice ``week2_blocks``)."""
    if opt.week2_blocks == "typical_day":
        return tuple(tuple(wk[k::HOURS_PER_DAY]) for k in range(HOURS_PER_DAY))
    if opt.week2_blocks == "hourly":
        return tuple((h,) for h in wk)
    chunk = HOURS_PER_WEEK // opt.week_blocks
    return tuple(tuple(wk[i : i + chunk]) for i in range(0, len(wk), chunk))


def typical_day_blocks(
    day_hours: Sequence[Sequence[int]], breaks: Sequence[int]
) -> tuple[int, tuple[tuple[int, ...], ...]]:
    """``(start_hour, blocks)`` of a typical day over some days.

    ``day_hours[d][c]`` is the hour offset of clock hour *c* (0..23) of day
    *d*; block k joins, day by day, the hours of cell k of the circular
    grid *breaks* (:func:`gtopt_daily.uc_grid.day_cells`).
    """
    start, cells = day_cells(breaks)
    blocks = tuple(tuple(hrs[c] for hrs in day_hours for c in cell) for cell in cells)
    return start, blocks


def typical_day_stages(
    phase: int,
    origin: datetime,
    t: datetime,
    nxt: datetime,
    opt: LayoutOptions,
    group: int,
    day_types: Mapping[date, str] | None = None,
    kind_of_stage: str = KIND_WEEK,
    day_grids: tuple[str, str] | None = None,
) -> list[NewStage]:
    # pylint: disable=too-many-arguments,too-many-positional-arguments,too-many-locals
    """Working-day then holiday typical day of the days of [*t*, *nxt*).

    The type of a day is ``day_types[date]``, else the calendar.
    *day_grids* replaces the option grids (``months`` layout): both stages
    then take their per-stage values at the end of the span.
    """
    days: dict[str, list[list[int]]] = {DAY_WORKDAY: [], DAY_HOLIDAY: []}
    hol = opt.holiday_names(t.date(), nxt.date())
    given = day_types or {}
    d = t
    while d < nxt:
        cal = DAY_WORKDAY if is_workday(d.date(), hol) else DAY_HOLIDAY
        kind = given.get(d.date(), cal)
        days[kind].append(list(_hours_between(origin, d, d + timedelta(days=1))))
        d += timedelta(days=1)
    grids = dict(
        zip(days, day_grids or (opt.workday_grid, opt.holiday_grid), strict=True)
    )
    end = _hours_between(origin, t, nxt)[-1] if day_grids else None
    out = []
    for kind, day_hours in days.items():
        if not day_hours:
            continue
        breaks = parse_day_grid(grids[kind])
        start, blocks = typical_day_blocks(day_hours, breaks)
        out.append(
            NewStage(
                phase,
                kind_of_stage,
                t,
                nxt,
                blocks,
                opt.chronological_weeks,
                day_type=kind,
                breaks=tuple(c[0] for c in day_cells(breaks)[1]),
                period_hours=float(HOURS_PER_DAY),
                start_hour=float(start),
                cycle_group=group,
                cycle_weight=float(len(day_hours)),
                end_hour=end,
            )
        )
    return out


def _splice_phase1(
    stages: list[NewStage],
    opt: LayoutOptions,
    origin: datetime,
    position: Sequence[int],
    t: datetime,
    horizon_end: datetime,
    day_types: Mapping[date, str] | None = None,
) -> tuple[datetime, int]:
    """Phase 1 = week 2 + the bridge to the month end; returns (t, next phase)."""
    nxt = t + timedelta(days=7)
    wk = list(_hours_between(origin, t, nxt))
    chrono = opt.chronological_weeks
    if opt.week2_blocks == "workday_holiday":
        group = 1 + len({s.cycle_group for s in stages if s.cycle_group})
        stages += typical_day_stages(1, origin, t, nxt, opt, group, day_types)
    else:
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


def month_grid_at(origin: datetime, t: datetime, opt: LayoutOptions) -> str:
    """Daily grid of the stage that starts at *t* (``sscc_cne`` blocks).

    The tail starts at a calendar month; with ``month_tail_after = 0`` it
    is the only grid, weeks and bridge included.
    """
    if opt.month_tail_grid is None:
        return opt.month_grid
    if opt.month_tail_after == 0:
        return opt.month_tail_grid
    switch = month_tail_start(origin, opt)
    return opt.month_grid if switch is None or t < switch else opt.month_tail_grid


def own_month(t: datetime, nxt: datetime) -> datetime:
    """A day of the month with most days of [*t*, *nxt*) (earlier on a tie)."""
    later = nxt - next_month_start(t)
    return nxt - timedelta(days=1) if later > nxt - t - later else t


def day_type_grids(t: datetime, nxt: datetime, opt: LayoutOptions) -> tuple[str, str]:
    """Working-day and holiday grids of the span (``workday_holiday``)."""
    own = own_month(t, nxt)
    work, free = (
        cuts_of(day_type_cuts(kind, n), own)
        for kind, n in zip((DAY_WORKDAY, DAY_HOLIDAY), opt.day_type_blocks, strict=True)
    )
    return work, free


def month_stage(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    phase: int,
    kind: str,
    origin: datetime,
    t: datetime,
    nxt: datetime,
    opt: LayoutOptions,
    position: Sequence[int],
) -> NewStage:
    """The one stage of [*t*, *nxt*) on the blocks of ``opt.month_blocks``."""
    hours = _hours_between(origin, t, nxt)
    if opt.month_blocks == BLOCKS_PLP:
        return NewStage(phase, kind, t, nxt, _load_blocks(hours, position), False)
    if opt.month_blocks == BLOCKS_PET:
        cuts = opt.pet_cuts or packaged_cuts(opt.pet_blocks)
        grid = cuts_of(cuts, own_month(t, nxt))
    else:
        grid = month_grid_at(origin, t if kind == KIND_MONTH else origin, opt)
    return _typical_stage(phase, kind, origin, t, nxt, grid)


def _typical_stage(
    phase: int, kind: str, origin: datetime, t: datetime, nxt: datetime, grid: str
) -> NewStage:
    """One typical day over the days of [*t*, *nxt*) on the clock grid *grid*."""
    hrs = list(_hours_between(origin, t, nxt))
    days = [hrs[i : i + HOURS_PER_DAY] for i in range(0, len(hrs), HOURS_PER_DAY)]
    breaks = parse_day_grid(grid)
    start, blocks = typical_day_blocks(days, breaks)
    return NewStage(
        phase,
        kind,
        t,
        nxt,
        blocks,
        False,
        breaks=tuple(c[0] for c in day_cells(breaks)[1]),
        start_hour=float(start) if start else None,
    )


#: Phases of the weeks of the first month.
FIRST_MONTH_PHASES = ("weeks", "one")
#: First days of the weekly stages of a calendar month (7, 8, 8 and 5 to 8
#: days), the split of the CEN monthly PLP.
WEEK_STARTS = (1, 8, 16, 24)


def _month_weeks(
    t: datetime, opt: LayoutOptions
) -> tuple[list[tuple[datetime, datetime]], datetime]:
    """Plain weeks after the PCP week and the end of the elastic one.

    The end equals the end of the last plain week when that is a month
    boundary (no elastic week).
    """
    week = timedelta(days=7)
    weeks = [(t + k * week, t + (k + 1) * week) for k in range(opt.month_weeks - 1)]
    while True:
        end = weeks[-1][1]
        if end == month_start(end):
            return weeks, end
        boundary = next_month_start(end)
        if opt.elastic_days is None:
            return weeks, boundary
        shortest, longest = opt.elastic_days
        left = (boundary - end).days
        if shortest <= left <= longest:
            return weeks, boundary
        if left < shortest:  # the last plain week takes the few days left
            return [*weeks[:-1], (weeks[-1][0], boundary)], boundary
        weeks.append((end, end + week))


def _month_layout_stages(
    stages: list[NewStage],
    opt: LayoutOptions,
    origin: datetime,
    position: Sequence[int],
    t: datetime,
    horizon_end: datetime,
) -> tuple[datetime, int]:
    # pylint: disable=too-many-arguments,too-many-positional-arguments
    """``months``: weeks, elastic week and calendar months, one phase each."""
    weeks, bridge_end = _month_weeks(t, opt)
    filler_end = weeks[-1][1]
    if bridge_end > horizon_end:
        raise ValueError(
            f"horizon end {horizon_end:%Y-%m-%d} leaves no room for the "
            f"weeks and the elastic week ending {bridge_end:%Y-%m-%d}"
        )
    spans = [(KIND_WEEK, a, b) for a, b in weeks]
    if bridge_end > filler_end:
        spans.append((KIND_BRIDGE, filler_end, bridge_end))
    t = bridge_end
    while t < horizon_end:
        spans.append((KIND_MONTH, t, next_month_start(t)))
        t = next_month_start(t)
    one_day_from = add_months(bridge_end, opt.day_type_months)
    weekly_until = add_months(bridge_end, opt.weekly_months)
    n_first = len(spans) - sum(kind == KIND_MONTH for kind, _, _ in spans)
    joined = n_first - 1 if opt.first_month_phase == "one" else 0
    for k, (kind, a, b) in enumerate(spans, start=1):
        phase = max(1, k - joined)
        if kind == KIND_MONTH and a < weekly_until:
            cuts = [a + timedelta(days=d - 1) for d in WEEK_STARTS] + [b]
            stages += [
                month_stage(phase, KIND_WEEK, origin, x, y, opt, position)
                for x, y in zip(cuts, cuts[1:])
            ]
            continue
        if opt.month_days == "one" or a >= one_day_from:
            # A week that crosses a month is two stages of its phase: the
            # irrigation agreements reset and change on the 1st.
            cut = next_month_start(a)
            cuts = [a, cut, b] if opt.split_weeks and cut < b else [a, b]
            stages += [
                month_stage(phase, kind, origin, x, y, opt, position)
                for x, y in zip(cuts, cuts[1:])
            ]
            continue
        # one cycle group per phase; coarsen gives the PCP week a new one
        stages += typical_day_stages(
            phase, origin, a, b, opt, phase, None, kind, day_type_grids(a, b, opt)
        )
    return t, 1 + len(spans) - joined


def month_tail_start(origin: datetime, opt: LayoutOptions) -> datetime | None:
    """First month on the tail grid (``months`` layout); None = no tail."""
    if opt.month_tail_grid is None:
        return None
    return add_months(month_start(origin), opt.month_tail_after)


def day_order_stages(
    layout: Layout, hour_stage: Sequence[int], base_plain: Collection[int]
) -> set[int]:
    """Stages (1-based) whose blocks follow the hours of a day.

    The hourly PCP week, the week on hour-of-day blocks or on consecutive
    chunks and every typical day on a clock grid do, marked with
    ``period_hours`` or not.  The PLP load blocks of a bridge or a month do
    when those of the base do: *base_plain* are the positions of the base
    stages with other blocks, *hour_stage* the base stage of every hour.
    """
    out: set[int] = set()
    for uid, st in enumerate(layout.stages, start=1):
        load_blocks = st.breaks is None and (
            st.kind in (KIND_BRIDGE, KIND_MONTH)
            or (layout.mode == MODE_MONTHS and st.kind == KIND_WEEK)
        )
        if not (
            load_blocks
            and any(int(hour_stage[h]) in base_plain for b in st.blocks for h in b)
        ):
            out.add(uid)
    return out


def set_periodic_storage(
    case_options: dict[str, Any], stages: list[dict[str, Any]]
) -> str | None:
    """``model_options.periodic_storage = true`` when typical days exist.

    Only the typical-day stages (``period_hours`` 24 in a ``cycle_group``)
    may be periodic: any other periodic stage would change its storage
    balance too, so it is an error.  A value already in the case is kept.
    """

    def is_periodic(st: dict[str, Any]) -> bool:  # Stage::is_periodic
        flag = st.get("periodic")
        if flag is not None:
            return bool(flag)
        return "period_hours" in st or st.get("sampling") == "point"

    periodic = [st for st in stages if is_periodic(st)]
    if not periodic:
        return None
    other = [
        st.get("name", st.get("uid"))
        for st in periodic
        if "cycle_group" not in st
        or st.get("period_hours") != 24.0
        or st.get("sampling") == "point"
    ]
    if other:
        raise ValueError(
            f"periodic stages that are not typical days: {other[:5]}; "
            "model_options.periodic_storage would change their storages"
        )
    mo = case_options.setdefault("model_options", {})
    if "periodic_storage" in mo:
        _LOG.info("periodic_storage = %s kept from the case", mo["periodic_storage"])
        return (
            f"model_options.periodic_storage = {mo['periodic_storage']} kept "
            "from the case (the typical days want true)"
        )
    mo["periodic_storage"] = True
    return (
        "model_options.periodic_storage = true: the typical-day stages run "
        "their storages one day on real time steps (state storages end at "
        "s + n*delta); no other stage is periodic"
    )
