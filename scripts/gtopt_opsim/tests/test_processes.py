# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Truth processes: profiles, shocks, AR(1) errors."""

from __future__ import annotations

import math

import numpy as np
import pytest

from gtopt_opsim.config import ProfileSpec
from gtopt_opsim.processes import Profile, TruthSeries, interpolate, stream_rng


def test_interpolate() -> None:
    times, vals = [0.0, 10.0, 20.0], [0.0, 10.0, 0.0]
    assert interpolate(times, vals, -5.0) == 0.0
    assert interpolate(times, vals, 5.0) == pytest.approx(5.0)
    assert interpolate(times, vals, 15.0) == pytest.approx(5.0)
    assert interpolate(times, vals, 25.0) == 0.0
    assert interpolate(times, vals, 5.0, "hold") == 0.0
    assert interpolate(times, vals, 10.0, "hold") == 10.0
    with pytest.raises(ValueError, match="empty"):
        interpolate([], [], 1.0)


def test_profiles() -> None:
    assert Profile(ProfileSpec(kind="constant", value=7.0)).forecast(99.0) == 7.0
    pts = Profile(ProfileSpec(kind="points", points=[[0, 0], [100, 50]]))
    assert pts.forecast(50.0) == pytest.approx(25.0)
    solar = ProfileSpec(kind="solar", peak=100.0, sunrise_h=6.0, sunset_h=18.0)
    # start_s = 06:00, so t = 6 h is noon.
    p = Profile(solar, start_s=6 * 3600.0)
    assert p.forecast(0.0) == 0.0
    assert p.forecast(6 * 3600.0) == pytest.approx(100.0)
    assert p.forecast(13 * 3600.0) == 0.0
    assert p.hour_of_day(20 * 3600.0) == pytest.approx(2.0)
    daily = Profile(ProfileSpec(kind="daily", base=100.0, peak=20.0, peak_h=20.0))
    assert daily.forecast(20 * 3600.0) == pytest.approx(120.0)
    assert daily.forecast(8 * 3600.0) == pytest.approx(80.0)


def test_shock_edges() -> None:
    p = Profile(ProfileSpec(value=100.0, shocks=[[1000.0, 2000.0, 0.5]]))
    assert p.shock(999.0) == 1.0
    assert p.shock(1030.0) == pytest.approx(0.75)  # half way down the 60-s edge
    assert p.shock(1500.0) == pytest.approx(0.5)
    assert p.shock(1970.0) == pytest.approx(0.75)
    assert p.shock(2000.0) == 1.0
    short = Profile(ProfileSpec(shocks=[[0.0, 20.0, 0.0]]))
    assert short.shock(10.0) == pytest.approx(0.0)  # edge = half the length


def test_stream_rng_is_keyed() -> None:
    a = stream_rng(3, "x").standard_normal(4)
    b = stream_rng(3, "x").standard_normal(4)
    c = stream_rng(3, "y").standard_normal(4)
    d = stream_rng(4, "x").standard_normal(4)
    assert np.array_equal(a, b)
    assert not np.array_equal(a, c)
    assert not np.array_equal(a, d)


def test_truth_series_ar1_statistics() -> None:
    spec = ProfileSpec(value=100.0, error={"sigma_mw": 5.0, "phi_per_min": 0.9})
    ts = TruthSeries("load", Profile(spec), seed=11)
    vals = np.array([ts.advance(60.0 * k) for k in range(20000)])
    err = vals - 100.0
    assert abs(float(np.mean(err))) < 0.5
    assert float(np.std(err)) == pytest.approx(5.0, rel=0.08)
    lag1 = float(np.corrcoef(err[:-1], err[1:])[0, 1])
    assert lag1 == pytest.approx(0.9, abs=0.02)
    # Same seed and name -> identical path.
    again = TruthSeries("load", Profile(spec), seed=11)
    assert again.advance(0.0) == vals[0]
    assert again.advance(60.0) == vals[1]


def test_truth_series_time_scaling_and_floor() -> None:
    # A 4-s step keeps the per-minute correlation: phi^(4/60).
    spec = ProfileSpec(value=0.0, error={"sigma_mw": 1.0, "phi_per_min": 0.5})
    ts = TruthSeries("x", Profile(spec), seed=1)
    vals = [ts.advance(4.0 * k) for k in range(100)]
    assert min(vals) >= 0.0  # floored at zero
    assert ts.advance(400.0) >= 0.0
    ts.advance(400.0)  # same time: no new draw
    with pytest.raises(ValueError, match="backwards"):
        ts.advance(10.0)


def test_truth_series_relative_sigma_and_offset() -> None:
    spec = ProfileSpec(value=200.0, error={"sigma_rel": 0.0})
    ts = TruthSeries("x", Profile(spec), seed=1)
    ts.offset = 15.0
    assert ts.advance(0.0) == pytest.approx(215.0)
    noisy = TruthSeries(
        "x", Profile(ProfileSpec(value=200.0, error={"sigma_rel": 0.1})), seed=2
    )
    vals = np.array([noisy.advance(600.0 * k) for k in range(3000)])
    assert float(np.std(vals)) == pytest.approx(20.0, rel=0.1)
    assert not math.isnan(float(np.mean(vals)))


def test_example_match_case_follows_the_case() -> None:
    from gtopt_opsim.config import scenario_from_dict
    from gtopt_opsim.examples import CASE_LOADS, example_scenario, hourly_points

    sc = scenario_from_dict(example_scenario(match_case=True))
    prof = Profile(sc.profiles["load_d2"], sc.options.start_s)
    # Start 06:30: hour 6 until t = 1800 s, then hour 7.
    assert prof.forecast(0.0) == pytest.approx(CASE_LOADS["d2"][6])
    assert prof.forecast(1700.0) == pytest.approx(CASE_LOADS["d2"][6])
    assert prof.forecast(1900.0) == pytest.approx(CASE_LOADS["d2"][7])
    assert hourly_points((1.0,) * 24, 3600.0 * 23.5, 3600.0)[-1][1] == 1.0
    plain = example_scenario()
    assert plain["profiles"]["load_d2"]["kind"] == "daily"
