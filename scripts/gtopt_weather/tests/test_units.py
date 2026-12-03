# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests: locations, manifest, bias correction, PV, cache."""

from __future__ import annotations

import json
from datetime import datetime, timedelta
from pathlib import Path

import numpy as np
import pytest

from gtopt_weather import _biascorr as bc
from gtopt_weather import _cache
from gtopt_weather import _manifest as mf
from gtopt_weather import _pv
from gtopt_weather._locations import LocationError, make_locations, read_locations

# ---------------------------------------------------------------------------
# Locations
# ---------------------------------------------------------------------------


def test_locations_csv_json_and_defaults(tmp_path: Path) -> None:
    p = tmp_path / "l.csv"
    p.write_text(
        "name,lat,lon,role,uid,element,tracking,tilt\n"
        "a,-22,-69,pv_plant,,G1,fixed,25\n"
        "b,-33,-70,demand_zone,7,,,\n"
    )
    locs = read_locations(p)
    assert [x.uid for x in locs] == [1, 7]
    assert locs[0].is_pv and not locs[1].is_pv
    assert locs[0].pv == {"tracking": "fixed", "tilt": 25.0}
    assert locs[1].element == "b"
    d = locs[0].as_dict()
    assert d["pv"]["tilt"] == 25.0 and "pv" not in locs[1].as_dict()
    j = tmp_path / "l.json"
    j.write_text(json.dumps([{"name": "c", "lat": 1, "lon": 2, "role": "feeder"}]))
    assert read_locations(j)[0].role == "feeder"
    j.write_text(json.dumps({"name": "c"}))
    with pytest.raises(LocationError, match="JSON list"):
        read_locations(j)


@pytest.mark.parametrize(
    ("row", "msg"),
    [
        ({"lat": 1, "lon": 1, "role": "feeder"}, "no name"),
        ({"name": "x", "lat": 1, "lon": 1, "role": "bad"}, "role"),
        ({"name": "x", "lat": "a", "lon": 1, "role": "feeder"}, "number"),
        ({"name": "x", "lat": "nan", "lon": 1, "role": "feeder"}, "finite"),
        ({"name": "x", "lat": 95, "lon": 1, "role": "feeder"}, "range"),
        (
            {"name": "x", "lat": 1, "lon": 1, "role": "pmgd", "tracking": "dual"},
            "tracking",
        ),
    ],
)
def test_location_errors(row: dict[str, object], msg: str) -> None:
    with pytest.raises(LocationError, match=msg):
        make_locations([row])


def test_location_duplicates_and_empty() -> None:
    with pytest.raises(LocationError, match="no locations"):
        make_locations([])
    rows = [{"name": "x", "lat": 1, "lon": 1, "role": "feeder"}] * 2
    with pytest.raises(LocationError, match="duplicate location name"):
        make_locations(rows)


# ---------------------------------------------------------------------------
# Manifest / scenarios
# ---------------------------------------------------------------------------


def test_warming_parse_and_delta(tmp_path: Path) -> None:
    assert mf.parse_warming(None).delta(2050, 1) == 0.0
    assert mf.parse_warming("delta:1.5").delta(2030, 6) == pytest.approx(1.5)
    w = mf.parse_warming("linear:0.3@2020+0.2")
    assert w.delta(2040, 1) == pytest.approx(0.2 + 0.6)
    assert w.delta(2010, 1) == pytest.approx(0.2)
    assert mf.parse_warming("linear:0.3").base_year == 2020
    mon = tuple(float(m) / 10 for m in range(1, 13))
    wm = mf.parse_warming("none", mon)
    assert wm.kind == "delta" and wm.delta(2030, 12) == pytest.approx(1.2)
    assert mf.Warming.from_dict(w.as_dict()) == w
    assert mf.Warming.from_dict(wm.as_dict()) == wm
    for bad in ("delta:x", "cubic:1", "linear:a@b"):
        with pytest.raises(mf.ManifestError, match="warming"):
            mf.parse_warming(bad)
    with pytest.raises(mf.ManifestError, match="kind"):
        mf.Warming("x")
    with pytest.raises(mf.ManifestError, match="12"):
        mf.Warming("delta", monthly=(1.0,))
    with pytest.raises(mf.ManifestError, match="finite"):
        mf.Warming("delta", float("inf"))
    p = tmp_path / "d.csv"
    p.write_text("month,delta_c\n" + "".join(f"{m},{m}\n" for m in range(1, 13)))
    assert mf.read_monthly_delta(p)[11] == 12.0
    p.write_text("month,delta_c\n1,1\n")
    with pytest.raises(mf.ManifestError, match="per month"):
        mf.read_monthly_delta(p)


