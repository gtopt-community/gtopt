# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Stage structure of the daily layout (design doc section 4.1)."""

from __future__ import annotations

from datetime import date, datetime, timedelta

import pytest

from gtopt_daily.calendar import (
    KIND_BRIDGE,
    KIND_MONTH,
    KIND_UC_DAY,
    KIND_WEEK,
    MODE_LEGACY,
    LayoutOptions,
    add_months,
    build_layout,
    month_start,
    next_month_start,
)

ORIGIN = datetime(2026, 10, 1)
LEGACY = LayoutOptions(mode=MODE_LEGACY)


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
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos)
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
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos)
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
        LayoutOptions(mode=MODE_LEGACY, min_bridge_days=0),
    )
    assert lay.stages[9].end == datetime(2026, 12, 1)


def test_horizon_months_truncates_and_reports_tail() -> None:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos, LayoutOptions(horizon_months=3))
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
        build_layout(date(2026, 9, 1), ORIGIN, pos)
    with pytest.raises(ValueError):
        build_layout(date(2027, 3, 20), ORIGIN, pos)


def test_base_too_short_for_weeks() -> None:
    pos = _positions(_days(ORIGIN, datetime(2026, 11, 15)))
    with pytest.raises(ValueError):
        build_layout(
            date(2026, 11, 3),
            ORIGIN,
            pos,
            LayoutOptions(mode=MODE_LEGACY, stochastic_weeks=0),
        )


def _splice(day: date, **kw: object) -> list:
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    return list(build_layout(day, ORIGIN, pos, LayoutOptions(**kw)).stages)  # type: ignore[arg-type]


def test_splice_layout_mid_month() -> None:
    """D = Nov 3: phase 1 = week Nov 10-16 + bridge Nov 17 - Dec 1."""
    pos = _positions(_days(ORIGIN, datetime(2027, 4, 1)))
    lay = build_layout(date(2026, 11, 3), ORIGIN, pos)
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
    lay = build_layout(day, ORIGIN, pos)
    br = lay.stages[8]
    assert br.kind == KIND_BRIDGE and br.phase == 1
    assert (br.end - br.start).days == bridge_days
    assert br.end == next_month_start(br.start)
    assert lay.stages[9].kind == KIND_MONTH and lay.stages[9].phase == 2


def test_splice_leap_february() -> None:
    origin = datetime(2028, 1, 1)
    pos = _positions(_days(origin, datetime(2028, 6, 1)))
    lay = build_layout(date(2028, 2, 15), origin, pos)  # D+14 = Feb 29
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
        build_layout(date(2026, 11, 3), ORIGIN, pos)
