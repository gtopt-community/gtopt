# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Gas_MaxOpDay caps on the PLEXOS gas day (06:00 -> 06:00), Day0 kept."""

from __future__ import annotations

import pytest

from plexos2gtopt.entities import UserConstraintSpec
from plexos2gtopt.main import make_parser
from plexos2gtopt.parsers import (
    _consolidate_gas_maxopday_groups,
    _gas_day_windows,
    gas_maxopday_last_day,
    gas_maxopday_window,
)

_H = 72.0  # 3-day synthetic horizon


def _spec(day: int, daily_cap: float, active: bool | None = None) -> UserConstraintSpec:
    # extract_user_constraints writes the per-block rate cap * 1000 / horizon
    return UserConstraintSpec(
        name=f"Gas_MaxOpDay{day}_Grp",
        expression=f'0.5 * generator("G").generation <= {daily_cap / _H}',
        active=active,
    )


def test_hourly_windows() -> None:
    win = _gas_day_windows((), _H, 6)
    assert win[0] == [1, 2, 3, 4, 5, 6]
    assert win[1] == list(range(7, 31))
    assert win[3] == list(range(55, 73))  # last, partial (18 h)
    assert sorted(win) == [0, 1, 2, 3]


def test_block_layout_windows() -> None:
    layout = ((1, 2, 3), (4, 5, 6), (7, 8), (9,), ())
    assert _gas_day_windows(layout, 9.0, 6) == {0: [1, 2], 1: [3, 4]}


def test_gas_day_emits_one_row_per_day_with_day0() -> None:
    specs = [
        _spec(0, 60.0),
        _spec(1, 240.0),
        _spec(2, 230.0),
        _spec(3, 220.0),
        _spec(9, 1.0),  # beyond the horizon: no blocks, skipped
        _spec(5, 0.0, active=False),  # inactive stub passes through
        UserConstraintSpec(name="Other", expression="1 <= 2"),
    ]
    out = _consolidate_gas_maxopday_groups(
        specs, block_layout=(), horizon_hours=_H, soft_penalty=0.0, window="gas-day"
    )
    by = {s.name: s for s in out}
    assert set(by) == {
        "Gas_MaxOpDay0_Grp",
        "Gas_MaxOpDay1_Grp",
        "Gas_MaxOpDay2_Grp",
        "Gas_MaxOpDay3_Grp",
        "Gas_MaxOpDay5_Grp",
        "Other",
    }
    d0 = by["Gas_MaxOpDay0_Grp"]
    assert d0.daily_sum and d0.constraint_type == "energy"
    assert d0.expression.endswith("<= 60, for(block in {1, 2, 3, 4, 5, 6})")
    d1 = by["Gas_MaxOpDay1_Grp"]
    assert "<= 240, for(block in {7, 8," in d1.expression
    assert d1.expression.endswith("29, 30})")
    assert d1.directive is not None and d1.directive.scope == "gas_maxopday:Grp"
    assert not d1.rhs_profile


def test_calendar_mode_keeps_the_former_mapping() -> None:
    specs = [_spec(0, 60.0), _spec(1, 240.0), _spec(2, 230.0), _spec(3, 220.0)]
    out = _consolidate_gas_maxopday_groups(
        specs, block_layout=(), horizon_hours=_H, soft_penalty=0.0
    )
    (one,) = out
    assert one.name == "Gas_MaxOpDay_Grp"
    assert one.rhs_profile[0] == pytest.approx(240.0)


def test_option(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv("GTOPT_GAS_MAXOPDAY_WINDOW", raising=False)
    assert gas_maxopday_window() == "gas-day"
    monkeypatch.setenv("GTOPT_GAS_MAXOPDAY_WINDOW", "calendar")
    assert gas_maxopday_window() == "calendar"
    monkeypatch.setenv("GTOPT_GAS_MAXOPDAY_WINDOW", "bad")
    with pytest.raises(ValueError, match="gas-maxopday-window"):
        gas_maxopday_window()
    args = make_parser().parse_args(["-i", "x", "--gas-maxopday-window", "calendar"])
    assert args.gas_maxopday_window == "calendar"


def test_last_partial_gas_day_prorated(monkeypatch: pytest.MonkeyPatch) -> None:
    specs = [_spec(0, 60.0), _spec(1, 240.0), _spec(2, 230.0), _spec(3, 220.0)]
    kw = {"block_layout": (), "horizon_hours": _H, "soft_penalty": 0.0}
    out = _consolidate_gas_maxopday_groups(specs, window="gas-day", **kw)  # type: ignore[arg-type]
    by = {s.name: s for s in out}
    # Day3 covers 18 h (55..72): 220 * 18 / 24 = 165; Day0 keeps its own cap
    assert "<= 165, for(block in {55," in by["Gas_MaxOpDay3_Grp"].expression
    assert "18 h of 24, cap prorated" in by["Gas_MaxOpDay3_Grp"].description
    assert "<= 60, for" in by["Gas_MaxOpDay0_Grp"].expression
    assert "<= 230, for" in by["Gas_MaxOpDay2_Grp"].expression
    full = _consolidate_gas_maxopday_groups(
        specs,
        window="gas-day",
        last_day="full",
        **kw,  # type: ignore[arg-type]
    )
    assert "<= 220, for" in {s.name: s for s in full}["Gas_MaxOpDay3_Grp"].expression
    # block layout: covered hours = hours of the window's blocks
    layout = tuple((h,) for h in range(1, 61)) + ((61, 62, 63, 64, 65, 66),)
    out = _consolidate_gas_maxopday_groups(
        specs,
        window="gas-day",
        block_layout=layout,
        horizon_hours=_H,
        soft_penalty=0.0,
    )
    d3 = {s.name: s for s in out}["Gas_MaxOpDay3_Grp"]
    assert "<= 110, for" in d3.expression  # 12 h of 24
    monkeypatch.setenv("GTOPT_GAS_MAXOPDAY_LAST_DAY", "full")
    assert gas_maxopday_last_day() == "full"
    monkeypatch.setenv("GTOPT_GAS_MAXOPDAY_LAST_DAY", "bad")
    with pytest.raises(ValueError, match="gas-maxopday-last-day"):
        gas_maxopday_last_day()
    assert make_parser().parse_args(["-i", "x"]).gas_maxopday_last_day == "prorate"
