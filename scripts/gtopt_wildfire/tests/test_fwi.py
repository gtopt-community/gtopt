# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""FWI System equations against the Van Wagner & Pickett (1985) test days."""

import pytest

from gtopt_wildfire import _fwi as f


def test_reference_days_match_published_table() -> None:
    # Van Wagner & Pickett (1985), Equations and FORTRAN program for the
    # Canadian FWI System, test data (April, 46 N): days 1-3.
    days = [
        f.NoonWeather(4, 17.0, 42.0, 25.0, 0.0),
        f.NoonWeather(4, 20.0, 21.0, 25.0, 2.4),
        f.NoonWeather(4, 8.5, 40.0, 17.0, 0.0),
    ]
    want = [
        (87.7, 8.5, 19.0, 10.9, 8.5, 10.1),
        (86.2, 10.4, 23.6, 8.8, 10.4, 9.3),
        (87.0, 11.8, 26.1, 6.5, 11.7, 7.6),
    ]
    for got, ref in zip(f.fwi_series(days, 46.0), want):
        vals = (got.ffmc, got.dmc, got.dc, got.isi, got.bui, got.fwi)
        assert vals == pytest.approx(ref, abs=0.06)


@pytest.mark.parametrize(
    ("lat", "month", "want"),
    [
        (50.0, 1, 6.5),
        (20.0, 1, 7.9),
        (0.0, 7, 9.0),
        (-20.0, 1, 10.1),
        (-33.0, 12, 11.8),
    ],
)
def test_dmc_day_length_bands(lat: float, month: int, want: float) -> None:
    assert f.dmc_day_length(lat, month) == want


@pytest.mark.parametrize(
    ("lat", "month", "want"), [(45.0, 7, 6.4), (-33.0, 1, 6.4), (0.0, 5, 1.4)]
)
def test_dc_day_factor_bands(lat: float, month: int, want: float) -> None:
    assert f.dc_day_factor(lat, month) == want


def test_ffmc_wetting_and_moistening_branches() -> None:
    # very wet fuel (mo > 150) plus rain
    wet = f.ffmc(30.0, 15.0, 90.0, 5.0, 20.0)
    assert 0.0 <= wet < 30.0
    # dry fuel in humid air: absorbs moisture (mo < ew)
    assert f.ffmc(99.0, 10.0, 100.0, 0.0, 0.0) < 99.0
    # between ed and ew: unchanged
    mid = f.ffmc(80.0, 20.0, 60.0, 10.0, 0.0)
    assert 0.0 <= mid <= 101.0


def test_ffmc_clamped() -> None:
    assert 0.0 <= f.ffmc(85.0, 21.1, 100.0, 0.0, 0.0) <= 101.0


@pytest.mark.parametrize("prev", [10.0, 50.0, 100.0])
def test_dmc_rain_branches(prev: float) -> None:
    assert f.dmc(prev, 15.0, 50.0, 10.0, -33.0, 1) < prev + 5.0


def test_dc_rain_and_cold() -> None:
    assert f.dc(300.0, 15.0, 20.0, -33.0, 1) < 300.0
    assert f.dc(0.0, -10.0, 0.0, 0.0, 6) == pytest.approx(0.7)


def test_bui_branches() -> None:
    assert f.bui(0.0, 0.0) == 0.0
    assert f.bui(10.0, 100.0) == pytest.approx(0.8 * 100 * 10 / (10 + 40))
    assert f.bui(100.0, 10.0) > 0.0


def test_fwi_branches() -> None:
    assert f.fwi(0.5, 1.0) == pytest.approx(0.1 * 0.5 * (0.626 + 2.0))
    assert f.fwi(20.0, 200.0) > f.fwi(20.0, 50.0) > 1.0


@pytest.mark.parametrize(
    ("value", "cls"),
    [
        (0.0, 0),
        (5.2, 1),
        (11.19, 1),
        (11.2, 2),
        (21.3, 3),
        (38.0, 4),
        (50.0, 5),
        (99.0, 5),
    ],
)
def test_effis_classes(value: float, cls: int) -> None:
    assert f.effis_class(value) == cls
    assert f.EFFIS_CLASSES[cls]
