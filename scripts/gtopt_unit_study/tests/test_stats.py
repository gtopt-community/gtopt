# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit statistics on the tiny synthetic case (hand-checked numbers)."""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.derive_case import UnitSpec, derive_case
from gtopt_unit_study.stats import (
    UnitStatsError,
    block_calendar,
    compute_unit_stats,
    resolve_unit,
    weighted_quantile,
)

from .conftest import planning, write_run


def _mean(df: pd.DataFrame, col: str, stat: str = "mean") -> float:
    return float(df.loc[df["statistic"] == stat, col].iloc[0])


@pytest.fixture
def solar_run(base_case: Path, tmp_path: Path) -> tuple[Path, Path]:
    info = derive_case(
        base_case, UnitSpec(kind="solar", bus="b2", capacity=100), tmp_path / "d"
    )
    plan = json.loads(info.json_path.read_text(encoding="utf-8"))
    out = write_run(tmp_path / "run", plan, {1: [50.0] * 4, 3: [0.0, 40.0, 20.0, 80.0]})
    return info.json_path, out


def test_solar_totals(solar_run: tuple[Path, Path]) -> None:
    case_json, out = solar_run
    st = compute_unit_stats(GtoptCase.load(case_json), out, "NEW_SOLAR_b2_100MW")
    tot = st.total
    per = tot[tot["statistic"] == "scenario"].set_index("scenario")
    assert per.loc[1, "energy"] == pytest.approx(1880.0)
    assert per.loc[1, "revenue"] == pytest.approx(56800.0)
    assert per.loc[1, "revenue_disc"] == pytest.approx(52240.0)
    assert per.loc[2, "revenue"] == pytest.approx(96400.0)
    assert per.loc[1, "capture_price"] == pytest.approx(56800.0 / 1880.0)
    assert per.loc[1, "bus_avg_lmp"] == pytest.approx(37.5)
    assert per.loc[1, "hydrology"] == 7
    assert _mean(tot, "revenue") == pytest.approx(76600.0)
    assert _mean(tot, "capacity_factor") == pytest.approx(1880.0 / 4800.0)
    assert _mean(tot, "curtailment_gwh") == pytest.approx(0.14)
    assert _mean(tot, "revenue", "P10") == pytest.approx(56800.0)
    assert _mean(tot, "revenue", "P50") == pytest.approx(76600.0)
    assert _mean(tot, "revenue", "P90") == pytest.approx(96400.0)
    assert _mean(tot, "margin") == pytest.approx(76600.0)
    # calendar: december of year 1, january of year 2 (month wrap)
    years = st.by_year[st.by_year["statistic"] == "mean"]["year"].tolist()
    assert years == [1, 2]
    ym = st.by_year_month[st.by_year_month["statistic"] == "mean"]
    assert ym[["year", "month"]].values.tolist() == [[1, 12], [2, 1]]
    blk = st.by_block[st.by_block["statistic"] == "mean"]
    assert blk["block_in_stage"].tolist() == [1, 2]
    assert "Generator/generation_rc (sum x duration, mean)" in st.duals


def test_solar_by_month_and_year(solar_run: tuple[Path, Path]) -> None:
    case_json, out = solar_run
    st = compute_unit_stats(GtoptCase.load(case_json), out, "NEW_SOLAR_b2_100MW")
    by = st.by_year[st.by_year["statistic"] == "scenario"]
    y1 = by[(by["scenario"] == 1) & (by["year"] == 1)].iloc[0]
    assert y1["revenue"] == pytest.approx(11200.0)
    assert y1["energy"] == pytest.approx(560.0)


