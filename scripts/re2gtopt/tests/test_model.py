# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``re2gtopt._model``: curve smoothing modes and the run_model edge cases."""

from __future__ import annotations

import logging
from datetime import datetime, timedelta, timezone

import numpy as np
import pytest

from re2gtopt import _plants as pl
from re2gtopt._model import resolve_curve, run_model
from re2gtopt._pv import PVOptions
from re2gtopt._sources import PlantWeather
from re2gtopt._wind import WindOptions, air_density, density_normalise

_N = 72
_T0 = datetime(2021, 1, 1, tzinfo=timezone.utc)


def _times() -> list[datetime]:
    return [_T0 + timedelta(hours=h) for h in range(_N)]


def _hub() -> np.ndarray:
    return 7.0 + 4.0 * np.sin(np.arange(_N) * 2 * np.pi / 24)


def _wind(name: str = "W1", **attrs: object) -> pl.Plant:
    return pl.Plant(
        name=name,
        type="wind",
        lat=-30.0,
        lon=-71.0,
        pmax_mw=50.0,
        uid=1,
        generator="g1",
        commissioning=2018,
        attrs=dict(attrs),
    )


def _solar(name: str = "S1") -> pl.Plant:
    return pl.Plant(
        name=name,
        type="solar",
        lat=-23.0,
        lon=-69.0,
        pmax_mw=30.0,
        uid=2,
        generator="g2",
        commissioning=2020,
    )


def _weather(plants: list[str], **data: np.ndarray) -> PlantWeather:
    return PlantWeather(_times(), plants, dict(data), {})


@pytest.mark.parametrize("mode", ["none", "ninja", "atlite", "gaussian"])
def test_resolve_curve_smoothing(mode: str) -> None:
    opt = WindOptions(smoothing=mode)
    curve = resolve_curve("iec2", opt)
    raw = resolve_curve("iec2", WindOptions(smoothing="none"))
    assert len(curve.speed) == len(curve.power)
    # smoothing may lower the plateau (atlite spreads it), never raise it
    assert 0.9 < float(np.max(curve.power)) <= 1.0 + 1e-9
    if mode == "none":
        assert np.array_equal(curve.power, raw.power)
    else:
        # every smoothing mode changes the curve
        assert not np.array_equal(
            np.interp(raw.speed, curve.speed, curve.power), raw.power
        )


def test_resolve_curve_gaussian_parameters_matter() -> None:
    a = resolve_curve("iec2", WindOptions(smoothing="gaussian", smoothing_a=0.6))
    b = resolve_curve("iec2", WindOptions(smoothing="gaussian", smoothing_a=1.5))
    grid = np.linspace(4.0, 14.0, 21)
    assert not np.allclose(
        np.interp(grid, a.speed, a.power), np.interp(grid, b.speed, b.power)
    )


def test_run_model_argument_errors() -> None:
    wo, po = WindOptions(), PVOptions()
    w = _weather(["W1"], wind_speed_hub=_hub()[:, None])
    with pytest.raises(ValueError, match="equipment source must be one of"):
        run_model([_wind()], w, wo, po, equipment_source="plexos")
    with pytest.raises(ValueError, match="plant W2 has no weather"):
        run_model([_wind("W2")], w, wo, po)
    no_hub = _weather(["W1"], temperature=np.full((_N, 1), 15.0))
    with pytest.raises(ValueError, match="plant W1: no hub-height wind"):
        run_model([_wind()], no_hub, wo, po)
    all_nan = _weather(["W1"], wind_speed_hub=np.full((_N, 1), np.nan))
    with pytest.raises(ValueError, match="plant W1: no hub-height wind"):
        run_model([_wind()], all_nan, wo, po)
    no_ghi = _weather(["S1"], temperature=np.full((_N, 1), 20.0))
    with pytest.raises(ValueError, match="plant S1: no GHI"):
        run_model([_solar()], no_ghi, wo, po)


