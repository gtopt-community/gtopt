# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Stage structure of the daily layout (design doc section 4.1)."""

from __future__ import annotations

from datetime import date, datetime, timedelta

import pytest

from gtopt_daily.calendar import (
    DAY_HOLIDAY,
    DAY_WORKDAY,
    KIND_BRIDGE,
    KIND_MONTH,
    KIND_UC_DAY,
    KIND_UC_WEEK,
    KIND_WEEK,
    MODE_LEGACY,
    LayoutOptions,
    add_months,
    build_layout,
    is_workday,
    month_start,
    next_month_start,
    typical_day_blocks,
)

ORIGIN = datetime(2026, 10, 1)
#: The stage-indexed layout tests below pin the day layout of phase 0
#: (7 ``uc_day`` stages); the default one-stage week is covered by
#: ``test_default_phase0_is_one_week_stage`` and ``test_phase0_week.py``.
DAYS = LayoutOptions(phase0_stages="day")
LEGACY = LayoutOptions(mode=MODE_LEGACY, phase0_stages="day")


def _positions(n_days: int) -> list[int]:
    # 3 load levels by hour of day
    return [0 if h % 24 < 8 else (1 if h % 24 < 18 else 2) for h in range(24 * n_days)]


def _days(a: datetime, b: datetime) -> int:
    return (b - a).days


def test_month_helpers() -> None:
    assert month_start(datetime(2026, 11, 17, 5)) == datetime(2026, 11, 1)
    assert next_month_start(datetime(2026, 12, 3)) == datetime(2027, 1, 1)
    assert add_months(datetime(2026, 1, 31), 1) == datetime(2026, 2, 28)
    assert add_months(datetime(2026, 11, 3), 24) == datetime(2028, 11, 3)
    assert add_months(datetime(2026, 3, 15), -3) == datetime(2025, 12, 15)


def test_legacy_layout_phase_structure() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos, LEGACY)
    kinds = lay.kinds()
    assert kinds[:4] == [KIND_UC_DAY, KIND_WEEK, KIND_WEEK, KIND_BRIDGE]
    assert set(kinds[4:]) == {KIND_MONTH}
    phases = lay.phases
    assert phases[0] == (0, 7)
    assert all(c == 1 for _, c in phases[1:])
    # phase 0: 7 daily chronological stages of 24 one-hour blocks
    for st in lay.stages[:7]:
        assert st.chronological
        assert len(st.blocks) == 24
        assert all(len(b) == 1 for b in st.blocks)
    # weeks: 24 chunks of 7 h, not chronological by default
    wk = lay.stages[7]
    assert wk.start == datetime(2026, 11, 10)
    assert [len(b) for b in wk.blocks] == [7] * 24
    assert not wk.chronological
    # bridge to the end of November, then calendar months
    br = lay.stages[9]
    assert (br.start, br.end) == (datetime(2026, 11, 24), datetime(2026, 12, 1))
    assert lay.stages[10].start == datetime(2026, 12, 1)
    assert lay.end == datetime(2027, 4, 1)
    assert lay.dropped_tail_hours == 0


def test_stages_tile_the_horizon_without_gaps() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos, DAYS)
    hours = [h for st in lay.stages for b in st.blocks for h in b]
    start = int((datetime(2026, 11, 3) - ORIGIN) / timedelta(hours=1))
    assert hours == sorted(hours) or sorted(hours) == list(
        range(start, start + len(hours))
    )
    assert sorted(hours) == list(range(start, start + len(hours)))
    for a, b in zip(lay.stages, lay.stages[1:], strict=False):
        assert a.end == b.start
        assert a.hours == int((a.end - a.start) / timedelta(hours=1))


def test_month_load_blocks_follow_base_positions() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos, DAYS)
    dec = next(s for s in lay.stages if s.start == datetime(2026, 12, 1))
    assert [len(b) for b in dec.blocks] == [31 * 8, 31 * 10, 31 * 6]
    assert dec.last_hour == max(max(b) for b in dec.blocks)


