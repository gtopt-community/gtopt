# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Closed-loop runs with the stub engines.

The example scenario: a morning solar ramp (10 -> 130 MW in an hour)
with a cloud passage at minute 40, the CCGT tripping at minute 20 and
returning at minute 45, AGC on participation factors.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gtopt_opsim.config import ConfigError
from gtopt_opsim.metrics import compute
from gtopt_opsim.output import write_outputs
from gtopt_opsim.replay import write_replay_csv
from gtopt_opsim.simulator import SimResult, Simulator

from .conftest import make_scenario

FAST = ("options.substep_s=0.2",)


def _run(*overrides: str, **sections: Any) -> tuple[SimResult, dict[str, Any]]:
    result = Simulator(make_scenario(*FAST, *overrides, **sections)).run()
    return result, compute(result)


def _at(result: SimResult, key: str, t: float) -> float:
    for r in result.logs.system:
        if r["time_s"] >= t:
            return float(r[key])
    raise AssertionError(t)


@pytest.mark.parametrize("period", [300.0, 60.0])
def test_solar_ramp_and_trip(period: float) -> None:
    result, m = _run(f"engine.period_s={period}")
    calls = m["engine"]["dispatch"]
    # Periodic calls plus one contingency call after the trip.
    assert calls["calls"] == int(3600 / period) + 1
    assert calls["missed"] == 0 and m["engine"]["fallbacks"] == 0
    # The trip: a real frequency dip, then AGC + redispatch restore balance.
    assert len(m["disturbances"]) == 1
    dist = m["disturbances"][0]
    assert dist["unit"] == "ccgt"
    assert dist["nadir_df_hz"] < -0.2
    assert dist["recovered_in_15min"]
    assert abs(_at(result, "df_hz", 1200.0 + 900.0)) < 0.05
    # The solar ramp is absorbed by the thermal units: their base drops.
    assert (
        _at(result, "base_total_mw", 1100.0) < _at(result, "base_total_mw", 60.0) - 10.0
    )
    # Energy balance (frequency-dependent load and governors aside).
    e = m["energy_mwh"]
    assert e["generation"] == pytest.approx(e["demand"], rel=0.01)
    assert e["renewable"] > 30.0
    assert m["cost"]["total"] > 0.0 and m["cost"]["shed_mwh"] == 0.0
    assert m["reserves"]["regulation_max_up_mw"] > 0.0
    assert m["reserves"]["governor_max_up_mw"] > 10.0
    assert m["nerc"]["minutes"] == 60
    assert "network" in m


def test_one_minute_engine_tracks_better_than_fifteen() -> None:
    _, m1 = _run("engine.period_s=60", "events=[]")
    _, m15 = _run("engine.period_s=900", "events=[]")
    assert m1["ace"]["rms_mw"] < m15["ace"]["rms_mw"]
    assert m1["engine"]["dispatch"]["calls"] == 60
    assert m15["engine"]["dispatch"]["calls"] == 4


def test_deterministic_with_seed() -> None:
    a, _ = _run("options.duration_s=600")
    b, _ = _run("options.duration_s=600")
    c, _ = _run("options.duration_s=600", "options.seed=2")
    assert a.logs.system == b.logs.system
    assert a.logs.units == b.logs.units
    assert a.logs.system != c.logs.system


def test_fallback_hold_vs_participation() -> None:
    ev = '["10m engine_outage duration=900"]'
    hold, mh = _run(f"events={ev}", "options.duration_s=1800")
    part, mp = _run(
        f"events={ev}", "options.duration_s=1800", "engine.fallback=participation"
    )
    assert mh["engine"]["dispatch"]["missed"] == 3
    assert mh["engine"]["fallbacks"] == 3 and mp["engine"]["fallbacks"] == 3
    falls = [r for r in hold.logs.engine if r["fallback"]]
    assert {r["fallback"] for r in falls} == {"hold"}
    assert {r["fallback"] for r in part.logs.engine if r["fallback"]} == {
        "participation"
    }
    # Hold freezes the base points through the outage; participation moves them.
    b_hold = [_at(hold, "base_total_mw", t) for t in (720.0, 1380.0)]
    b_part = [_at(part, "base_total_mw", t) for t in (720.0, 1380.0)]
    assert b_hold[0] == pytest.approx(b_hold[1])
    assert b_part[0] != pytest.approx(b_part[1])


def test_deadline_miss_with_measured_latency() -> None:
    sc = make_scenario(*FAST, "options.duration_s=900", "engine.latency=measured")
    ticks = iter(float(k) * 50.0 for k in range(10**6))
    result = Simulator(sc, clock=lambda: next(ticks)).run()
    m = compute(result)
    # Every call takes 50 s of "wall time" < 60 s deadline: applied 50 s late.
    assert m["engine"]["dispatch"]["missed"] == 0
    first = result.logs.engine[0]
    assert first["applied_s"] >= 50.0
    sc = make_scenario(
        *FAST,
        "options.duration_s=900",
        "engine.latency=measured",
        "engine.deadline_s=10",
    )
    ticks = iter(float(k) * 50.0 for k in range(10**6))
    m = compute(Simulator(sc, clock=lambda: next(ticks)).run())
    assert m["engine"]["dispatch"]["missed"] == 3


@pytest.mark.parametrize("allocation", ["economic", "engine"])
def test_agc_allocations(allocation: str) -> None:
    result, m = _run(f"agc.allocation={allocation}", "options.duration_s=1800")
    assert m["disturbances"][0]["recovered_in_15min"]
    if allocation == "engine":
        reg = m["engine"]["regulate"]
        assert reg["calls"] == 30 and reg["missed"] == 0
        assert any(r["kind"] == "regulate" for r in result.logs.engine)


