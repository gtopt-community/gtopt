# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the BESS screen price loaders (gtopt output, hourly)."""

from __future__ import annotations

import json
import logging

import numpy as np
import pandas as pd
import pytest

from gtopt_marginal_units import _bess_prices as bp
from gtopt_marginal_units.tests.bess_fixtures import (
    DUCK,
    FLAT,
    bus_prices,
    hourly_table,
    planning,
    write_output,
)


def test_chronological_gtopt_output(tmp_path):
    out = write_output(tmp_path / "o", planning(2), bus_prices(2))
    dp = bp.from_gtopt_output(out)
    assert dp.source == "o"
    assert list(dp.buses["bus"]) == ["Alfa220", "Beta110", "Gamma066"]  # int bus out
    assert dp.prices.shape == (3, 2, 24)
    np.testing.assert_allclose(dp.prices[1, 0], DUCK)
    assert list(dp.days["month"]) == [1, 1]
    assert dp.weights.sum() == pytest.approx(2.0)


def test_wide_layout_and_scenarios(tmp_path):
    out = write_output(
        tmp_path / "w",
        planning(1, n_scen=2),
        bus_prices(1),
        n_scen=2,
        scen_scale=[1.0, 2.0],
        layout="wide",
    )
    dp = bp.from_gtopt_output(out, "wide", exclude=None)
    assert len(dp.buses) == 3  # bus 4 has no prices: dropped
    assert list(dp.days["scenario"]) == ["1", "2"]
    assert dp.days["prob"].tolist() == [0.5, 0.5]
    np.testing.assert_allclose(dp.prices[1, 1], 2 * DUCK)


def test_elided_zero_prices_become_zero(tmp_path):
    prices = bus_prices(1)
    out = write_output(tmp_path / "z", planning(1), prices)
    df = pd.read_parquet(out / "Bus" / "balance_dual.parquet")
    df = df[~((df["uid"] == 2) & (df["value"] == 0.0))]  # writer elides zeros
    df.to_parquet(out / "Bus" / "balance_dual.parquet")
    dp = bp.from_gtopt_output(out)
    np.testing.assert_allclose(dp.prices[1, 0], DUCK)


def test_block_hour_map_list_and_file(tmp_path):
    # 2 stages of 3 blocks (night / solar / evening) mapped onto 4 dates
    blocks = [{"uid": k + 1, "duration": 8.0} for k in range(6)]
    stages = [
        {"uid": 1, "first_block": 0, "count_block": 3, "month": "march"},
        {"uid": 2, "first_block": 3, "count_block": 3, "month": 4},
    ]
    bhm = []
    for day, (month, base) in enumerate([(3, 1), (3, 1), (3, 1), (4, 4)]):
        for h in range(1, 25):
            band = 0 if h <= 8 else (1 if h <= 16 else 2)
            bhm.append(
                {"month": month, "day": day + 1, "hour": h, "block": base + band}
            )
    plan = planning(blocks=blocks, stages=stages, block_hour_map=bhm)
    series = {1: np.array([10.0, 0.0, 90.0, 20.0, 5.0, 80.0])}
    out = write_output(tmp_path / "b", plan, series, flows=False)
    dp = bp.from_gtopt_output(out)
    assert dp.prices.shape == (1, 2, 24)
    assert sorted(dp.days["count"]) == [1.0, 3.0]
    day_march = dp.days.index[dp.days["month"] == 3][0]
    np.testing.assert_allclose(dp.prices[0, day_march, :8], 10.0)
    np.testing.assert_allclose(dp.prices[0, day_march, 16:], 90.0)
    # the same map as a parquet file, given in the planning and as override
    pd.DataFrame(bhm).drop(columns=[]).to_parquet(tmp_path / "bhm.parquet")
    plan2 = planning(blocks=blocks, stages=stages, block_hour_map="bhm")
    plan2["options"]["input_directory"] = str(tmp_path)
    out2 = write_output(tmp_path / "b2", plan2, series, flows=False)
    assert bp.from_gtopt_output(out2).prices.shape == (1, 2, 24)
    dp3 = bp.from_gtopt_output(out, hour_map=tmp_path / "bhm.parquet")
    assert dp3.prices.shape == (1, 2, 24)