def test_short_bridge_extends_to_next_month() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    # D = Nov 10 -> weeks end Dec 1? D+21 = Dec 1 -> month start, no bridge
    lay = build_layout(date(2026, 11, 10), ORIGIN, pos, LEGACY)
    assert KIND_BRIDGE not in lay.kinds()
    # D = Nov 12 -> weeks end Dec 3: 28 days to Jan 1 -> bridge Dec 3..Jan 1
    lay = build_layout(date(2026, 11, 12), ORIGIN, pos, LEGACY)
    br = lay.stages[9]
    assert br.kind == KIND_BRIDGE and br.end == datetime(2027, 1, 1)
    # D = Nov 5: weeks end Nov 26, 5 days left < 7 -> bridge to Jan 1
    lay = build_layout(date(2026, 11, 5), ORIGIN, pos, LEGACY)
    br = lay.stages[9]
    assert (br.start, br.end) == (datetime(2026, 11, 26), datetime(2027, 1, 1))
    lay = build_layout(
        date(2026, 11, 5),
        ORIGIN,
        pos,
        LayoutOptions(mode=MODE_LEGACY, min_bridge_days=0, phase0_stages="day"),
    )
    assert lay.stages[9].end == datetime(2026, 12, 1)


def test_horizon_months_truncates_and_reports_tail() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(
        date(2026, 11, 3),
        ORIGIN,
        pos,
        LayoutOptions(horizon_months=3, phase0_stages="day"),
    )
    assert lay.end == datetime(2027, 2, 1)
    assert lay.dropped_tail_hours == 24 * _days(
        datetime(2027, 2, 1), datetime(2027, 4, 1)
    )


def test_options_variants() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    opt = LayoutOptions(
        mode=MODE_LEGACY,
        phase0_days=2,
        stochastic_weeks=1,
        week_blocks=42,
        chronological_weeks=True,
        phase0_stages="day",
    )
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos, opt)
    assert lay.phases[0] == (0, 2)
    wk = lay.stages[2]
    assert wk.kind == KIND_WEEK and wk.chronological and len(wk.blocks) == 42


@pytest.mark.parametrize(
    "opt",
    [
        LayoutOptions(phase0_days=0),
        LayoutOptions(stochastic_weeks=-1),
        LayoutOptions(week_blocks=5),
        LayoutOptions(week_blocks=0),
        LayoutOptions(min_bridge_days=-1),
        LayoutOptions(horizon_months=0),
        LayoutOptions(mode="bogus"),
        LayoutOptions(week2_blocks="bogus"),
    ],
)
def test_invalid_options(opt: LayoutOptions) -> None:
    with pytest.raises(ValueError):
        opt.validate()


def test_day_outside_base() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    with pytest.raises(ValueError, match="before the base start"):
        build_layout(date(2026, 9, 1), ORIGIN, pos, DAYS)
    with pytest.raises(ValueError):
        build_layout(date(2027, 3, 20), ORIGIN, pos, DAYS)


def test_base_too_short_for_weeks() -> None:
    pos = _positions(_days(ORIGIN, datetime(2026, 11, 15)))
    with pytest.raises(ValueError):
        build_layout(
            date(2026, 11, 3),
            ORIGIN,
            pos,
            LayoutOptions(mode=MODE_LEGACY, stochastic_weeks=0, phase0_stages="day"),
        )


def _splice(day: date, **kw: object) -> list:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    return list(
        build_layout(
            day, ORIGIN, pos, LayoutOptions(**{"phase0_stages": "day", **kw})
        ).stages
    )  # type: ignore[arg-type]


def test_default_phase0_is_one_week_stage() -> None:
    """Default ``phase0_stages = week``: phase 0 = ONE 168-block stage."""
    assert LayoutOptions().phase0_stages == "week"
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos)
    days = build_layout(date(2026, 11, 3), ORIGIN, pos, DAYS)
    assert lay.kinds()[:3] == [KIND_UC_WEEK, KIND_WEEK, KIND_MONTH]
    assert lay.phases[0] == (0, 1)
    assert len(lay.stages[0].blocks) == 168 and lay.stages[0].chronological
    assert [h for b in lay.stages[0].blocks for h in b] == [
        h for st in days.stages[:7] for b in st.blocks for h in b
    ]
    # every later stage is the same in both layouts
    assert [(s.kind, s.start, s.end, s.blocks) for s in lay.stages[1:]] == [
        (s.kind, s.start, s.end, s.blocks) for s in days.stages[7:]
    ]


