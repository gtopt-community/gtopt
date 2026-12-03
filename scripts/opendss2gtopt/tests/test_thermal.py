# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Temperature-driven demand, warming and derated ratings
(opendss2gtopt.thermal)."""

from __future__ import annotations

from typing import Any

import numpy as np
import pytest

from opendss2gtopt import thermal as th


def test_degree_hours_and_load_analytic() -> None:
    t = np.array([0.0, 15.0, 20.0, 30.0])
    assert th.degree_hours(t, 15.0, heating=True).tolist() == [15.0, 0.0, 0.0, 0.0]
    assert th.degree_hours(t, 24.0, heating=False).tolist() == [0.0, 0.0, 0.0, 6.0]
    seg = th.Segment(
        households=10,
        ua=0.2,
        heat_share=1.0,
        cool_share=1.0,
        heater=th.RESISTIVE,
        ac=th.AirConditioner(eer_ref=3.0, slope=0.0),
    )
    p = th.load_kw(seg, t, np.ones(4))
    # HDH·UA/COP: 15·0.2/1 = 3 kW per household (cap 3); CDH·UA/EER: 6·0.2/3
    assert p.tolist() == pytest.approx([1 + 30.0, 1.0, 1.0, 1 + 10 * 0.4])


def test_cop_and_eer_curves() -> None:
    hp = th.HeatPump()
    assert hp.cop(np.array([7.0]))[0] == pytest.approx(3.2)
    assert hp.cop(np.array([-30.0]))[0] == pytest.approx(1.0)  # floor
    ac = th.AirConditioner()
    assert ac.eer(np.array([45.0]))[0] == pytest.approx(2.5)
    assert ac.eer(np.array([100.0]))[0] == pytest.approx(1.5)


def test_warming_delta_and_heatwave() -> None:
    t = [10.0, 20.0, 30.0, 40.0]
    m = [1, 1, 7, 7]
    assert th.apply_warming(t, m, 1.5).tolist() == [11.5, 21.5, 31.5, 41.5]
    assert th.apply_warming(t, m, {7: 2.0}).tolist() == [10.0, 20.0, 32.0, 42.0]
    hw = th.apply_warming(t, m, 0.0, heatwave_quantile=0.5, heatwave_scale=0.5)
    assert hw[:2].tolist() == [10.0, 20.0] and hw[3] > 40.0
    with pytest.raises(ValueError):
        th.apply_warming(t, [1], 1.0)


def test_ac_saturation_and_derating() -> None:
    lo = th.ac_saturation(5.0, 100.0)
    hi = th.ac_saturation(40.0, 2500.0)
    assert 0.0 < lo < hi <= 0.95
    r = th.derated_rating(10.0, [25.0, 40.0, 80.0])
    assert r[0] == pytest.approx(10.0)
    assert r[1] == pytest.approx(10.0 * np.sqrt(35 / 50))
    assert r[2] == 0.0


def _case() -> dict[str, Any]:
    return {
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(4)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2},
                {"uid": 2, "first_block": 2, "count_block": 2},
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "demand_array": [
                {"uid": 1, "name": "res", "bus": "b", "lmax": [[0.001] * 4]},
                {"uid": 2, "name": "flat", "bus": "b", "lmax": 0.002},
            ],
            "line_array": [{"uid": 1, "name": "tr", "bus_a": "s", "bus_b": "b"}],
        },
    }


def test_weather_scenarios_per_scenario_schedules() -> None:
    case = _case()
    seg = th.Segment(households=10, ua=0.2, heat_share=1.0, heater=th.RESISTIVE)
    scen = [
        th.WeatherScenario("cold", (0.0, 5.0, 10.0, 15.0), 0.6),
        th.WeatherScenario("warm", (10.0, 12.0, 14.0, 16.0), 0.4),
    ]
    th.weather_scenarios(
        case,
        scen,
        {"res": seg, "flat": seg},
        derate_lines={"tr": 5.0},
        base_kw={"flat": [2.0] * 4},
    )
    assert [s["probability_factor"] for s in case["simulation"]["scenario_array"]] == [
        0.6,
        0.4,
    ]
    dem = case["system"]["demand_array"][0]
    # peak: cold hour 0 → 1 kW base + 10·min(15·0.2, 3) = 31 kW
    assert dem["lmax"] == pytest.approx(0.031)
    prof = case["system"]["demand_profile_array"][0]["profile"]
    assert len(prof) == 2 and len(prof[0]) == 2 and len(prof[0][0]) == 2
    assert prof[0][0][0] == pytest.approx(1.0)
    dlr = case["system"]["line_array"][0]["dlr"]
    assert len(dlr["critical_spans"][0]["rating"]) == 2
    with pytest.raises(ValueError):
        th.weather_scenarios(case, [th.WeatherScenario("x", (1.0,))], {})


def test_thermal_battery() -> None:
    seg = th.Segment(households=100, ua=0.2, heat_share=0.5, cool_share=0.2)
    t = [0.0, 10.0, 30.0]
    hb = th.thermal_battery("hp", "b", seg, t, band_k=2.0, c_kwh_per_k=3.0)
    assert hb["emax"] == pytest.approx(50 * 3 * 2 / 1000)
    assert hb["offtake"][0][0] == pytest.approx(0.2 * 15 * 50 / 1000)
    assert hb["pmax_discharge"] == 0.0
    cb = th.thermal_battery("ac", "b", seg, t, mode="cool", uid=2)
    assert cb["offtake"][0][2] == pytest.approx(0.2 * 6 * 20 / 1000)
    assert cb["type"] == "thermal_cool"
    with pytest.raises(ValueError):
        th.thermal_battery("x", "b", seg, t, mode="bogus")


def test_warming_flips_the_binding_peak() -> None:
    """Heating-driven winter-evening peak today; a warmer summer with more
    AC ownership moves the peak to the summer afternoon."""
    h = np.arange(24)
    winter = 8.0 + 7.0 * np.sin(np.pi * (h - 9.5) / 12.0)
    summer = 23.0 + 8.0 * np.sin(np.pi * (h - 9.5) / 12.0)
    base = 1.0 + 0.5 * np.exp(-(((h - 20) / 2.0) ** 2))

    def peaks(delta: float) -> tuple[float, float, int]:
        s = th.apply_warming(summer, [1] * 24, delta)
        w = th.apply_warming(winter, [7] * 24, delta * 0.7)
        # cooling degree-days of a 120-day summer of such days
        cdd = float(th.degree_hours(s, 18.0, heating=False).sum()) / 24.0 * 120
        cool = th.ac_saturation(15.0, cdd)
        seg = th.Segment(
            households=1, ua=0.15, heat_share=0.5, cool_share=cool, heater=th.HeatPump()
        )
        ps = th.load_kw(seg, s, base)
        pw = th.load_kw(seg, w, base)
        return float(pw.max()), float(ps.max()), int(np.argmax(ps))

    w0, s0, _ = peaks(0.0)
    w1, s1, hour = peaks(4.0)
    assert th.ac_saturation(15.0, 1000.0) > th.ac_saturation(15.0, 600.0)
    assert w0 > s0  # winter-evening peak today
    assert s1 > w1  # summer peak after warming
    assert w1 < w0  # milder winters
    assert 14 <= hour <= 20


def _weather_dir(root: Any, fmt: str) -> Any:
    """A gtopt_weather-like build: 2 scenarios x 2 locations x 4 blocks."""
    import json  # pylint: disable=import-outside-toplevel

    import pandas as pd  # pylint: disable=import-outside-toplevel

    (root / "Weather").mkdir()
    (root / "weather_manifest.json").write_text(
        json.dumps(
            {
                "manifest_id": "abc123",
                "scenarios": [
                    {"uid": 7, "name": "y1998", "probability": 0.7},
                    {"uid": 9, "name": "y2010", "probability": 0.3},
                ],
            }
        )
    )
    rows = []
    for scen, off in ((7, 0.0), (9, 10.0)):
        for loc, loff in ((1, 0.0), (2, 5.0)):
            # written out of order: stage 2 first
            for stage, block in ((2, 3), (2, 4), (1, 1), (1, 2)):
                rows.append((scen, stage, block, loc, off + loff + block))
    df = pd.DataFrame(rows, columns=["scenario", "stage", "block", "uid", "value"])
    for name, shift in (("temperature", 0.0), ("temperature_max", 20.0)):
        out = df.assign(value=df["value"] + shift)
        if fmt == "csv":
            out.to_csv(root / "Weather" / f"{name}.csv", index=False)
        else:
            out.to_parquet(root / "Weather" / f"{name}.parquet")
    return root


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
def test_weather_dir_adapter(tmp_path: Any, fmt: str) -> None:
    wdir = _weather_dir(tmp_path, fmt)
    tab = th.read_weather_schedule(wdir, "temperature")
    assert tab[7][1].tolist() == [1.0, 2.0, 3.0, 4.0]  # (stage, block) order
    assert tab[9][2].tolist() == [16.0, 17.0, 18.0, 19.0]
    case = _case()
    seg = th.Segment(households=10, ua=0.2, heat_share=1.0, heater=th.RESISTIVE)
    mid = th.weather_scenarios_from_dir(
        case,
        wdir,
        {"res": (seg, 1), "flat": (seg, 2)},
        derate_lines={"tr": (5.0, 2)},
    )
    assert mid == "abc123"
    sa = case["simulation"]["scenario_array"]
    assert [(s["uid"], s["name"], s["probability_factor"]) for s in sa] == [
        (7, "y1998", 0.7),
        (9, "y2010", 0.3),
    ]
    # res at location 1, scenario 7, block 1: T = 1 °C → 10·min(14·0.2, 3)
    prof = case["system"]["demand_profile_array"][0]["profile"]
    peak = case["system"]["demand_array"][0]["lmax"]
    assert prof[0][0][0] * peak == pytest.approx(0.001 + 10 * 2.8 / 1000)
    # the line reads temperature_max (T + 20) at location 2
    r = case["system"]["line_array"][0]["dlr"]["critical_spans"][0]["rating"]
    assert r[0][0][0] == pytest.approx(th.derated_rating(5.0, [26.0])[0])
    with pytest.raises(ValueError):
        th.weather_scenarios_from_dir(_case(), wdir, {"res": (seg, 99)})
    with pytest.raises(FileNotFoundError):
        th.read_weather_schedule(wdir, "wind_speed")
    with pytest.raises(ValueError):
        th.weather_scenarios(
            _case(),
            [th.WeatherScenario("x", (1.0,) * 4)],
            {},
            demand_temperature={"res": [(1.0,)]},
        )


def test_weather_dir_missing_scenario(tmp_path: Any) -> None:
    import json  # pylint: disable=import-outside-toplevel

    wdir = _weather_dir(tmp_path, "csv")
    man = json.loads((wdir / "weather_manifest.json").read_text())
    man["scenarios"].append({"uid": 11, "name": "y2020", "probability": 0.1})
    (wdir / "weather_manifest.json").write_text(json.dumps(man))
    seg = th.Segment(households=1)
    with pytest.raises(ValueError, match="lacks scenarios"):
        th.weather_scenarios_from_dir(_case(), wdir, {"res": (seg, 1)})