def test_block_hour_map_missing_or_malformed(tmp_path, caplog):
    plan = planning(1, block_hour_map="nope/missing")
    out = write_output(tmp_path / "m", plan, bus_prices(1), flows=False)
    with caplog.at_level(logging.WARNING):
        dp = bp.from_gtopt_output(out)
    assert dp.prices.shape[1] == 1
    assert "not found" in caplog.text
    pd.DataFrame({"hour": [1], "block": [1]}).to_csv(tmp_path / "bad.csv", index=False)
    assert bp.block_hour_map({}, out, tmp_path / "bad.csv") is None
    assert bp.block_hour_map({"simulation": {"block_hour_map": 3}}, out) is None


def test_non_integer_durations_and_short_stage(tmp_path, caplog):
    blocks = [{"uid": 1, "duration": 0.5}] + [
        {"uid": k + 2, "duration": 1.0} for k in range(24)
    ]
    stages = [
        {"uid": 1, "first_block": 0, "count_block": 1},
        {"uid": 2, "first_block": 1, "count_block": 24, "month": 2},
    ]
    plan = planning(blocks=blocks, stages=stages)
    series = {1: np.concatenate([[5.0], FLAT])}
    out = write_output(tmp_path / "n", plan, series, flows=False)
    with caplog.at_level(logging.WARNING):
        dp = bp.from_gtopt_output(out)
    assert "not a whole number" in caplog.text and "skipped" in caplog.text
    assert dp.prices.shape == (1, 1, 24)
    assert list(dp.days["month"]) == [2]


def test_no_full_day_raises(tmp_path):
    plan = planning(
        blocks=[{"uid": 1, "duration": 3.0}],
        stages=[{"uid": 1, "first_block": 0, "count_block": 1}],
    )
    out = write_output(tmp_path / "s", plan, {1: np.array([1.0])}, flows=False)
    with pytest.raises(ValueError, match="24-hour"):
        bp.from_gtopt_output(out)


def test_missing_inputs(tmp_path):
    with pytest.raises(FileNotFoundError):
        bp.load_planning(tmp_path)
    (tmp_path / "planning.json").write_text(json.dumps(planning(1)))
    with pytest.raises(FileNotFoundError, match="balance_dual"):
        bp.read_bus_prices(tmp_path)


def test_scenario_probabilities():
    assert bp.scenario_probabilities({}) == {1: 1.0}
    zero = {
        "simulation": {
            "scenario_array": [{"uid": 3, "probability_factor": 0}, {"uid": 4}]
        }
    }
    assert bp.scenario_probabilities(zero) == {3: 0.0, 4: 1.0}
    allzero = {
        "simulation": {"scenario_array": [{"uid": 3, "probability_factor": 0}] * 2}
    }
    assert bp.scenario_probabilities(allzero) == {3: 1.0}


def test_hourly_long_with_gaps():
    df = hourly_table(3)
    # one missing hour (interpolated), one day with 6 missing hours (NaN)
    df = df[
        ~(
            (df["bus"].str.startswith("ALFA"))
            & (df["date"] == 20260101)
            & (df["hour"] == 12)
        )
    ]
    df = df[
        ~(
            (df["bus"].str.startswith("BETA"))
            & (df["date"] == 20260102)
            & (df["hour"] < 6)
        )
    ]
    dp = bp.from_hourly_long(df.assign(hour=df["hour"]), "hist")
    assert list(dp.buses["bus"]) == ["ALFA__________220", "BETA__________110"]
    assert dp.buses["kv"].tolist() == [220.0, 110.0]
    assert not np.isnan(dp.prices[0, 0]).any()
    assert np.isnan(dp.prices[1, 1]).all()
    assert list(dp.days["day"]) == ["2026-01-01", "2026-01-02", "2026-01-03"]
    sel = dp.select(np.array([True, False]))
    assert sel.prices.shape == (1, 3, 24)


def test_hourly_long_minimal_columns_and_validation():
    df = pd.DataFrame(
        {"bus": "x", "date": "2026-02-01", "hour": range(24), "price": 1.0}
    )
    dp = bp.from_hourly_long(df, "csv")
    assert dp.buses["name"].tolist() == ["x"] and np.isnan(dp.buses["kv"].iloc[0])
    with pytest.raises(ValueError, match="needs columns"):
        bp.from_hourly_long(df.drop(columns="price"), "bad")


def test_daily_prices_shape_check():
    with pytest.raises(ValueError, match="shape"):
        bp.DailyPrices(
            "x",
            pd.DataFrame({"bus": ["a"]}),
            pd.DataFrame({"weight": [1.0]}),
            np.zeros((1, 2, 24)),
        )