def test_splice_layout_mid_month() -> None:
    """D = Nov 3: phase 1 = week Nov 10-16 + bridge Nov 17 - Dec 1."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos, DAYS)
    assert lay.kinds()[:3] == [KIND_UC_DAY, KIND_WEEK, KIND_MONTH]
    assert lay.phases[:3] == [(0, 7), (7, 2), (9, 1)]
    wk, br, dec = lay.stages[7], lay.stages[8], lay.stages[9]
    assert (wk.phase, br.phase, dec.phase) == (1, 1, 2)
    assert (wk.start, wk.end) == (datetime(2026, 11, 10), datetime(2026, 11, 17))
    # typical day: block k = hour k of each of the 7 days, not chronological
    assert len(wk.blocks) == 24 and all(len(b) == 7 for b in wk.blocks)
    assert wk.blocks[0][1] - wk.blocks[0][0] == 24
    assert not wk.chronological
    assert br.kind == KIND_BRIDGE
    assert (br.start, br.end) == (datetime(2026, 11, 17), datetime(2026, 12, 1))
    assert [len(b) for b in br.blocks] == [14 * 8, 14 * 10, 14 * 6]  # PLP bands
    assert (dec.start, dec.end) == (datetime(2026, 12, 1), datetime(2027, 1, 1))
    assert all(s.kind == KIND_MONTH for s in lay.stages[9:])
    hours = sorted(h for st in lay.stages for b in st.blocks for h in b)
    assert hours == list(range(hours[0], hours[0] + len(hours)))


def test_splice_no_bridge_when_day15_is_the_first() -> None:
    st = _splice(date(2026, 11, 17))  # D+14 = Dec 1
    assert [s.kind for s in st[7:9]] == [KIND_WEEK, KIND_MONTH]
    assert st[8].phase == 2 and st[8].start == datetime(2026, 12, 1)


@pytest.mark.parametrize(
    ("day", "bridge_days"),
    [
        (date(2026, 11, 16), 1),  # D+14 = Nov 30 (30-day month)
        (date(2026, 12, 17), 1),  # D+14 = Dec 31
        (date(2027, 2, 14), 1),  # D+14 = Feb 28 (non-leap)
        (date(2026, 11, 15), 2),  # D+14 = Nov 29
        (date(2026, 11, 14), 3),  # D+14 = Nov 28
        (date(2026, 12, 1), 17),  # D on the 1st: bridge Dec 15 .. Jan 1
    ],
)
def test_splice_bridge_any_length(day: date, bridge_days: int) -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 5, 1)))
    lay = build_layout(day, ORIGIN, pos, DAYS)
    br = lay.stages[8]
    assert br.kind == KIND_BRIDGE and br.phase == 1
    assert (br.end - br.start).days == bridge_days
    assert br.end == next_month_start(br.start)
    assert lay.stages[9].kind == KIND_MONTH and lay.stages[9].phase == 2


def test_splice_leap_february() -> None:
    origin = datetime(2028, 1, 1)
    pos = _positions(_days(origin, datetime(2028, 6, 1)))
    lay = build_layout(date(2028, 2, 15), origin, pos, DAYS)  # D+14 = Feb 29
    br = lay.stages[8]
    assert (br.start, br.end) == (datetime(2028, 2, 29), datetime(2028, 3, 1))


def test_splice_week2_block_modes() -> None:
    st = _splice(date(2026, 11, 3), week2_blocks="hourly")
    assert len(st[7].blocks) == 168 and not st[7].chronological
    st = _splice(date(2026, 11, 3), week2_blocks="chunks", week_blocks=42)
    assert [len(b) for b in st[7].blocks] == [4] * 42
    st = _splice(date(2026, 11, 3), chronological_weeks=True)
    assert st[7].chronological


def test_splice_bridge_beyond_horizon() -> None:
    pos = _positions(_days(ORIGIN, datetime(2026, 11, 30)))
    with pytest.raises(ValueError, match="no room for the bridge"):
        build_layout(date(2026, 11, 3), ORIGIN, pos, DAYS)


# --- workday_holiday week 2 ---------------------------------------------

WH = {"week2_blocks": "workday_holiday", "phase0_stages": "day"}
WORK_CELLS = [2, 1, 4, 1, 2, 3, 3, 2, 1, 3, 1, 1]  # sscc_cne12 (from 00:00)
HOLI_CELLS = [3, 5, 1, 2, 6, 2, 1, 3, 1]  # sscc_cne (from 23:00)


def _clock(h: int) -> datetime:
    return ORIGIN + timedelta(hours=h)


@pytest.mark.parametrize("day", [date(2026, 11, 2), date(2026, 11, 4)])
def test_workday_holiday_stages(day: date) -> None:
    """Week 2 = working-day (12 blocks) then holiday (9 blocks) typical day."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(day, ORIGIN, pos, LayoutOptions(**WH))  # type: ignore[arg-type]
    wd, hd, br = lay.stages[7], lay.stages[8], lay.stages[9]
    assert lay.phases[1] == (7, 3)
    assert (wd.phase, hd.phase, br.phase) == (1, 1, 1)
    assert (wd.kind, hd.kind, br.kind) == (KIND_WEEK, KIND_WEEK, KIND_BRIDGE)
    assert (wd.day_type, hd.day_type) == (DAY_WORKDAY, DAY_HOLIDAY)
    week0 = datetime(day.year, day.month, day.day) + timedelta(days=7)
    assert wd.start == hd.start == week0 and wd.end == hd.end == br.start
    assert wd.label != hd.label and wd.label.startswith("week_workday_")
    # 12 / 9 blocks, block k = n_days x its cell
    assert [len(b) for b in wd.blocks] == [5 * c for c in WORK_CELLS]
    assert [len(b) for b in hd.blocks] == [2 * c for c in HOLI_CELLS]
    assert (wd.hours, hd.hours) == (120, 48)
    assert wd.breaks == (0, 2, 3, 7, 8, 10, 13, 16, 18, 19, 22, 23)
    assert hd.breaks == (23, 2, 7, 8, 10, 16, 18, 19, 22)
    assert (wd.start_hour, hd.start_hour) == (0.0, 23.0)
    assert (wd.period_hours, hd.period_hours) == (24.0, 24.0)
    assert (wd.cycle_weight, hd.cycle_weight) == (5.0, 2.0)
    assert wd.cycle_group == hd.cycle_group == 1
    assert br.cycle_group is None and br.period_hours is None
    assert not (wd.chronological or hd.chronological)
    # the day types and the clock hours of every block
    for st, cells, workday in ((wd, WORK_CELLS, True), (hd, HOLI_CELLS, False)):
        start = int(st.start_hour or 0)
        lo = 0
        for blk, n in zip(st.blocks, cells, strict=True):
            clock = {(start + lo + k) % 24 for k in range(n)}
            assert {_clock(h).hour for h in blk} == clock
            assert all((_clock(h).weekday() < 5) == workday for h in blk)
            lo += n
    # the two stages tile the week, every hour once
    hours = sorted(h for st in (wd, hd) for b in st.blocks for h in b)
    first = int((week0 - ORIGIN) / timedelta(hours=1))
    assert hours == list(range(first, first + 168))