def test_map_weather_year_policies() -> None:
    assert mf.map_weather_year(2000, 1990, 2010) == 2000
    assert mf.map_weather_year(2012, 1990, 2010, "same-year") == 1991
    assert mf.map_weather_year(1985, 1990, 2010, "cyclic") == 2006
    assert mf.map_weather_year(2030, 1990, 2010, "nearest") == 2010
    with pytest.raises(mf.ManifestError, match="outside"):
        mf.map_weather_year(2030, 1990, 2010, "error")
    with pytest.raises(mf.ManifestError, match="policy"):
        mf.map_weather_year(2000, 1990, 2010, "x")
    with pytest.raises(mf.ManifestError, match="first year"):
        mf.map_weather_year(2000, 2010, 1990)


def test_scenarios_from_years_planning_table(tmp_path: Path) -> None:
    sc = mf.scenarios_from_years([2007, 2010])
    assert [s.probability for s in sc] == [0.5, 0.5] and sc[1].name == "w2010"
    with pytest.raises(mf.ManifestError, match="no weather years"):
        mf.scenarios_from_years([])
    with pytest.raises(mf.ManifestError, match="one probability"):
        mf.scenarios_from_years([2007], [1.0, 2.0])
    with pytest.raises(mf.ManifestError, match="probabilities"):
        mf.scenarios_from_years([2007], [-1.0])
    planning = {
        "simulation": {
            "scenario_array": [
                {"uid": 1, "probability_factor": 3, "hydrology": 0},
                {"uid": 2, "probability_factor": 1, "hydrology": 60, "name": "dry"},
                {"uid": 3, "active": False},
            ]
        }
    }
    sp = mf.scenarios_from_planning(planning, 1960, (1940, 2016))
    assert [s.hydrology_year for s in sp] == [1960, 2020]
    assert sp[1].weather_year == 1940 + (2020 - 1940) % 77
    assert sp[0].probability == pytest.approx(0.75) and sp[1].name == "dry"
    no_idx = {"scenario_array": [{"uid": 4}, {"uid": 5}]}
    assert [
        s.hydrology_year for s in mf.scenarios_from_planning(no_idx, 2000, (1940, 2020))
    ] == [2000, 2001]
    with pytest.raises(mf.ManifestError, match="scenario_array"):
        mf.scenarios_from_planning({}, 1960, (1940, 2016))
    t = tmp_path / "s.csv"
    t.write_text(
        "uid,hydrology_year,weather_year,probability,name\n1,1990,,2,a\n2,,2005,1,\n"
    )
    st = mf.scenarios_from_table(t, (1940, 2020))
    assert st[0].weather_year == 1990 and st[1].hydrology_year is None
    assert st[1].name == "s2" and st[0].probability == pytest.approx(2 / 3)
    t.write_text("uid,probability\n1,1\n")
    with pytest.raises(mf.ManifestError, match="needs weather_year"):
        mf.scenarios_from_table(t, (1940, 2020))
    t.write_text("uid\n")
    with pytest.raises(mf.ManifestError, match="no scenarios"):
        mf.scenarios_from_table(t, (1940, 2020))


def test_check_scenarios() -> None:
    s = mf.WeatherScenario(1, "a", 2000, 0.5)
    with pytest.raises(mf.ManifestError, match="duplicate"):
        mf.check_scenarios([s, s])
    with pytest.raises(mf.ManifestError, match="sum to 1"):
        mf.check_scenarios([s])


def _manifest(years: list[int] | None = None) -> mf.Manifest:
    return mf.Manifest(
        mf.scenarios_from_years(
            years or [2007, 2010], warming=mf.parse_warming("delta:1")
        ),
        [{"name": "a"}],
        {"mode": "era5"},
        {"method": "none"},
        {"utc_offset": -4.0},
    )


