# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the BESS siting metrics (arbitrage LP, spreads, score)."""

from __future__ import annotations

import types

import numpy as np
import pandas as pd
import pytest

from gtopt_marginal_units import _bess_metrics as bm
from gtopt_marginal_units._bess_prices import DailyPrices
from gtopt_marginal_units.tests.bess_fixtures import DUCK, FLAT, PEAK


def _dp(
    rows: list[np.ndarray], scen: list[str] | None = None, months=None
) -> DailyPrices:
    """One bus per entry of ``rows`` (each (n_day, 24))."""
    prices = np.stack(rows)
    n_day = prices.shape[1]
    days = pd.DataFrame(
        {
            "scenario": scen or ["1"] * n_day,
            "day": [f"d{i}" for i in range(n_day)],
            "stage": 0,
            "month": months if months is not None else [1] * n_day,
            "count": 1.0,
            "prob": 1.0,
        }
    )
    days["weight"] = 1.0
    buses = pd.DataFrame(
        {
            "bus": [f"b{i}" for i in range(len(rows))],
            "name": [f"b{i}" for i in range(len(rows))],
            "uid": pd.array(range(1, len(rows) + 1), dtype="Int64"),
            "kv": [220.0] * len(rows),
        }
    )
    return DailyPrices("t", buses, days, prices)


# ---------------------------------------------------------------- arbitrage LP


def test_flat_price_has_no_arbitrage():
    assert bm.arbitrage_values(FLAT[None], 1.0, 4.0, 0.9)[0] == pytest.approx(
        0.0, abs=1e-7
    )


def test_peak_profile_lossless_closed_form():
    # charge 4 h at 30, discharge 4 h at 90 -> 4 * 60
    assert bm.arbitrage_values(PEAK[None], 1.0, 4.0, 1.0)[0] == pytest.approx(240.0)


def test_peak_profile_with_losses_closed_form():
    # eta = 0.9 each way: store E = 4 MWh needs 4 / 0.9 MWh at 30,
    # and delivers 0.9 * 4 MWh at 90
    val = bm.arbitrage_values(PEAK[None], 1.0, 4.0, 0.81)[0]
    assert val == pytest.approx(0.9 * 4 * 90 - 4 / 0.9 * 30, rel=1e-7)


def test_duck_two_hours_lossless():
    # two zero-price hours, discharge at the two highest (120, 110)
    assert bm.arbitrage_values(DUCK[None], 1.0, 2.0, 1.0)[0] == pytest.approx(230.0)


def test_power_scales_value():
    one = bm.arbitrage_values(DUCK[None], 1.0, 2.0, 0.9)[0]
    ten = bm.arbitrage_values(DUCK[None], 10.0, 2.0, 0.9)[0]
    assert ten == pytest.approx(10 * one)


def test_chronology_starts_empty():
    # expensive first, cheap later: nothing to sell before buying
    prof = np.array([100.0] * 12 + [0.0] * 12)
    assert bm.arbitrage_values(prof[None], 1.0, 4.0, 1.0)[0] == pytest.approx(
        0.0, abs=1e-7
    )


def test_cycle_limit_two_cycles_doubles_on_two_peaks():
    prof = np.array([0.0] * 4 + [100.0] * 4 + [0.0] * 4 + [100.0] * 4 + [50.0] * 8)
    one = bm.arbitrage_values(prof[None], 1.0, 4.0, 1.0, cycles=1.0)[0]
    two = bm.arbitrage_values(prof[None], 1.0, 4.0, 1.0, cycles=2.0)[0]
    assert one == pytest.approx(400.0)
    assert two == pytest.approx(800.0)


def test_value_bounded_by_topk_spread():
    rng = np.random.default_rng(3)
    prof = rng.uniform(0, 100, size=(20, 24))
    vals = bm.arbitrage_values(prof, 1.0, 4.0, 1.0)
    assert np.all(vals <= 4 * bm.topk_spread(prof, 4) + 1e-3)  # prices rounded to 1e-4
    assert np.all(vals >= -1e-7)


def test_batches_parallel_and_nan_rows_match_serial():
    rng = np.random.default_rng(7)
    prof = rng.uniform(0, 100, size=(2, 9, 24))
    prof[1, 3, 5] = np.nan
    serial = bm.arbitrage_values(prof, 1.0, 2.0, 0.85)
    parallel = bm.arbitrage_values(prof, 1.0, 2.0, 0.85, batch=4, jobs=2)
    assert serial.shape == (2, 9)
    assert np.isnan(serial[1, 3]) and np.isnan(parallel[1, 3])
    np.testing.assert_allclose(serial, parallel, rtol=1e-7, equal_nan=True)


def test_all_nan_returns_nan():
    out = bm.arbitrage_values(np.full((3, 24), np.nan), 1.0, 2.0, 0.9)
    assert np.isnan(out).all()


def test_duplicate_profiles_solved_once(monkeypatch):
    seen = []
    real = bm._solve_batch

    def spy(prices, *args):
        seen.append(prices.shape[0])
        return real(prices, *args)

    monkeypatch.setattr(bm, "_solve_batch", spy)
    bm.arbitrage_values(np.tile(DUCK, (50, 1)), 1.0, 2.0, 0.9)
    assert seen == [1]


def test_solver_failure_raises(monkeypatch):
    monkeypatch.setattr(
        bm, "linprog", lambda *a, **k: types.SimpleNamespace(status=2, message="boom")
    )
    with pytest.raises(RuntimeError, match="boom"):
        bm.arbitrage_values(DUCK[None], 1.0, 2.0, 0.9)


@pytest.mark.parametrize(
    "kwargs",
    [
        {"rte": 0.0},
        {"rte": 1.2},
        {"power_mw": 0.0},
        {"cycles": -1.0},
        {"durations_h": ()},
    ],
)
def test_bess_spec_validation(kwargs):
    with pytest.raises(ValueError):
        bm.BessSpec(**kwargs)