def test_holiday_block_wraps_midnight() -> None:
    """The 23-02 block: 23:00, 00:00 and 01:00 of each holiday day."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 4), ORIGIN, pos, LayoutOptions(**WH))  # type: ignore[arg-type]
    hd = lay.stages[8]
    got = sorted(_clock(h) for h in hd.blocks[0])
    sat, sun = datetime(2026, 11, 14), datetime(2026, 11, 15)
    want = [d + timedelta(hours=k) for d in (sat, sun) for k in (0, 1, 23)]
    assert got == sorted(want)


def test_workday_holiday_options() -> None:
    """Holidays on a weekday, other grids, chronological weeks."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    opt = LayoutOptions(
        week2_blocks="workday_holiday",
        workday_grid="6h",
        holiday_grid="0,8,18,23",
        holidays=(date(2026, 11, 11),),
        chronological_weeks=True,
        phase0_stages="day",
    )
    lay = build_layout(date(2026, 11, 4), ORIGIN, pos, opt)
    wd, hd = lay.stages[7], lay.stages[8]
    assert (wd.cycle_weight, hd.cycle_weight) == (4.0, 3.0)
    assert [len(b) for b in wd.blocks] == [24] * 4
    assert [len(b) for b in hd.blocks] == [24, 30, 15, 3]
    assert hd.start_hour == 0.0 and wd.chronological and hd.chronological
    assert is_workday(date(2026, 11, 11)) and not is_workday(date(2026, 11, 14))
    assert not is_workday(date(2026, 11, 11), {date(2026, 11, 11)})


