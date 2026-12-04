# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Telemetry transports in the closed loop (``scada.transport``).

The example scenario runs end to end over real localhost sockets: the
simulator feeds the in-process IEC 104 station / DNP3 outstation, the
control-centre side reads the snapshots and sends the set points
through the protocol.  Fault injection checks the recovery of the
adapters and the simulator's ``hold`` / ``participation`` fallbacks.
"""

from __future__ import annotations

import json
from collections.abc import Mapping
from datetime import datetime
from pathlib import Path
from typing import Any

import pytest

from gtopt_opsim.config import ConfigError, Iec104Options, Scenario
from gtopt_opsim.main import main
from gtopt_opsim.metrics import compute
from gtopt_opsim.output import report_markdown, write_outputs
from gtopt_opsim.simulator import SimResult, Simulator
from gtopt_opsim.telemetry import (
    Dnp3Transport,
    EmulatedTransport,
    Iec104Transport,
    PointMap,
    TelemetryHealth,
    make_telemetry,
)
from gtopt_opsim.telemetry.dnp3 import STATUS_LOCAL
from gtopt_opsim.telemetry.iec104_station import Iec104Station

from .conftest import make_scenario

FAST = ("options.substep_s=0.2",)
SIGNALS = [  # sorted SCADA keys of the example scenario -> automatic IOA 1..15
    "demand:d2",
    "demand:d3",
    "freq",
    "gen_avail:solar",
    "gen_mw:ccgt",
    "gen_mw:coal",
    "gen_mw:peaker",
    "gen_mw:solar",
    "line:l1_2",
    "line:l1_3",
    "line:l2_3",
    "status:ccgt",
    "status:coal",
    "status:peaker",
    "status:solar",
]


def _scenario(transport: str, *overrides: str, **section: Any) -> Scenario:
    ov = [*FAST, f"scada.transport={json.dumps(transport)}", *overrides]
    if section:
        ov.append(f"scada.{transport}={json.dumps(section)}")
    return make_scenario(*ov)


def _run(sc: Scenario, telemetry: Any = None) -> tuple[SimResult, dict[str, Any]]:
    result = Simulator(sc, telemetry=telemetry).run()
    return result, compute(result)


@pytest.fixture(name="emulated", scope="module")
def fixture_emulated() -> dict[str, Any]:
    return compute(Simulator(make_scenario(*FAST)).run())


def _close(m: dict[str, Any], ref: dict[str, Any]) -> None:
    """Float32 telemetry leaves the metrics within a hair of the emulated run."""
    assert m["engine"]["dispatch"]["calls"] == ref["engine"]["dispatch"]["calls"]
    assert m["engine"]["fallbacks"] == 0
    assert m["cost"]["total"] == pytest.approx(ref["cost"]["total"], rel=1e-4)
    assert m["ace"]["rms_mw"] == pytest.approx(ref["ace"]["rms_mw"], rel=1e-3)
    assert m["nerc"]["cps1_pct"] == pytest.approx(ref["nerc"]["cps1_pct"], rel=1e-3)
    assert m["nerc"]["baal_exceed_minutes"] == ref["nerc"]["baal_exceed_minutes"]
    assert m["frequency"]["min_hz"] == pytest.approx(
        ref["frequency"]["min_hz"], abs=1e-4
    )
    assert len(m["disturbances"]) == len(ref["disturbances"]) == 1


# ── end to end ──────────────────────────────────────────────────────


def test_default_is_emulated_and_unchanged() -> None:
    sc = make_scenario(*FAST, "options.duration_s=300")
    sim = Simulator(sc)
    assert isinstance(sim.telemetry, EmulatedTransport)
    result = sim.run()
    assert not result.telemetry and not result.logs.telemetry
    assert "telemetry" not in compute(result)


@pytest.mark.parametrize(
    ("transport", "section"),
    [
        ("iec104", {}),
        ("iec104", {"select_before_operate": True, "time_tagged": False}),
        ("iec104", {"spontaneous": False, "command_termination": False}),
        ("dnp3", {}),
        ("dnp3", {"control": "direct_operate"}),
    ],
)
def test_closed_loop_over_protocol(
    transport: str, section: dict[str, Any], emulated: dict[str, Any]
) -> None:
    sc = _scenario(transport, **section)
    tele = make_telemetry(sc)
    result, m = _run(sc, tele)
    _close(m, emulated)
    health = m["telemetry"]
    assert health["transport"] == transport and health["connected"]
    assert health["failed_reads"] == health["errors"] == health["reconnects"] == 0
    calls = m["engine"]["dispatch"]["calls"]
    assert health["writes"] == 4 * calls  # every unit has a set-point point
    assert health["reads"] > 900  # every engine snapshot and AGC cycle
    # The field holds the last set points the engine sent (float32).
    station = tele.station if transport == "iec104" else tele.outstation
    assert station is not None and not station.errors
    last = result.calls[-1].result
    assert last is not None
    for unit, addr in tele.points.setpoints.items():
        assert station.commands[addr] == pytest.approx(last.setpoints[unit], rel=1e-6)
    assert not result.logs.telemetry


def test_partial_point_map_keeps_local_signals() -> None:
    points = {
        "measurements": {"freq": 1, "status:ccgt": 2, "gen_mw:coal": 3},
        "setpoints": {"coal": 7},
    }
    sc = _scenario("dnp3", "options.duration_s=600", points=points)
    tele = make_telemetry(sc)
    assert isinstance(tele, Dnp3Transport)
    assert tele.points.analog() == {1: "freq", 3: "gen_mw:coal"}
    assert tele.points.binary() == {2: "status:ccgt"}
    _, m = _run(sc, tele)
    assert m["telemetry"]["writes"] == m["engine"]["dispatch"]["calls"]
    assert tele.outstation is not None and set(tele.outstation.commands) == {7}


def test_external_station_serve_false() -> None:
    """``serve = false``: the adapter connects to a station it did not start."""
    station = Iec104Station(Iec104Options(), analog=range(1, 16), setpoints=[100001])
    station.start()
    try:
        sc = _scenario(
            "iec104",
            "options.duration_s=300",
            "scada.noise_hz=0",
            "scada.noise_rel=0",
            serve=False,
            port=station.port,
            points={"measurements": {"freq": 3}, "setpoints": {"coal": 100001}},
        )
        sim = Simulator(sc)
        sim.telemetry.start()
        try:
            sim.scada.record(0.0, {"freq": 50.0, "gen_mw:coal": 10.0})
            # Nothing published by the external station yet: local values.
            assert sim._measure(0.0)["freq"] == 50.0
            station.update({3: 50.5}, datetime(2026, 1, 1))
            measured = sim._measure(0.0)
            assert measured["freq"] == 50.5 and measured["gen_mw:coal"] == 10.0
        finally:
            sim.telemetry.close()
        result = Simulator(sc).run()
        assert result.telemetry["failed_reads"] == 0
        assert 100001 in station.commands
    finally:
        station.stop()


# ── fault injection ─────────────────────────────────────────────────


def test_iec104_connection_drop_recovers(emulated: dict[str, Any]) -> None:
    sc = _scenario("iec104", t1_s=1.0, t2_s=0.5)
    tele = make_telemetry(sc)
    assert isinstance(tele, Iec104Transport)
    tele.faults.drop_after_frames = 400
    _, m = _run(sc, tele)
    health = m["telemetry"]
    assert health["reconnects"] == 1 and health["errors"] == 1
    assert health["failed_reads"] == 0 and health["failed_writes"] == 0
    _close(m, emulated)


def test_dnp3_bad_crc_and_sequence_recover(emulated: dict[str, Any]) -> None:
    sc = _scenario("dnp3", response_timeout_s=0.2)
    tele = make_telemetry(sc)
    assert isinstance(tele, Dnp3Transport)
    tele.faults.bad_crc_responses = 1  # first response: bad CRC and seq + 1
    tele.faults.wrong_sequence_responses = 2  # the retry: seq + 1 again
    _, m = _run(sc, tele)
    health = m["telemetry"]
    assert health["errors"] == 2 and health["reconnects"] == 2
    assert health["failed_reads"] == 0 and "timeout" in health["last_error"]
    _close(m, emulated)


@pytest.mark.parametrize("transport", ["iec104", "dnp3"])
def test_refused_set_points_hold(transport: str) -> None:
    sc = _scenario(transport, "options.duration_s=1800")
    tele = make_telemetry(sc)
    assert isinstance(tele, Iec104Transport | Dnp3Transport)
    coal = tele.points.setpoints["coal"]
    if isinstance(tele, Iec104Transport):
        tele.faults.negative_ioas.add(coal)
    else:
        tele.faults.command_status[coal] = STATUS_LOCAL
    result, m = _run(sc, tele)
    calls = m["engine"]["dispatch"]["calls"]
    assert m["telemetry"]["rejected_writes"] == calls
    assert {r["fallback"] for r in result.logs.engine} == {"hold"}
    assert m["engine"]["fallbacks"] == calls
    assert {r["units"] for r in result.logs.telemetry} == {"coal"}
    # The coal unit never leaves its initial base point.
    coal_base = {r["base_mw"] for r in result.logs.units if r["unit"] == "coal"}
    assert len(coal_base) == 1


class _DyingIec104(Iec104Transport):
    """The station dies (process crash) at ``t = 600 s``."""

    def publish(self, t: float, values: Mapping[str, float]) -> None:
        if t >= 600.0 and self.station is not None:
            self.station.stop()
        super().publish(t, values)


@pytest.mark.parametrize("fallback", ["hold", "participation"])
def test_dead_link_stale_values_and_fallbacks(fallback: str, tmp_path: Path) -> None:
    sc = _scenario(
        "iec104",
        "options.duration_s=1200",
        f"engine.fallback={json.dumps(fallback)}",
        retries=1,
    )
    tele = make_telemetry(sc)
    assert isinstance(tele, Iec104Transport)
    dying = _DyingIec104(tele.opts, tele.points, sc.options.start_s)
    result, m = _run(sc, dying)
    health = m["telemetry"]
    assert not health["connected"] and health["failed_reads"] > 100
    # Calls at 600 s and 900 s; participation tries its own set points too.
    assert health["failed_writes"] == 4 * 2 * (2 if fallback == "participation" else 1)
    falls = [r for r in result.logs.engine if r["fallback"]]
    assert [r["time_s"] for r in falls] == [600.0, 900.0]
    assert {r["fallback"] for r in falls} == {"hold"}  # nothing can be delivered
    ops = {(r["op"], r["status"]) for r in result.logs.telemetry}
    assert ops == {("read", "failed"), ("write", "not applied")}
    assert "Connection" in result.logs.telemetry[-1]["error"]
    written = write_outputs(result, m, tmp_path)
    assert tmp_path / "telemetry.parquet" in written
    assert "Telemetry (iec104)" in report_markdown(m)


class _FirstWriteFails(EmulatedTransport):
    """Loses every first write of a step; the retry gets through."""

    def __init__(self) -> None:
        super().__init__()
        self.calls = 0

    def write_setpoints(
        self, t: float, setpoints: Mapping[str, float]
    ) -> dict[str, float | None]:
        self.calls += 1
        if self.calls % 2:
            return dict.fromkeys(setpoints)
        return super().write_setpoints(t, setpoints)


def test_participation_fallback_after_lost_delivery() -> None:
    sc = make_scenario(*FAST, "options.duration_s=900", "engine.fallback=participation")
    result, m = _run(sc, _FirstWriteFails())
    falls = {r["fallback"] for r in result.logs.engine if r["kind"] == "dispatch"}
    assert falls == {"participation"}
    assert m["engine"]["fallbacks"] == m["engine"]["dispatch"]["calls"]
    assert "telemetry" not in m  # emulated: no link counters


# ── adapters and configuration ─────────────────────────────────────


def test_emulated_transport_and_health() -> None:
    em = EmulatedTransport()
    em.start()
    assert em.read_snapshot(0.0) is None
    em.publish(0.0, {"freq": 50.0})
    assert em.read_snapshot(1.0) == {"freq": 50.0}
    assert em.write_setpoints(0.0, {"coal": 1.0}) == {"coal": 1.0}
    em.close()
    health = em.health()
    assert (health.reads, health.writes, health.connected) == (2, 1, True)
    assert TelemetryHealth("x").as_dict()["transport"] == "x"


def test_automatic_point_maps() -> None:
    sc = _scenario("iec104")
    tele = make_telemetry(sc)
    assert isinstance(tele, Iec104Transport)
    assert tele.points.measurements == {k: i + 1 for i, k in enumerate(SIGNALS)}
    assert tele.points.setpoints == {
        "coal": 100001,
        "ccgt": 100002,
        "peaker": 100003,
        "solar": 100004,
    }
    dnp = make_telemetry(_scenario("dnp3"))
    assert isinstance(dnp, Dnp3Transport)
    assert dnp.points.analog()[0] == "demand:d2"
    assert dnp.points.binary()[0] == "line:l1_2"
    assert dnp.points.setpoints["solar"] == 3
    with pytest.raises(ValueError, match="twice"):
        PointMap.build({"setpoints": {"coal": 1}}, SIGNALS, ["coal"], one_space=True)
    with pytest.raises(ConfigError, match="twice"):
        make_telemetry(_scenario("iec104", points={"setpoints": {"coal": 3}}))


def test_transports_not_started_and_non_finite_set_points() -> None:
    sc = _scenario("dnp3", retries=0)
    tele = make_telemetry(sc)
    assert isinstance(tele, Dnp3Transport)
    assert tele.read_snapshot(0.0) is None  # not started: a failed read
    assert "not started" in tele.health().last_error
    tele.start()
    try:
        out = tele.write_setpoints(0.0, {"coal": float("nan"), "nobody": 1.0})
        assert out == {"coal": None, "nobody": 1.0}
        assert tele.health().rejected_writes == 1
    finally:
        tele.close()
    i104 = make_telemetry(_scenario("iec104", retries=0))
    assert i104.read_snapshot(0.0) is None
    i104.publish(0.0, {"freq": 50.0})  # no station: nothing to feed
    i104.close()


def test_dnp3_oversized_database_is_a_config_error() -> None:
    sc = _scenario("dnp3")
    tele = make_telemetry(sc)
    assert isinstance(tele, Dnp3Transport)
    tele.points.measurements.update({f"x{i}": 100 + i for i in range(400)})
    tele._analog = tele.points.analog()
    with pytest.raises(ConfigError, match="fragment"):
        tele.start()


@pytest.mark.parametrize(
    ("overrides", "match"),
    [
        (['scada.transport="modbus"'], "scada.transport"),
        (['scada.iec104={"bogus": 1}'], "unknown key"),
        (['scada.iec104={"host": "10.0.0.5"}'], "localhost"),
        (['scada.iec104={"host": ""}'], "host"),
        (['scada.iec104={"port": 70000}'], "port"),
        (['scada.iec104={"serve": false}'], "port > 0"),
        (['scada.iec104={"common_address": 0}'], "common_address"),
        (['scada.iec104={"originator_address": 300}'], "originator"),
        (['scada.iec104={"k": 0}'], "k must"),
        (['scada.iec104={"k": 4, "w": 5}'], "w must"),
        (['scada.iec104={"t1_s": 0}'], "timers"),
        (['scada.iec104={"t2_s": 20}'], "t2 must"),
        (['scada.iec104={"retries": -1}'], "retries"),
        (['scada.iec104={"time_base": "not a date"}'], "time_base"),
        (['scada.iec104={"time_base": "1999-01-01"}'], "2000..2098"),
        (['scada.iec104={"points": []}'], "must be an object"),
        (['scada.iec104={"points": {"inputs": {}}}'], "unknown key"),
        (['scada.iec104={"points": {"setpoints": []}}'], "must be an object"),
        (['scada.iec104={"points": {"setpoints": {"coal": 0}}}'], "address"),
        (['scada.iec104={"points": {"setpoints": {"coal": true}}}'], "address"),
        (['scada.iec104={"points": {"setpoints": {"": 5}}}'], "empty"),
        (
            ['scada.iec104={"points": {"measurements": {"freq": 5}, '
             '"setpoints": {"coal": 5}}}'],
            "used twice",
        ),
        (['scada.dnp3={"master_address": 10}'], "must differ"),
        (['scada.dnp3={"outstation_address": 65520}'], "65519"),
        (['scada.dnp3={"control": "pulse"}'], "control"),
        (['scada.dnp3={"response_timeout_s": 0}'], "timeouts"),
        (['scada.dnp3={"retries": -2}'], "retries"),
        (
            ['scada.dnp3={"points": {"measurements": {"freq": 0, "demand:d2": 0}}}'],
            "used twice",
        ),
        (
            [
                'scada.transport="dnp3"',
                'scada.dnp3={"points": {"measurements": {"nope": 0}}}',
            ],
            "unknown measurement",
        ),
        (
            [
                'scada.transport="iec104"',
                'scada.iec104={"points": {"setpoints": {"nope": 9}}}',
            ],
            "unknown set-point",
        ),
    ],
)  # fmt: skip
def test_config_rejects(overrides: list[str], match: str) -> None:
    with pytest.raises(ConfigError, match=match):
        make_scenario(*overrides)


def test_config_accepts_independent_dnp3_index_spaces() -> None:
    sc = make_scenario(
        'scada.transport="dnp3"',
        'scada.dnp3={"points": {"measurements": {"freq": 0, "status:coal": 0}, '
        '"setpoints": {"coal": 0}}}',
    )
    assert sc.scada.point_map()["setpoints"] == {"coal": 0}
    assert not make_scenario().scada.point_map()


def test_cli_run_over_dnp3(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    scen = tmp_path / "s.json"
    assert main(["example", "-o", str(scen)]) == 0
    rc = main(
        [
            "run",
            str(scen),
            "-o",
            str(tmp_path / "out"),
            "--set",
            "options.duration_s=300",
            "--set",
            'scada.transport="dnp3"',
        ]
    )
    assert rc == 0
    summary = json.loads((tmp_path / "out" / "summary.json").read_text())
    assert summary["telemetry"]["transport"] == "dnp3"
    assert "Telemetry (dnp3)" in capsys.readouterr().out