# ---------------------------------------------------------------- helpers


def test_parse_hours_forms():
    assert bm.parse_hours("10-16") == tuple(range(10, 17))
    assert bm.parse_hours("22-1") == (22, 23, 0, 1)
    assert bm.parse_hours("1, 3,3,") == (1, 3)
    for bad in ("", "25", "-1"):
        with pytest.raises(ValueError):
            bm.parse_hours(bad)


def test_weighted_quantile():
    v = np.array([1.0, 2.0, 3.0, np.nan])
    w = np.array([1.0, 1.0, 1.0, 5.0])
    assert bm.weighted_quantile(v, w, 0.5) == pytest.approx(2.0)
    assert bm.weighted_quantile(
        v, np.array([0.0, 0.0, 10.0, 1.0]), 0.5
    ) == pytest.approx(3.0)
    assert np.isnan(bm.weighted_quantile(np.array([np.nan]), np.ones(1), 0.5))
    assert np.isnan(bm._wmean(np.array([np.nan]), np.ones(1)))


def test_topk_spread():
    assert bm.topk_spread(PEAK, 2) == pytest.approx(60.0)
    assert bm.topk_spread(DUCK, 4) == pytest.approx((120 + 110 + 90 + 80) / 4)


# ---------------------------------------------------------------- per bus


def test_compute_metrics_shapes_and_values():
    dp = _dp([np.tile(FLAT, (3, 1)), np.tile(DUCK, (3, 1)), np.tile(PEAK, (3, 1))])
    res = bm.compute_metrics(dp, bm.BessSpec(rte=1.0))
    m = res.metrics.set_index("bus")
    assert m.loc["b0", "arb_4h_usd_mw_yr"] == pytest.approx(0.0, abs=1e-5)
    assert m.loc["b2", "arb_4h_usd_mw_yr"] == pytest.approx(240.0 * 365)
    assert m.loc["b1", "zero_price_share"] == pytest.approx(7 / 24)
    assert m.loc["b1", "solar_depression"] > 0.5
    assert m.loc["b0", "spread_maxmin"] == pytest.approx(0.0)
    assert m.loc["b2", "arb_4h_p50_usd_mw_day"] == pytest.approx(240.0)
    assert "duration_gain" in m.columns
    assert "seasonality_4h" not in m.columns  # one month only
    assert "arb_4h_dry_usd_mw_yr" not in m.columns  # one scenario only
    # system = median bus = the duck curve
    assert set(res.profiles["bus"]) == {"b0", "b1", "b2", "__system__"}
    assert len(res.monthly) == 3 * 2
    assert res.daily["arb_4h"].shape == (3, 3)


def test_compute_metrics_hydrology_and_seasonality():
    base = np.tile(DUCK, (6, 1))
    scen = ["1", "1", "2", "2", "3", "3"]
    scale = np.array([1, 1, 2, 2, 3, 3], dtype=float)[:, None]
    dp = _dp([base * scale, base * scale * 1.1], scen=scen, months=[1, 2, 1, 2, 1, 2])
    res = bm.compute_metrics(dp, bm.BessSpec(durations_h=(4.0,)))
    m = res.metrics
    assert (m["arb_4h_dry_usd_mw_yr"] > m["arb_4h_wet_usd_mw_yr"]).all()
    assert "seasonality_4h" in m.columns and "duration_gain" not in m.columns
    hyd = bm.hydrology_ranking(dp)
    assert list(hyd["scenario"]) == ["1", "2", "3"]


def test_night_day_ratio_nan_when_solar_nonpositive():
    neg = np.full((1, 24), 10.0)
    neg[0, 10:17] = -5.0
    res = bm.compute_metrics(_dp([neg]), bm.BessSpec(durations_h=(2.0,)))
    row = res.metrics.iloc[0]
    assert np.isnan(row["night_day_ratio"])
    assert row["negative_price_share"] == pytest.approx(7 / 24)


# ---------------------------------------------------------------- score


def test_composite_score_directions_and_neutral():
    t = pd.DataFrame(
        {"bus": list("abc"), "good": [1.0, 2.0, 3.0], "bad": [3.0, 2.0, 1.0]}
    )
    s = bm.composite_score(t, {"good": 1.0, "bad": -1.0, "missing": 1.0})
    assert s.idxmax() == 2 and s.idxmin() == 0
    t2 = t.assign(good=[np.nan, 1.0, 2.0])
    s2 = bm.composite_score(t2, {"good": 1.0})
    assert s2.iloc[0] == pytest.approx(0.5)
    with pytest.raises(ValueError):
        bm.composite_score(t, {"good": 0.0})


def test_sensitivity_and_top_per_metric():
    t = pd.DataFrame(
        {
            "bus": [f"b{i}" for i in range(12)],
            "arb_4h_usd_mw_yr": np.arange(12.0),
            "bess_mw_nearby": np.arange(12.0)[::-1],
        }
    )
    sens = bm.sensitivity(t, bm.DEFAULT_WEIGHTS, bm.SENSITIVITY_SETS, top=3)
    assert sens.iloc[0]["bus"] == "b11"
    assert {"times_in_top", "best_rank", "worst_rank"} <= set(sens.columns)
    top = bm.top_per_metric(t, ["arb_4h_usd_mw_yr", "bess_mw_nearby", "nope"], top=2)
    first = top[top["metric"] == "arb_4h_usd_mw_yr"].iloc[0]
    assert first["bus"] == "b11"
    # lower is better for a negatively weighted metric
    assert top[top["metric"] == "bess_mw_nearby"].iloc[0]["value"] == pytest.approx(0.0)