def test_typical_day_blocks_order() -> None:
    """Days in the given order, hours of each cell in time order."""
    days = [list(range(24)), list(range(100, 124))]
    start, blocks = typical_day_blocks(days, [2, 12])
    assert start == 12
    wrap = (*range(12, 24), 0, 1)
    assert blocks[0] == wrap + tuple(100 + h for h in wrap)
    assert blocks[1] == tuple(range(2, 12)) + tuple(range(102, 112))


@pytest.mark.parametrize("grid", ["7h", "x", "3,1", "0,24"])
def test_workday_holiday_bad_grid(grid: str) -> None:
    with pytest.raises(ValueError, match="block"):
        LayoutOptions(week2_blocks="workday_holiday", holiday_grid=grid).validate()


def test_workday_holiday_all_holidays() -> None:
    """A week without working days: one holiday stage of 7 days."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    week = [date(2026, 11, 11) + timedelta(days=k) for k in range(7)]
    opt = LayoutOptions(
        week2_blocks="workday_holiday", holidays=tuple(week), phase0_stages="day"
    )
    lay = build_layout(date(2026, 11, 4), ORIGIN, pos, opt)
    hd = lay.stages[7]
    assert hd.day_type == DAY_HOLIDAY and hd.cycle_weight == 7.0
    assert lay.stages[8].kind == KIND_BRIDGE


def test_chilean_holiday_week() -> None:
    """Week Dec 7-13 2026: Tuesday Dec 8 is a holiday -> 4 + 3 days."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 30), ORIGIN, pos, LayoutOptions(**WH))  # type: ignore[arg-type]
    wd, hd = lay.stages[7], lay.stages[8]
    assert (wd.cycle_weight, hd.cycle_weight) == (4.0, 3.0)
    assert (wd.hours, hd.hours) == (96, 72)
    days = {_clock(h).date() for b in hd.blocks for h in b}
    assert days == {date(2026, 12, 8), date(2026, 12, 12), date(2026, 12, 13)}
    assert [len(b) for b in hd.blocks] == [3 * c for c in HOLI_CELLS]
    # without the Chilean list: 5 + 2; an extra date: 3 + 4
    off = LayoutOptions(
        week2_blocks="workday_holiday", chile_holidays=False, phase0_stages="day"
    )
    lay = build_layout(date(2026, 11, 30), ORIGIN, pos, off)
    assert lay.stages[7].cycle_weight == 5.0
    extra = LayoutOptions(**WH, holidays=(date(2026, 12, 7), date(2027, 1, 1)))  # type: ignore[arg-type]
    lay = build_layout(date(2026, 11, 30), ORIGIN, pos, extra)
    assert (lay.stages[7].cycle_weight, lay.stages[8].cycle_weight) == (3.0, 4.0)
    assert extra.holiday_names(date(2026, 12, 7), date(2026, 12, 8)) == {
        date(2026, 12, 7): "extra holiday (--holiday)",
        date(2026, 12, 8): "Inmaculada Concepción",
    }


def test_day_types_given_and_option() -> None:
    """Given day types override the calendar; bad mode rejected."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    sat = date(2026, 11, 14)
    lay = build_layout(
        date(2026, 11, 4),
        ORIGIN,
        pos,
        LayoutOptions(**WH),
        {sat: DAY_WORKDAY},  # type: ignore[arg-type]
    )
    assert (lay.stages[7].cycle_weight, lay.stages[8].cycle_weight) == (6.0, 1.0)
    with pytest.raises(ValueError, match="day_types"):
        LayoutOptions(day_types="x").validate()