def test_engine_agc_outage_falls_back_to_participation() -> None:
    result, m = _run(
        "agc.allocation=engine",
        "options.duration_s=900",
        'events=["5m trip ccgt", "4m engine_outage duration=300"]',
    )
    falls = [r for r in result.logs.engine if r["kind"] == "regulate" and r["fallback"]]
    assert falls and all(r["fallback"] == "participation" for r in falls)
    assert m["engine"]["regulate"]["missed"] == len(falls)


def test_agc_off_leaves_frequency_offset() -> None:
    _, on = _run("options.duration_s=1500", "engine.period_s=900")
    _, off = _run("options.duration_s=1500", "engine.period_s=900", "agc.enabled=false")
    assert off["ace"]["rms_mw"] > on["ace"]["rms_mw"]
    assert off["reserves"]["regulation_max_up_mw"] == 0.0


def test_step_base_profile_and_logging_options() -> None:
    result, m = _run(
        "engine.base_profile=step",
        "options.duration_s=600",
        "options.log_every=3",
        "options.log_units=false",
        "network.check=none",
    )
    assert len(result.logs.system) == 50
    assert not result.logs.units and not result.logs.lines
    assert "network" not in m
    assert m["duration_s"] == pytest.approx(600.0)


def test_events_load_step_derate_scada_freeze() -> None:
    result, m = _run(
        "options.duration_s=1200",
        'events=["2m load_step d2 mw=30", "3m derate coal pmax=150", '
        '"6m scada_freeze duration=120", "8m trip peaker", "9m restore peaker"]',
    )
    assert [e["action"] for e in result.logs.events] == [
        "load_step",
        "derate",
        "scada_freeze",
        "trip",
        "restore",
    ]
    assert _at(result, "demand_mw", 200.0) > _at(result, "demand_mw", 100.0) + 20.0
    coal = [
        r["p_mw"]
        for r in result.logs.units
        if r["unit"] == "coal" and r["time_s"] > 200
    ]
    assert max(coal) <= 150.0 + 1e-6
    assert m["disturbances"][0]["unit"] == "peaker"


def test_line_trip_overload_and_islanding() -> None:
    result, m = _run(
        "options.duration_s=900",
        "network.lines.2.rating=20",
        'events=["2m line_trip l1_2", "5m line_trip l2_3", "8m line_restore l2_3"]',
    )
    assert m["network"]["overload_mwh"] > 0.0
    assert m["network"]["islanded_steps"] == 45  # minutes 5..8 at 4 s
    rows = [r for r in result.logs.lines if r["time_s"] == 400.0]
    assert all(r["islanded"] for r in rows)


def test_ufls_sheds_on_a_large_trip() -> None:
    result, m = _run(
        "options.duration_s=300",
        "system.ufls_hz=49.5",
        "system.inertia_s=1.0",
        'events=["30 trip coal"]',
    )
    assert m["cost"]["shed_mwh"] > 0.0
    assert max(r["shed_mw"] for r in result.logs.system) > 0.0


def test_replay_mode(tmp_path: Path) -> None:
    rows = []
    for k in range(0, 3601, 60):
        t = float(k)
        rows += [
            (t, "demand", "d2", 150.0 + 0.01 * t),
            (t, "demand", "d3", 100.0),
            (t, "renewable", "solar", 20.0 + 0.02 * t),
        ]
    path = write_replay_csv(tmp_path / "truth.csv", rows)
    result, m = _run("options.duration_s=1200", replay={"path": str(path)})
    assert _at(result, "demand_mw", 600.0) == pytest.approx(256.0)
    assert _at(result, "renewable_avail_mw", 600.0) == pytest.approx(32.0)
    assert m["engine"]["dispatch"]["missed"] == 0
    # Replay without profiles: the engine forecasts by persistence.
    _, m2 = _run(
        "options.duration_s=600",
        replay={"path": str(path)},
        profiles={},
        demands=[
            {"name": "d2", "bus": "b2", "profile": "x"},
            {"name": "d3", "bus": "b3", "profile": "x"},
        ],
        units=[
            u if u["name"] != "solar" else {**u, "profile": "x"}
            for u in make_scenario_units()
        ],
    )
    assert m2["engine"]["dispatch"]["calls"] == 2


def make_scenario_units() -> list[dict[str, Any]]:
    from gtopt_opsim.examples import example_scenario

    return example_scenario()["units"]


def test_outputs_written(tmp_path: Path) -> None:
    result, m = _run("options.duration_s=1500")
    files = write_outputs(result, m, tmp_path / "out")
    names = {f.name for f in files}
    assert {
        "system.parquet",
        "units.parquet",
        "engine.parquet",
        "lines.parquet",
        "events.parquet",
        "summary.json",
        "report.md",
    } <= names
    import pyarrow.parquet as pq

    tab = pq.read_table(tmp_path / "out" / "system.parquet")
    assert tab.num_rows == len(result.logs.system)
    report = (tmp_path / "out" / "report.md").read_text(encoding="utf-8")
    assert "CPS1" in report and "Disturbances" in report and "ccgt" in report


@pytest.mark.parametrize(
    ("overrides", "match"),
    [
        (("engine.kind=sced",), "needs an engine"),
        (('events=["1m trip nope"]',), "unknown unit"),
        (('events=["1m load_step nope mw=1"]',), "unknown demand"),
        (('events=["1m line_trip l1_3"]', "network.check=none"), "unknown line"),
    ],
)
def test_simulator_rejects(overrides: tuple[str, ...], match: str) -> None:
    with pytest.raises(ConfigError, match=match):
        Simulator(make_scenario(*overrides))
