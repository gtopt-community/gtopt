# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Working day / holiday types from the hourly demand and the calendar."""

from __future__ import annotations

from datetime import date, timedelta
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_daily.calendar import DAY_HOLIDAY as H
from gtopt_daily.calendar import DAY_WORKDAY as W
from gtopt_daily.day_types import (
    block_demand,
    classify_days,
    cluster_days,
    day_profiles,
)

WED = date(2026, 11, 11)
DATES = [WED + timedelta(days=k) for k in range(7)]  # Wed .. Tue
CAL = [W, W, W, H, H, W, W]
HOURS = np.arange(24)
WORK = 1000.0 + 300.0 * np.exp(-(((HOURS - 12) / 4.0) ** 2))  # day peak
REST = 850.0 + 150.0 * np.exp(-(((HOURS - 20) / 3.0) ** 2))  # evening peak


def _week(kinds: list[str], noise: float = 0.0) -> np.ndarray:
    rng = np.random.default_rng(7)
    rows = [WORK if k == W else REST for k in kinds]
    return np.array(rows) * (1.0 + noise * rng.standard_normal((len(kinds), 24)))


def test_clear_week_agrees_with_calendar() -> None:
    dt = classify_days(DATES, _week(CAL, 0.01), {})
    assert dt.method == "demand" and dt.types == CAL
    assert not dt.disagreements and dt.gap is not None and dt.gap > 0.1
    rows = dt.to_json()["days"]
    assert rows[3] == {"date": "2026-11-14", "type": H, "calendar": H}
    assert dt.of()[WED] == W


def test_weekday_holiday_from_demand() -> None:
    """Thursday with weekend-like demand, missing from the holiday list."""
    kinds = [W, H, W, H, H, W, W]
    dt = classify_days(DATES, _week(kinds), {})
    assert dt.types == kinds and dt.types.count(W) == 4
    (row,) = dt.disagreements
    assert row["date"] == "2026-11-12" and row["weekday"] == "Thu"
    assert (row["demand"], row["calendar"], row["holiday"]) == (H, W, "")
    assert row["dist_holiday"] < row["dist_workday"]
    assert row["energy_mwh"] == pytest.approx(float(REST.sum()))


def test_saturday_like_a_weekday() -> None:
    kinds = [W, W, W, W, H, W, W]
    hol = {date(2026, 11, 14): "x"}
    dt = classify_days(DATES, _week(kinds), hol)
    assert dt.types == kinds and dt.types.count(H) == 1
    assert dt.disagreements[0]["weekday"] == "Sat"
    assert dt.disagreements[0]["holiday"] == "x"


def test_fallbacks_to_calendar() -> None:
    flat = np.tile(WORK, (7, 1))
    dt = classify_days(DATES, flat, {})
    assert dt.method == "calendar" and dt.types == CAL
    assert "same energy" in dt.reason
    small = flat * (1.0 + 0.005 * np.arange(7))[:, None]  # 0.5 % steps
    dt = classify_days(DATES, small, {})
    assert dt.method == "calendar" and "no weekly pattern" in dt.reason
    dt = classify_days(DATES, None, {})
    assert "no hourly demand" in dt.reason
    dt = classify_days(DATES, _week(CAL), {}, mode="calendar")
    assert dt.method == "calendar" and dt.reason == "--day-types calendar"
    assert classify_days(DATES, _week(CAL), {date(2026, 11, 16): "h"}, "calendar")
    with pytest.raises(ValueError, match="day types"):
        classify_days(DATES, None, {}, mode="x")


def test_cluster_edge_cases() -> None:
    assert cluster_days(np.ones((1, 24)))[0] is None
    assert cluster_days(np.ones((3, 12)))[0] is None
    assert "no positive" in cluster_days(np.zeros((3, 24)))[1]
    # one day barely above the others: two clusters, no real gap
    x = np.tile(WORK, (7, 1))
    x[0] *= 1.0001
    res, why = cluster_days(x)
    assert res is None and "no weekly pattern" in why


def test_deterministic() -> None:
    x = _week(CAL, 0.02)
    a, b = cluster_days(x)[0], cluster_days(x.copy())[0]
    assert a is not None and b is not None
    assert a.types == b.types and a.dist == b.dist


def test_block_demand(tmp_path: Path) -> None:
    (tmp_path / "Demand").mkdir()
    pd.DataFrame(
        {
            "scenario": [1, 2, 1, 2],
            "stage": 1,
            "block": [1, 1, 2, 2],
            "uid": 1,
            "value": [10.0, 20.0, 30.0, 30.0],
        }
    ).to_parquet(tmp_path / "Demand" / "lmax.parquet", index=False)
    system = {
        "demand_array": [
            {"uid": 1, "name": "a", "lmax": "lmax"},
            {"uid": 2, "name": "b", "lmax": 5.0},
        ]
    }
    assert block_demand(tmp_path, system, [1, 2]) == {1: 20.0, 2: 35.0}
    twice = {"demand_array": [*system["demand_array"], system["demand_array"][0]]}
    assert block_demand(tmp_path, twice, [1, 2]) == {1: 35.0, 2: 65.0}
    assert block_demand(tmp_path, system, [1, 3]) is None
    assert block_demand(tmp_path, {}, [1]) is None
    assert block_demand(tmp_path, {"demand_array": [{"lmax": [[1.0]]}]}, [1]) is None
    missing = {"demand_array": [{"uid": 1, "lmax": "nope"}]}
    assert block_demand(tmp_path, missing, [1]) is None
    assert day_profiles([1] * 24, {1: 2.0}).shape == (1, 24)  # type: ignore[union-attr]
    assert day_profiles([1] * 5, {1: 2.0}) is None
    assert day_profiles([1] * 24, None) is None