def test_bess(base_case: Path, tmp_path: Path) -> None:
    info = derive_case(
        base_case,
        UnitSpec(kind="bess", bus=2, capacity=10, energy=40, name="bat"),
        tmp_path / "d",
    )
    plan = json.loads(info.json_path.read_text(encoding="utf-8"))
    # what gtopt writes in planning.json: the battery expanded
    plan["system"]["generator_array"].append(
        {"uid": 10, "name": "bat_gen", "bus": 2, "capacity": 10}
    )
    plan["system"]["demand_array"].append({"uid": 11, "name": "bat_dem", "bus": 2})
    out = write_run(
        tmp_path / "run",
        plan,
        {1: [50.0] * 4, 10: [0.0, 0.0, 10.0, 0.0]},
        load={11: [0.0, 10.0, 0.0, 0.0]},
    )
    st = compute_unit_stats(GtoptCase.load(info.json_path), out, "bat")
    assert st.unit.is_storage and st.unit.energy == 40
    per = st.total[st.total["statistic"] == "scenario"].set_index("scenario")
    # discharge 100 MWh at 60, charge 140 MWh at 20
    assert per.loc[1, "revenue"] == pytest.approx(100 * 60 - 140 * 20)
    assert per.loc[1, "charge_price"] == pytest.approx(20.0)
    assert per.loc[1, "spread"] == pytest.approx(40.0)
    assert per.loc[1, "cycles"] == pytest.approx(2.5)
    assert per.loc[1, "roundtrip"] == pytest.approx(100 / 140)


def test_resolve_unit_errors() -> None:
    plan = planning()
    with pytest.raises(UnitStatsError):
        resolve_unit(plan, "ghost")
    plan["system"]["battery_array"] = [{"uid": 9, "name": "b", "bus": 2}]
    with pytest.raises(UnitStatsError):
        resolve_unit(plan, "b")
    plan["system"]["generator_array"].append({"uid": 5, "name": "x", "bus": 99})
    with pytest.raises(UnitStatsError):
        resolve_unit(plan, "x")
    u = resolve_unit(plan, "coal")
    assert u.bus_uid == 1 and u.gcost == 30.0 and not u.is_storage


def test_missing_prices(base_case: Path, tmp_path: Path) -> None:
    out = write_run(tmp_path / "run", planning(), {1: [1.0] * 4})
    (out / "Bus" / "balance_dual.csv").unlink()
    with pytest.raises(UnitStatsError):
        compute_unit_stats(GtoptCase.load(base_case), out, "coal")


def test_stats_without_run_planning(base_case: Path, tmp_path: Path) -> None:
    out = write_run(tmp_path / "run", planning(), {1: [10.0] * 4})
    (out / "planning.json").unlink()
    st = compute_unit_stats(GtoptCase.load(base_case), out, "coal")
    assert _mean(st.total, "opcost") == pytest.approx(30.0 * 10.0 * 48.0)


def test_block_calendar_from_hour_map(tmp_path: Path) -> None:
    plan = planning()
    plan["simulation"]["block_hour_map"] = "BlockHourMap/map"
    (tmp_path / "BlockHourMap").mkdir()
    pd.DataFrame(
        {
            "year": [2030, 2030, 2031, 2031, 2031, 2031],
            "month": [12, 12, 1, 1, 1, 2],
            "block": [1, 2, 2, 3, 4, 4],
        }
    ).to_parquet(tmp_path / "BlockHourMap" / "map.parquet")
    years, months = block_calendar(GtoptCase(plan, tmp_path))
    assert years.tolist() == [2030, 2030, 2031, 2031]
    assert months.tolist()[0] == 12 and months.tolist()[2] == 1
    # unknown months fall back to month 0, year 1
    plan2 = planning()
    for st in plan2["simulation"]["stage_array"]:
        st["month"] = "smarch"
    years, months = block_calendar(GtoptCase(plan2, tmp_path))
    assert years.tolist() == [1, 1, 1, 1] and months.tolist() == [0, 0, 0, 0]


def test_weighted_quantile() -> None:
    v = np.array([3.0, 1.0, 2.0])
    w = np.ones(3)
    assert weighted_quantile(v, w, 0.5) == pytest.approx(2.0)
    assert np.isnan(weighted_quantile(np.array([np.nan]), np.ones(1), 0.5))
    assert weighted_quantile(v, np.zeros(3), 0.5) == pytest.approx(2.0)
