# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end: build / check / validate on synthetic sources (no network)."""

from __future__ import annotations

import json
from dataclasses import replace
from datetime import datetime, timedelta
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from dlr2gtopt import _towers
from gtopt_weather import __main__ as cli
from gtopt_weather import _build as bld
from gtopt_weather import _cache
from gtopt_weather import _emit
from gtopt_weather import _manifest as mf
from gtopt_weather import _report
from gtopt_weather._locations import make_locations
from gtopt_weather.tests._synthetic import FakeGet

PROFILE = "Academia o Investigación"
LOCS_T = (
    "name,lat,lon,role,uid,element\n"
    "pv_north,-22.8,-69.5,pv_plant,1,G1\n"
    "stgo,-33.45,-70.66,demand_zone,2,D1\n"
)
LOCS_D = (
    "name,lat,lon,role,uid\n"
    "roof,-33.45,-70.66,rooftop,11\n"
    "pmgd,-33.6,-70.8,pmgd,12\n"
    "fdr,-33.45,-70.66,feeder,13\n"
    "line,-38.7,-72.6,line_segment,14\n"
)
COMMON = [
    "--explorador-solar-profile",
    PROFILE,
    "--overlap-years",
    "2004-2006",
    "--pv-model",
    "simple",
    "--pause",
    "0",
]