def test_run_model_wind_without_temperature_and_density_modes() -> None:
    v = _hub()
    w = _weather(["W1"], wind_speed_hub=v[:, None])  # no temperature, no pressure
    run = run_model([_wind()], w, WindOptions(), PVOptions())
    # standard-atmosphere density at 15 C when no temperature is given
    expected = density_normalise(v, air_density(15.0))
    assert np.allclose(run.driver.cf[:, 0], expected)
    cf = run.cf.cf[:, 0]
    assert np.all((cf >= 0) & (cf <= 1)) and cf.max() > cf.min()
    row = run.table[0]
    assert row["mean_cf"] == pytest.approx(round(float(np.nanmean(cf)), 4))

    # a fixed turbine class is used as is (no commissioning-year choice)
    fixed = run_model([_wind()], w, WindOptions(turbine="sp300"), PVOptions())
    assert fixed.table[0]["turbine"] == "sp300"
    assert not np.allclose(fixed.cf.cf, run.cf.cf)

    # density "none": the driver is the hub speed normalised at 1.225 kg/m3
    run_none = run_model([_wind()], w, WindOptions(density="none"), PVOptions())
    assert np.allclose(run_none.driver.cf[:, 0], density_normalise(v, 1.225))


def test_run_model_non_finite_pressure_is_ignored() -> None:
    v = _hub()
    t = np.full((_N, 1), 10.0)
    pres = np.full((_N, 1), 95_000.0)
    pres[5, 0] = np.nan
    with_nan = run_model(
        [_wind()],
        _weather(["W1"], wind_speed_hub=v[:, None], temperature=t, pressure=pres),
        WindOptions(),
        PVOptions(),
    )
    without = run_model(
        [_wind()],
        _weather(["W1"], wind_speed_hub=v[:, None], temperature=t),
        WindOptions(),
        PVOptions(),
    )
    # one NaN pressure drops the whole pressure series (elevation formula)
    assert np.allclose(with_nan.driver.cf, without.driver.cf)
    assert np.allclose(with_nan.cf.cf, without.cf.cf)


def test_run_model_logs_sizing_warnings(caplog: pytest.LogCaptureFixture) -> None:
    # 3 x 2 MW CEN turbines cannot make a 50 MW plant: a sizing warning
    plant = _wind(n_turbines=3, turbine_mw=2.0)
    w = _weather(["W1"], wind_speed_hub=_hub()[:, None])
    with caplog.at_level(logging.WARNING, logger="re2gtopt"):
        run = run_model([plant], w, WindOptions(), PVOptions())
    assert "plant W1: CEN equipment 3 x 2 MW = 6 MW disagrees" in caplog.text
    assert "disagrees" in run.table[0]["warnings"]


def test_run_model_pv_with_and_without_dni_dhi() -> None:
    pytest.importorskip("pvlib")
    hod = np.array([t.hour for t in _times()])
    # Chilean noon is ~16 UTC; NaN GHI hours are read as zero irradiance
    ghi = np.clip(1000 * np.sin(np.pi * (hod - 10) / 12), 0, None)
    ghi[3] = np.nan
    base = {"ghi": ghi[:, None], "temperature": np.full((_N, 1), 20.0)}
    plain = run_model([_solar()], _weather(["S1"], **base), WindOptions(), PVOptions())
    cf = plain.cf.cf[:, 0]
    assert np.all(np.isfinite(cf)) and np.all((cf >= 0) & (cf <= 1))
    assert cf[hod == 4].max() == 0.0 and cf.max() > 0.3
    row = plain.table[0]
    assert {"mean_cf", "clipped_hours", "tracking", "cap"} <= set(row)
    assert row["mean_cf"] == pytest.approx(round(float(np.mean(cf)), 4))
    # the driver is the DC output before the inverter: never below the AC CF
    assert np.all(plain.driver.cf[:, 0] >= cf - 1e-9)
    # DNI / DHI are absent, so the "source" decomposition cannot be used
    with pytest.raises(ValueError, match="needs DNI and DHI"):
        run_model(
            [_solar()],
            _weather(["S1"], **base),
            WindOptions(),
            PVOptions(decomposition="source"),
        )

    split = run_model(
        [_solar()],
        _weather(
            ["S1"],
            **base,
            dni=(0.8 * np.nan_to_num(ghi))[:, None],
            dhi=(0.2 * np.nan_to_num(ghi))[:, None],
        ),
        WindOptions(),
        PVOptions(decomposition="source"),
    )
    # with decomposition "source" the given DNI / DHI replace the
    # decomposition model (seen before the inverter clips the peak hours)
    assert not np.allclose(split.driver.cf, plain.driver.cf)