def test_manifest_round_trip_compare_and_outputs(tmp_path: Path) -> None:
    m = _manifest()
    f = tmp_path / "x.parquet"
    f.write_bytes(b"abc")
    m.add_output(f, tmp_path, "hourly")
    path = m.write(tmp_path)
    r = mf.read_manifest(tmp_path)
    assert r.manifest_id == m.manifest_id
    assert mf.read_manifest(path).scenarios == m.scenarios
    assert not mf.verify_outputs(r, tmp_path)
    f.write_bytes(b"abd")
    assert "changed" in mf.verify_outputs(r, tmp_path)[0]
    f.unlink()
    assert "missing" in mf.verify_outputs(r, tmp_path)[0]
    # a different location set keeps the id (same realisations)
    other = _manifest()
    other.locations = [{"name": "zz"}]
    assert other.manifest_id == m.manifest_id
    assert not mf.compare_manifests(m, other)
    diff = _manifest([2007, 2011])
    msgs = mf.compare_manifests(m, diff)
    assert any("weather year" in x for x in msgs)
    fewer = _manifest([2007])
    assert any("uids differ" in x for x in mf.compare_manifests(m, fewer))
    warm = _manifest()
    warm.scenarios = [
        mf.WeatherScenario(
            s.uid, s.name, s.weather_year, s.probability, 1999, mf.Warming()
        )
        for s in m.scenarios
    ]
    warm.sources = {"mode": "era5-bc"}
    msgs = mf.compare_manifests(m, warm)
    assert any("warming" in x for x in msgs) and any("hydrology" in x for x in msgs)
    assert "sources differ" in msgs
    renamed = _manifest()
    renamed.scenarios = [
        mf.WeatherScenario(
            s.uid, "x" + s.name, s.weather_year, s.probability, None, s.warming
        )
        for s in m.scenarios
    ]
    assert mf.compare_manifests(m, renamed) == ["scenario order or names differ"]
    prob = _manifest()
    prob.scenarios = [
        mf.WeatherScenario(s.uid, s.name, s.weather_year, p, None, s.warming)
        for s, p in zip(m.scenarios, (0.3, 0.7))
    ]
    assert any("probability" in x for x in mf.compare_manifests(m, prob))


def test_manifest_read_errors(tmp_path: Path) -> None:
    p = tmp_path / mf.MANIFEST_NAME
    p.write_text(json.dumps({"schema": "x"}))
    with pytest.raises(mf.ManifestError, match="not a"):
        mf.read_manifest(p)
    d = _manifest().as_dict()
    d["manifest_id"] = "0"
    p.write_text(json.dumps(d))
    with pytest.raises(mf.ManifestError, match="does not match"):
        mf.read_manifest(p)


def test_check_planning() -> None:
    m = _manifest()
    ok = {"scenario_array": [{"uid": 1}, {"uid": 2}]}
    assert not mf.check_planning(ok, m)
    bad = {
        "simulation": {
            "scenario_array": [{"uid": 1, "probability_factor": 3}, {"uid": 9}]
        }
    }
    msgs = mf.check_planning(bad, m)
    assert any("probability" in x for x in msgs)
    assert any("9 is not" in x for x in msgs)
    assert any("[2]" in x for x in msgs)
    assert mf.check_planning({}, m) == ["planning has no active scenarios"]


# ---------------------------------------------------------------------------
# Bias correction
# ---------------------------------------------------------------------------