@pytest.fixture(name="fake")
def fixture_fake(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> FakeGet:
    fake = FakeGet()
    monkeypatch.setattr(_towers, "urllib_get", fake)
    monkeypatch.setenv(_cache.ENV_VAR, str(tmp_path / "raw"))
    return fake


def _write(tmp: Path, name: str, text: str) -> Path:
    p = tmp / name
    p.write_text(text, encoding="utf-8")
    return p


def test_build_transmission_then_distribution(
    fake: FakeGet, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    lt = _write(tmp_path, "t.csv", LOCS_T)
    out_t = tmp_path / "T"
    rc = cli.main(
        [
            "build",
            "--locations",
            str(lt),
            "--weather-years",
            "2005,2006",
            "--warming",
            "linear:0.5@2025",
            "--start-year",
            "2030",
            "--stages",
            "24",
            "--layout",
            "month-bands:1-12,13-24",
            "--keep-raw",
            "-o",
            str(out_t),
            *COMMON,
        ]
    )
    assert rc == 0
    n_requests = len(fake.calls)
    # 2 Explorador points (router + file each) + ERA5 years 2004-2006
    assert n_requests == 4 + 3
    assert (tmp_path / "raw" / "open_meteo" / "SOURCES.txt").exists()
    assert (tmp_path / "raw" / "explorador_solar" / "SOURCES.txt").exists()
    man = mf.read_manifest(out_t)
    assert [s.weather_year for s in man.scenarios] == [2005, 2006]
    assert man.bias_correction["version"] == "qm-month-hour/1"
    assert "apikey" not in json.dumps(man.sources)
    hourly = pd.read_parquet(out_t / "hourly" / "weather_hourly.parquet")
    assert set(hourly["scenario"]) == {1, 2}
    assert {"temperature_raw", "ghi_raw", "pv_cf"} <= set(hourly.columns)
    pv = hourly[hourly["location"] == "pv_north"]
    # the correction undoes the synthetic ERA5 bias (GHI x 1.1, T - 1.5)
    assert pv["ghi"].mean() < pv["ghi_raw"].mean() * 0.95
    st = hourly[hourly["location"] == "stgo"]
    assert (st["temperature"] - st["temperature_raw"]).mean() > 1.0
    gp = pd.read_parquet(out_t / "GeneratorProfile" / "weather_pv.parquet")
    assert list(gp.columns) == ["scenario", "stage", "block", "uid", "value"]
    assert gp["value"].between(0, 1).all() and set(gp["uid"]) == {1}
    assert gp["stage"].max() == 24 and gp["block"].max() == 48
    temp = pd.read_parquet(out_t / "Weather" / "temperature.parquet")
    # linear warming 0.5 C/decade: stages of 2031 are 0.05 C warmer than 2030
    t1 = temp[(temp.scenario == 1) & (temp.uid == 2)].set_index("stage")["value"]
    first = t1.loc[1].mean()
    assert t1.loc[13].mean() - first == pytest.approx(0.05, abs=1e-9)
    assert (out_t / "Weather" / "hdh.parquet").exists()
    assert not (out_t / "Weather" / "temperature_max.parquet").exists()
    snip = json.loads((out_t / "weather_pv_generator_profiles.json").read_text())
    assert snip["generator_profile_array"][0]["generator"] == "G1"
    capsys.readouterr()

    # distribution build from the transmission manifest: same realisations
    ld = _write(tmp_path, "d.csv", LOCS_D)
    out_d = tmp_path / "D"
    rc = cli.main(
        [
            "build",
            "--locations",
            str(ld),
            "--from-manifest",
            str(out_t),
            "--start-year",
            "2030",
            "--stages",
            "24",
            "--format",
            "csv",
            "-o",
            str(out_d),
            *COMMON,
        ]
    )
    assert rc == 0
    for name in ("temperature_max", "wind_speed", "cdh"):
        assert (out_d / "Weather" / f"{name}.csv").exists()
    assert (out_d / "GeneratorProfile" / "weather_rooftop.csv").exists()
    roof = pd.read_csv(out_d / "GeneratorProfile" / "weather_rooftop.csv")
    assert set(roof["uid"]) == {11}
    capsys.readouterr()
    assert (
        cli.main(["check", str(out_t), str(out_d / mf.MANIFEST_NAME), "--outputs"]) == 0
    )
    assert "consistent" in capsys.readouterr().out
    # same hours: the shared Santiago point has identical hourly weather
    hd = pd.read_csv(out_d / "hourly" / "weather_hourly.csv")
    a = st[st.scenario == 1]["temperature"].to_numpy()
    b = hd[(hd.location == "fdr") & (hd.scenario == 1)]["temperature"].to_numpy()
    assert np.allclose(a, b, atol=1e-3)

    planning = _write(
        tmp_path,
        "p.json",
        json.dumps(
            {
                "simulation": {
                    "scenario_array": [{"uid": 1}, {"uid": 2, "probability_factor": 3}]
                }
            }
        ),
    )
    assert cli.main(["check", str(out_t), "--planning", str(planning)]) == 1
    assert "probability" in capsys.readouterr().out
    (out_d / "Weather" / "cdh.csv").write_text("x")
    assert cli.main(["check", str(out_d), "--outputs"]) == 1


def test_build_from_planning_and_scenarios_table(fake: FakeGet, tmp_path: Path) -> None:
    lt = _write(tmp_path, "t.csv", LOCS_T)
    planning = _write(
        tmp_path,
        "p.json",
        json.dumps(
            {
                "simulation": {
                    "scenario_array": [
                        {"uid": 5, "hydrology": 0},
                        {"uid": 6, "hydrology": 1},
                    ],
                    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
                    "block_array": [{"uid": 1}, {"uid": 2}],
                }
            }
        ),
    )
    bmap = _write(
        tmp_path,
        "bm.csv",
        "month,day,hour,block\n"
        + "".join(
            f"1,{d},{h},{1 if h <= 12 else 2}\n"
            for d in range(1, 32)
            for h in range(1, 25)
        ),
    )
    out = tmp_path / "P"
    rc = cli.main(
        [
            "build",
            "--locations",
            str(lt),
            "--planning",
            str(planning),
            "--first-hydrology-year",
            "2005",
            "--record",
            "2004-2006",
            "--layout",
            f"block-map:{bmap}",
            "-o",
            str(out),
            *COMMON,
        ]
    )
    assert rc == 0
    m = mf.read_manifest(out)
    assert [(s.uid, s.hydrology_year, s.weather_year) for s in m.scenarios] == [
        (5, 2005, 2005),
        (6, 2006, 2006),
    ]
    temp = pd.read_parquet(out / "Weather" / "temperature.parquet")
    assert set(temp["block"]) == {1, 2} and set(temp["scenario"]) == {5, 6}
    tab = _write(tmp_path, "s.csv", "uid,weather_year\n1,2004\n")
    rc = cli.main(
        [
            "build",
            "--locations",
            str(lt),
            "--scenarios",
            str(tab),
            "--source",
            "explorador-solar",
            "--layout",
            "chronological:24",
            "-o",
            str(tmp_path / "E"),
            *COMMON,
        ]
    )
    assert rc == 0
    assert mf.read_manifest(tmp_path / "E").bias_correction["method"] == "none"


def test_build_errors(
    fake: FakeGet, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    lt = _write(tmp_path, "t.csv", LOCS_T)
    base = ["build", "--locations", str(lt), "-o", str(tmp_path / "x")]
    assert cli.main(base) == 2
    assert "give the scenarios" in capsys.readouterr().err
    assert cli.main([*base, "--first-hydrology-year", "1960"]) == 2
    assert cli.main([*base, "--weather-years", "2005"]) == 2  # no profile
    assert "download-profile" in capsys.readouterr().err
    assert (
        cli.main([*base, "--weather-years", "2005", "--layout", "weird", *COMMON]) == 2
    )
    assert (
        cli.main(
            [*base, "--weather-years", "1999", "--source", "explorador-solar", *COMMON]
        )
        == 2
    )
    with pytest.raises(SystemExit):
        cli.main([*base, "--weather-years", ""])
    with pytest.raises(SystemExit):
        cli.main([*base, "--record", "a-b"])


def test_build_raw_era5_and_warming_monthly(fake: FakeGet, tmp_path: Path) -> None:
    lt = _write(tmp_path, "t.csv", LOCS_T)
    mon = _write(
        tmp_path, "m.csv", "month,delta_c\n" + "".join(f"{m},1\n" for m in range(1, 13))
    )
    out = tmp_path / "R"
    rc = cli.main(
        [
            "build",
            "--locations",
            str(lt),
            "--weather-years",
            "2006",
            "--source",
            "era5",
            "--warming-monthly",
            str(mon),
            "--pv-model",
            "simple",
            "--pause",
            "0",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    assert not any("python-router" in u for u in fake.calls)
    m = mf.read_manifest(out)
    assert m.scenarios[0].warming.monthly == (1.0,) * 12
    assert "explorador_solar" not in m.sources


def test_validate_cli(
    fake: FakeGet, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    lt = _write(tmp_path, "t.csv", LOCS_T)
    out = tmp_path / "V"
    assert (
        cli.main(
            [
                "validate",
                "--locations",
                str(lt),
                "--holdout",
                "2006",
                "-o",
                str(out),
                *COMMON,
            ]
        )
        == 0
    )
    rows = pd.read_csv(out / "validation_monthly.csv")
    summ = json.loads((out / "validation_summary.json").read_text())
    by = {(r["location"], r["variant"]): r for r in summ}
    for loc in ("pv_north", "stgo"):
        assert (
            by[loc, "era5_bc"]["cf_mae_vs_explorador"]
            < by[loc, "era5_raw"]["cf_mae_vs_explorador"]
        )
    assert len(rows) == 2 * 3 * 12
    assert "pv_north" in capsys.readouterr().out
    assert (
        cli.main(
            [
                "validate",
                "--locations",
                str(lt),
                "--holdout",
                "2006",
                "--source",
                "era5",
                "-o",
                str(out),
            ]
        )
        == 2
    )


def test_holdout_needs_both_sides(fake: FakeGet, tmp_path: Path) -> None:
    locs = make_locations([{"name": "a", "lat": -30, "lon": -70, "role": "pv_plant"}])
    cfg = bld.SourceConfig(solar_profile=PROFILE, overlap_years=(2004, 2005))
    cache = _cache.WeatherCache(tmp_path / "c", pause=0.0)
    era5 = bld.fetch_era5(cache, locs, [2004, 2005], cfg)
    solar = bld.fetch_solar(cache, locs, cfg)
    with pytest.raises(bld.BuildError, match="hold-out"):
        _report.holdout_report(era5, solar, locs, cfg, [2004, 2005])
    with pytest.raises(bld.BuildError, match="share no hours"):
        bld._common_rows([datetime(2000, 1, 1)], [datetime(2001, 1, 1)])  # pylint: disable=protected-access
    corr = _report.daily_anomaly_correlation(
        era5.times, np.column_stack([era5.data["temperature"][:, 0]] * 2)
    )
    assert corr[0, 1] == pytest.approx(1.0)
    rows = [
        {
            "location": "a",
            "variant": "era5_raw",
            "month": 1,
            "ghi_mean": 1.0,
            "pv_cf": 0.2,
            "t_p01": 0.0,
            "t_p99": 1.0,
            "t_min": 0.0,
            "t_max": 1.0,
        }
    ]
    assert np.isnan(_report.annual_summary(rows)[0]["cf_mae_vs_explorador"])


def test_source_config_validation() -> None:
    with pytest.raises(bld.BuildError, match="mode"):
        bld.SourceConfig(mode="x").validate([2005])
    with pytest.raises(bld.BuildError, match="bias-correction field"):
        bld.SourceConfig(solar_profile=PROFILE, bc_fields=("wind",)).validate([2005])
    with pytest.raises(bld.BuildError, match="overlap"):
        bld.SourceConfig(solar_profile=PROFILE, overlap_years=(1990,)).validate([2005])
    assert bld.SourceConfig(mode="era5").bc_dict()["method"] == "none"
    src = bld.SourceConfig(api_key="k", solar_profile=PROFILE).sources_dict()
    assert src["era5"]["endpoint"] == "customer"


def test_local_year_index_and_emit_helpers() -> None:
    times = [datetime(2008, 1, 1) + timedelta(hours=h) for h in range(8784)]
    hoy = bld.local_year_index(times, -4.0)
    assert hoy.size == 8760 and len(set(hoy.tolist())) == 8760
    with pytest.raises(bld.BuildError, match="no data"):
        bld.local_year_index(times[:100], -4.0)
    cut = bld.local_year_index(times[4:], -4.0)
    assert (cut >= 0).all() and cut[8759] == cut[8759 - 24]
    head = bld.local_year_index(times[:-30], -4.0)
    assert head[8750] == head[8726] == head[8702]
    stages, cal = _emit.monthly_stages(11, 4, 2030)
    assert stages == [(1, 11), (2, 12), (3, 1), (4, 2)]
    assert cal.year(3, 0) == 2031 and cal.year(9, 7) == 7
    with pytest.raises(ValueError, match="format"):
        _emit.write_schedules(bld.WeatherSet([], []), [], Path("."), fmt="xls")
    m, h = bld.local_month_hour([datetime(2010, 1, 1, 3)], -4.0)
    assert (int(m[0]), int(h[0])) == (12, 23)
    spec = replace(
        _emit.dty.blocks_chronological([(1, 1)], 744)[0],
        hours=np.array([], dtype=np.int64),
    )
    with pytest.raises(ValueError, match="no hours"):
        _emit.block_matrix(np.zeros((8760, 1)), np.arange(8760), [spec])
    with pytest.raises(bld.BuildError, match="no hours of"):
        bld._year_fields(
            bld.ws.PointWeather([datetime(2000, 1, 1)], [(0.0, 0.0)], {}), 2001, 0
        )  # pylint: disable=protected-access