def _mh(n_years: int = 3) -> tuple[np.ndarray, np.ndarray]:
    n = n_years * 8760
    hours = np.arange(n)
    return (hours // 730) % 12 + 1, hours % 24


def test_qm_additive_and_multiplicative_recover_bias() -> None:
    month, hour = _mh()
    rng = np.random.default_rng(1)
    ref_t = 10 + 5 * np.sin(hour / 24 * 2 * np.pi) + rng.normal(0, 2, month.size)
    raw_t = ref_t - 2.0
    tab = bc.fit_qm(raw_t, ref_t, month, hour, field="temperature")
    out = bc.apply_qm(tab, raw_t, month, hour)
    assert np.abs(out - ref_t).mean() < 0.2
    # beyond the fitted range: the end offset is carried
    far = bc.apply_qm(tab, np.full(month.size, 100.0), month, hour)
    assert np.allclose(far, 102.0, atol=0.5)
    low = bc.apply_qm(tab, np.full(month.size, -100.0), month, hour)
    assert np.allclose(low, -98.0, atol=0.5)
    ref_g = np.where((hour > 6) & (hour < 18), rng.uniform(100, 900, month.size), 0.0)
    raw_g = ref_g * 1.2
    tg = bc.fit_qm(raw_g, ref_g, month, hour, field="ghi")
    outg = bc.apply_qm(tg, raw_g, month, hour)
    assert np.abs(outg - ref_g).mean() < 15.0
    assert (outg[ref_g == 0] == 0).all()
    big = bc.apply_qm(tg, raw_g * 2, month, hour)
    assert (big >= 0).all() and big.max() > outg.max()
    s = tg.summary()
    assert s["kind"] == "multiplicative" and len(s["mean_ratio_by_month"]) == 12
    assert "mean_shift_by_month" in tab.summary()
    back = bc.table_from_dict(bc.table_to_dict(tab))
    assert back.raw_q.shape == (12, 24, 51) and back.kind == "additive"


def test_qm_constant_cells_and_nan() -> None:
    month, hour = _mh(1)
    raw = np.full(month.size, 5.0)
    ref = np.full(month.size, 7.0)
    tab = bc.fit_qm(raw, ref, month, hour, field="temperature")
    x = np.array([4.0, np.nan])
    m2, h2 = np.array([1, 1]), np.array([0, 0])
    out = bc.apply_qm(tab, x, m2, h2)
    assert out[0] == pytest.approx(6.0) and np.isnan(out[1])
    tm = bc.fit_qm(raw, ref, month, hour, field="ghi")
    assert bc.apply_qm(tm, np.array([10.0]), m2[:1], h2[:1])[0] == pytest.approx(14.0)
    zero = bc.fit_qm(np.zeros(month.size), ref, month, hour, field="ghi")
    assert bc.apply_qm(zero, np.array([3.0]), m2[:1], h2[:1])[0] == pytest.approx(3.0)
    win = bc.fit_qm(raw, ref, month, hour, field="temperature", window=1, n_q=5)
    assert win.count[0, 0] > tab.count[0, 0]


def test_qm_errors() -> None:
    month, hour = _mh(1)
    x = np.zeros(month.size)
    with pytest.raises(bc.BiasError, match="kind"):
        bc.fit_qm(x, x, month, hour, field="wind")
    with pytest.raises(bc.BiasError, match="shape"):
        bc.fit_qm(x[:5], x, month, hour, field="ghi")
    with pytest.raises(bc.BiasError, match="n_q"):
        bc.fit_qm(x, x, month, hour, field="ghi", n_q=2)
    with pytest.raises(bc.BiasError, match="overlap hours"):
        bc.fit_qm(x, x, month, hour, field="ghi", min_samples=1000)
    tab = bc.fit_qm(x, x, month, hour, field="ghi")
    with pytest.raises(bc.BiasError, match="shape"):
        bc.apply_qm(tab, x[:3], month, hour)


def test_rescale_components() -> None:
    raw = np.array([0.0, 100.0, 100.0])
    out = bc.rescale_components(
        raw, np.array([5.0, 50.0, 1000.0]), {"dni": np.array([1.0, 80.0, 80.0])}
    )
    assert out["dni"].tolist() == [1.0, 40.0, 240.0]


# ---------------------------------------------------------------------------
# PV
# ---------------------------------------------------------------------------


def _day(lat: float = -23.0, lon: float = -70.0, month: int = 12) -> list[datetime]:
    t0 = datetime(2010, month, 21)
    return [t0 + timedelta(hours=h) for h in range(24)]


def test_sun_position_noon_and_night() -> None:
    times = _day()
    cosz, az, e0 = _pv.sun_position(times, -23.44, -70.0)
    k = int(np.argmax(cosz))
    # solar noon at 70 W is ~16:40 UTC; hour-start 16 (centre 16:30)
    assert times[k].hour == 16 and cosz[k] > 0.99
    assert cosz[4] < 0  # local midnight
    assert 1300 < e0[0] < 1420
    assert 0 <= az.min() and az.max() < 360


def test_erbs_split_consistent() -> None:
    cosz = np.array([0.8, 0.5, 0.0])
    e0 = np.full(3, 1361.0)
    ghi = np.array([900.0, 100.0, 0.0])
    dni, dhi = _pv.erbs(ghi, cosz, e0)
    assert dhi[0] < 0.3 * ghi[0] and dhi[1] > 0.5 * ghi[1]
    assert dni[0] * 0.8 + dhi[0] == pytest.approx(900.0)
    assert dni[2] == 0 and dhi[2] == 0


def test_simple_pv_roles_and_clipping() -> None:
    times = _day()
    cosz, _, e0 = _pv.sun_position(times, -23.0, -70.0)
    ghi = np.maximum(cosz, 0) * 1100.0
    temp = np.full(24, 20.0)
    plant = _pv.simple_pv_cf(
        times, ghi, temp, -23.0, -70.0, _pv.role_options("pv_plant")
    )
    roof = _pv.simple_pv_cf(times, ghi, temp, -23.0, -70.0, _pv.role_options("rooftop"))
    assert plant.max() <= 1.0 and plant.sum() > roof.sum() > 0
    assert plant[4] == 0.0
    # clipping: ILR 1.3 tracker sits at the inverter limit around noon
    assert plant.max() == pytest.approx(0.99 * 0.98, rel=1e-6)
    hot = _pv.simple_pv_cf(
        times, ghi, temp + 20, -23.0, -70.0, _pv.role_options("rooftop")
    )
    assert hot.sum() < roof.sum()
    dni, dhi = _pv.erbs(ghi, cosz, e0)
    src = _pv.simple_pv_cf(
        times,
        ghi,
        temp,
        -23.0,
        -70.0,
        _pv.role_options("pmgd"),
        dni=dni,
        dhi=dhi,
        wind_speed=np.full(24, 5.0),
    )
    assert src.sum() > 0
    north = _pv.simple_pv_cf(
        times, ghi, temp, 23.0, -70.0, _pv.role_options("pmgd", {"azimuth": None})
    )
    assert north.sum() >= 0
    assert _pv.role_options("pmgd", {"tilt": 30.0}).tilt == 30.0


def test_simple_pv_validation() -> None:
    for kw, msg in (
        ({"tracking": "dual"}, "tracking"),
        ({"soiling": 1.0}, "soiling"),
        ({"dc_ac_ratio": 0.0}, "dc_ac_ratio"),
        ({"availability": 0.0}, "availability"),
    ):
        with pytest.raises(ValueError, match=msg):
            _pv.SimplePV(**kw).validate()  # type: ignore[arg-type]


def test_resolve_model(monkeypatch: pytest.MonkeyPatch) -> None:
    with pytest.raises(ValueError, match="pv model"):
        _pv.resolve_model("x")
    assert _pv.resolve_model("simple") == "simple"
    monkeypatch.setattr(_pv, "have_pvlib", lambda: False)
    assert _pv.resolve_model("auto") == "simple"
    with pytest.raises(RuntimeError, match="pvlib"):
        _pv.resolve_model("pvlib")
    monkeypatch.setattr(_pv, "have_pvlib", lambda: True)
    assert _pv.resolve_model("auto") == "pvlib"
    assert _pv.resolve_model("pvlib") == "pvlib"


def test_pv_cf_engines() -> None:
    times = _day()
    cosz, _, _ = _pv.sun_position(times, -23.0, -70.0)
    w = {"ghi": np.maximum(cosz, 0) * 1000.0, "temperature": np.full(24, 20.0)}
    simple = _pv.pv_cf("simple", times, w, -23.0, -70.0, _pv.role_options("pv_plant"))
    assert simple.sum() > 3
    pytest.importorskip("pvlib")
    full = _pv.pv_cf("pvlib", times, w, -23.0, -70.0, _pv.role_options("pmgd"))
    assert (
        abs(
            full.sum()
            - _pv.pv_cf(
                "simple", times, w, -23.0, -70.0, _pv.role_options("pmgd")
            ).sum()
        )
        < 1.5
    )


# ---------------------------------------------------------------------------
# Cache
# ---------------------------------------------------------------------------


def test_weather_root(tmp_path: Path) -> None:
    assert _cache.weather_root({_cache.ENV_VAR: str(tmp_path / "w")}) == tmp_path / "w"
    assert _cache.weather_root({}, tmp_path) == tmp_path / _cache.FALLBACK_DIR
    (tmp_path / _cache.DATA_DIR).mkdir(parents=True)
    assert _cache.weather_root({}, tmp_path) == tmp_path / _cache.DATA_DIR
    assert _cache.weather_root(None, tmp_path) is not None


def test_weather_cache_routes_and_notes(tmp_path: Path) -> None:
    calls: list[str] = []

    def get(url: str) -> bytes:
        calls.append(url)
        return b"x"

    c = _cache.WeatherCache(tmp_path, get, pause=0.0, sleep=lambda s: None)
    assert c.fetch("wxsrc_om/abc.json", "u1") == b"x"
    assert (tmp_path / "open_meteo" / "abc.json").exists()
    notes = (tmp_path / "open_meteo" / "SOURCES.txt").read_text()
    assert "NON-COMMERCIAL" in notes and "First retrieved" in notes
    c.fetch("explorador_solar/p.csv", "u2")
    assert (tmp_path / "explorador_solar" / "SOURCES.txt").exists()
    c.fetch("other/k", "u3")
    assert not (tmp_path / "other" / "SOURCES.txt").exists()
    c.fetch("wxsrc_om/abc.json", "u1")
    assert calls == ["u1", "u2", "u3"]
    p = _cache.write_sources(tmp_path, "arclim", "2026-01-01")
    assert "2026-01-01" in p.read_text()
    assert _cache.WeatherCache(tmp_path).retries == 2
