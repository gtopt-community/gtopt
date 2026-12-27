# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Window construction and the rolling driver, without a solver.

The upstream "solution" is written by hand and the solver is a fake
script, so these tests pin the bookkeeping: resampling, fixed status,
state carry-over between binding intervals, ramp units, storage
coupling, replayed measurements and the fallback on a failed solve.
"""

from __future__ import annotations

import csv
import json
import stat
import sys
from pathlib import Path
from typing import Any

import pytest
from gtopt_shared.case_reader import GtoptCase

from gtopt_sced.snapshot import SnapshotStream, Snapshot
from gtopt_sced.main import main
from gtopt_sced.sced import (
    ScedConfig,
    ScedEngine,
    regulation_bands,
    State,
    Upstream,
    build_step,
    is_free_unit,
    read_ramps,
    run,
    warm_basis_args,
    write_tables,
)
from gtopt_sced.timegrid import IntervalGrid


def _case() -> dict[str, Any]:
    return {
        "options": {"model_options": {"use_single_bus": True}},
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(4)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 4}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "t",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100},
                {"uid": 2, "name": "g2", "bus": 1, "gcost": [[20, 20, 30, 30]],
                 "capacity": 50},
                {"uid": 3, "name": "pv", "bus": 1, "gcost": 0, "capacity": 40},
            ],
            "generator_profile_array": [
                {"uid": 1, "name": "pvp", "generator": "pv",
                 "profile": [[[0.0, 0.5, 1.0, 0.5]]]},
            ],
            "demand_array": [
                {"uid": 1, "name": "d1", "bus": 1, "lmax": [[60, 80, 100, 70]]},
            ],
            "commitment_array": [
                {"uid": 1, "name": "g1_uc", "generator": "g1", "pmin": 20,
                 "ramp_up": 120, "ramp_down": 120, "min_up_time": 4,
                 "initial_status": 1, "initial_hours": 5, "must_run": False},
                {"uid": 2, "name": "g2_uc", "generator": "g2", "pmin": 5,
                 "min_down_time": 2, "initial_status": 0},
            ],
            "battery_array": [
                {"uid": 1, "name": "bat", "bus": 1, "emax": 40, "eini": 10,
                 "efin": 10, "efin_cost": 3},
            ],
        },
    }  # fmt: skip


def _stream(out: Path, cls: str, field: str, data: dict[int, list[float]]) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    with (d / f"{field}_s0_p0.csv").open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        for uid, vals in data.items():
            for b, v in enumerate(vals, start=1):
                w.writerow([1, 1, b, uid, v])


@pytest.fixture(name="upstream")
def fixture_upstream(tmp_path: Path) -> Upstream:
    case_path = tmp_path / "case.json"
    case_path.write_text(json.dumps(_case()), encoding="utf-8")
    out = tmp_path / "up"
    _stream(out, "Commitment", "status_sol", {1: [1, 1, 1, 1], 2: [0, 1, 1, 0]})
    _stream(
        out,
        "Generator",
        "generation_sol",
        {1: [60, 70, 80, 60], 2: [0, 10, 20, 0], 3: [0, 20, 40, 20]},
    )
    _stream(out, "Battery", "energy_sol", {1: [10, 20, 30, 10]})
    _stream(out, "Battery", "energy_dual", {1: [5, 6, 7, 8]})
    return Upstream(GtoptCase.load(case_path), out)


def _uc(planning: dict[str, Any], name: str) -> dict[str, Any]:
    return next(c for c in planning["system"]["commitment_array"] if c["name"] == name)


def test_config_validation() -> None:
    with pytest.raises(ValueError, match="divide 60"):
        ScedConfig(interval_minutes=7)
    with pytest.raises(ValueError, match="binding"):
        ScedConfig(horizon=3, binding=4)
    with pytest.raises(ValueError, match="steps"):
        ScedConfig(steps=0)
    with pytest.raises(ValueError, match="resample"):
        ScedConfig(resample_mode="cubic")
    with pytest.raises(ValueError, match="storage coupling"):
        ScedConfig(storage_coupling="x")
    with pytest.raises(ValueError, match="forecast correction"):
        ScedConfig(forecast_correction="x")
    with pytest.raises(ValueError, match="MW/min"):
        ScedConfig(ramps={"g": (-1.0, 1.0)})


def test_upstream_scenario_range(upstream: Upstream) -> None:
    with pytest.raises(ValueError, match="scenario index"):
        Upstream(upstream.case, upstream.results.out_dir, scenario=3)


def test_first_window_at_5_min(upstream: Upstream) -> None:
    cfg = ScedConfig(interval_minutes=5, horizon=24, ramps={"g2": (3.0, 2.0)})
    grid = IntervalGrid(30, 5, 24)  # 00:30 .. 02:30
    p = build_step(upstream, cfg, grid, State())
    sim = p["simulation"]
    assert len(sim["block_array"]) == 24
    assert sim["block_array"][0]["duration"] == pytest.approx(5 / 60)
    assert p["options"]["output_format"] == "csv"
    assert p["options"]["method"] == "monolithic"
    sys_ = p["system"]
    # Demand: 6 intervals of hour 0, 12 of hour 1, 6 of hour 2.
    lmax = sys_["demand_array"][0]["lmax"][0]
    assert lmax == [60.0] * 6 + [80.0] * 12 + [100.0] * 6
    # A field constant over the window collapses to a scalar.
    assert sys_["generator_array"][1]["gcost"][0][:18] == [20.0] * 18
    prof = sys_["generator_profile_array"][0]["profile"]
    assert len(prof) == 1 and len(prof[0][0]) == 24  # STB stays 3-D
    g1 = _uc(p, "g1_uc")
    assert g1["fixed_status"] == 1.0
    assert "min_up_time" not in g1 and "initial_hours" not in g1
    assert g1["initial_status"] == 1
    assert g1["initial_power"] == 60.0  # upstream block 0 output
    g2 = _uc(p, "g2_uc")
    assert g2["fixed_status"][0] == [0.0] * 6 + [1.0] * 18
    assert g2["ramp_up"] == 180.0 and g2["ramp_down"] == 120.0  # MW/min x 60
    bat = sys_["battery_array"][0]
    assert bat["eini"] == 10.0
    # End 02:30: midway between the ends of blocks 1 (20) and 2 (30).
    assert bat["efin"] == pytest.approx(25.0)
    assert bat["efin_cost"] == 7.0  # upstream dual of the block holding the end


def test_ramp_only_commitment_and_state(upstream: Upstream) -> None:
    cfg = ScedConfig(
        interval_minutes=1,
        horizon=10,
        ramps={"pv": (5.0, 5.0)},
        storage_coupling="target",
    )
    state = State(power={"pv": 12.5, "g1": 61.0}, status={"g2_uc": 1.0})
    state.level[("Battery", "bat")] = 11.0
    p = build_step(upstream, cfg, IntervalGrid(60, 1, 10), state)
    extra = _uc(p, "pv__sced_ramp")
    assert extra["must_run"] and extra["relax"]
    assert extra["ramp_up"] == 300.0
    assert extra["startup_ramp"] == 0.0
    assert extra["initial_power"] == 12.5
    assert extra["uid"] == 3
    assert _uc(p, "g1_uc")["initial_power"] == 61.0
    assert _uc(p, "g2_uc")["initial_status"] == 1.0
    bat = p["system"]["battery_array"][0]
    assert bat["eini"] == 11.0
    assert "efin_cost" not in bat  # hard target
    free = build_step(
        upstream,
        ScedConfig(interval_minutes=1, horizon=10, storage_coupling="free"),
        IntervalGrid(60, 1, 10),
        State(),
    )
    fb = free["system"]["battery_array"][0]
    assert "efin" not in fb and fb["eini"] == pytest.approx(10.0)


def test_snapshot_overrides_binding_interval(upstream: Upstream) -> None:
    snap = Snapshot(60.0, demand={"d1": 90.0}, gen_avail={"pv": 10.0, "g1": 50.0})
    p = build_step(
        upstream,
        ScedConfig(interval_minutes=15, horizon=4, forecast_correction="persist"),
        IntervalGrid(60, 15, 4),
        State(),
        snap,
    )
    sys_ = p["system"]
    assert sys_["demand_array"][0]["lmax"] == 90.0  # 80 + 10 persisted
    # 0.5 forecast, 0.25 measured: the persisted error makes it constant.
    assert sys_["generator_profile_array"][0]["profile"] == 0.25
    assert sys_["generator_array"][0]["pmax"] == 50.0
    p2 = build_step(
        upstream,
        ScedConfig(interval_minutes=15, horizon=4),
        IntervalGrid(60, 15, 4),
        State(),
        Snapshot(60.0, demand={"d1": 90.0}),
    )
    assert p2["system"]["demand_array"][0]["lmax"] == [[90.0, 80.0, 80.0, 80.0]]


@pytest.mark.parametrize(
    ("snap", "match"),
    [
        (Snapshot(0.0, demand={"zz": 1.0}), "no demand"),
        (Snapshot(0.0, gen_avail={"zz": 1.0}), "no generator"),
    ],
)
def test_snapshot_unknown_names(upstream: Upstream, snap: Snapshot, match: str) -> None:
    with pytest.raises(ValueError, match=match):
        build_step(upstream, ScedConfig(), IntervalGrid(0, 5, 12), State(), snap)


def test_window_beyond_upstream_horizon(upstream: Upstream) -> None:
    with pytest.raises(ValueError, match="beyond the upstream horizon"):
        build_step(upstream, ScedConfig(), IntervalGrid(200, 5, 12), State())
    with pytest.raises(ValueError, match="no generator named"):
        build_step(
            upstream,
            ScedConfig(ramps={"nope": (1.0, 1.0)}),
            IntervalGrid(0, 5, 12),
            State(),
        )


FAKE = r"""
import csv, json, pathlib, sys
case = json.loads(pathlib.Path(sys.argv[1]).read_text())
out = pathlib.Path(sys.argv[3]); out.mkdir(parents=True, exist_ok=True)
calls = pathlib.Path(sys.argv[1]).parent.parent / "calls"
n = int(calls.read_text()) if calls.exists() else 0
calls.write_text(str(n + 1))
fail = n == 1
with open(out / "solution.csv", "w") as fh:
    fh.write("scene,phase,status,status_name,obj_value,solve_time_s\n")
    fh.write(f"0,0,{-1 if fail else 0},{'infeasible' if fail else 'optimal'},{n},0.01\n")
nb = len(case["simulation"]["block_array"])
def put(cls, field, rows):
    d = out / cls; d.mkdir(exist_ok=True)
    with open(d / f"{field}_s0_p0.csv", "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(["scenario","stage","block","uid","value"])
        for uid, val in rows:
            for b in range(1, nb + 1):
                w.writerow([1, 1, b, uid, val(b)])
sysm = case["system"]
put("Generator", "generation_sol",
    [(g["uid"], lambda b, u=g["uid"]: 100 * n + 10 * u + b) for g in sysm["generator_array"]])
put("Bus", "balance_dual", [(1, lambda b: 20 + b)])
put("Commitment", "status_sol", [(c["uid"], lambda b: 1) for c in sysm["commitment_array"]])
put("Demand", "fail_sol", [(1, lambda b: 0.5)])
put("Battery", "energy_sol", [(1, lambda b: 10 + n + b)])
"""


def _fake_gtopt(tmp_path: Path) -> str:
    script = tmp_path / "fake_gtopt.py"
    script.write_text(FAKE, encoding="utf-8")
    wrapper = tmp_path / "fake_gtopt"
    wrapper.write_text(
        f'#!/bin/sh\nexec "{sys.executable}" "{script}" "$@"\n', encoding="utf-8"
    )
    wrapper.chmod(wrapper.stat().st_mode | stat.S_IEXEC)
    return str(wrapper)


def test_rolling_state_and_fallback(upstream: Upstream, tmp_path: Path) -> None:
    exe = _fake_gtopt(tmp_path)
    cfg = ScedConfig(interval_minutes=5, horizon=6, binding=2, steps=3)
    tables = run(upstream, cfg, tmp_path / "work", exe)
    iv = tables["intervals"]
    assert [r["minute"] for r in iv] == [0, 5, 10, 15, 20, 25]
    assert [r["fallback"] for r in iv] == [0, 0, 1, 1, 0, 0]
    disp = {(r["minute"], r["generator"]): r["mw"] for r in tables["dispatch"]}
    assert disp[(0, "g1")] == 11.0 and disp[(5, "g1")] == 12.0
    # The failed step holds the last good setpoints.
    assert disp[(10, "g1")] == 12.0 and disp[(15, "g1")] == 12.0
    assert disp[(20, "g1")] == 211.0
    # Step 2 started from the binding end of step 0 (block 2 = 12 MW).
    step2 = json.loads((tmp_path / "work" / "step_00002" / "sced.json").read_text())
    assert _uc(step2, "g1_uc")["initial_power"] == 12.0
    assert step2["system"]["battery_array"][0]["eini"] == 12.0
    lmp = [r for r in tables["lmp"] if r["minute"] == 5]
    assert lmp == [{"minute": 5, "bus": "b1", "lmp": 22.0}]
    assert iv[0]["fail_mw"] == 0.5
    paths = write_tables(tables, tmp_path / "res")
    assert sorted(p.name for p in paths) == [
        "dispatch.csv",
        "intervals.csv",
        "lmp.csv",
        "storage.csv",
    ]


def test_rolling_with_replay(upstream: Upstream, tmp_path: Path) -> None:
    replay = tmp_path / "r.csv"
    replay.write_text("minute,kind,name,value\n0,demand,d1,55\n", encoding="utf-8")
    exe = _fake_gtopt(tmp_path)
    cfg = ScedConfig(interval_minutes=15, horizon=4, steps=1)
    run(upstream, cfg, tmp_path / "w", exe, SnapshotStream(replay))
    p = json.loads((tmp_path / "w" / "step_00000" / "sced.json").read_text())
    assert p["system"]["demand_array"][0]["lmax"] == [[55.0, 60.0, 60.0, 60.0]]


def test_warm_basis_args(tmp_path: Path) -> None:
    assert not warm_basis_args(tmp_path / "w", False)
    stale = tmp_path / "w" / "rolling_basis.bin"
    stale.parent.mkdir()
    stale.write_bytes(b"old")
    args = warm_basis_args(tmp_path / "w", True)
    assert not stale.exists()  # a stale basis never seeds a new run
    assert args[1].endswith("rolling_basis.bin")
    assert "root_basis_cache_refresh=true" in args[3]
    assert args[5].endswith("root_basis_cache_algorithm=dual")


def test_read_ramps_units(tmp_path: Path) -> None:
    f = tmp_path / "r.csv"
    f.write_text("name,ramp_up,ramp_down\ng1,120,\ng2,60,30\n", encoding="utf-8")
    assert read_ramps(f, "mw_per_h") == {"g1": (2.0, 2.0), "g2": (1.0, 0.5)}
    assert read_ramps(f)["g2"] == (60.0, 30.0)
    with pytest.raises(ValueError, match="ramp unit"):
        read_ramps(f, "mw_per_s")


def test_cli_sced_and_agc(upstream: Upstream, tmp_path: Path) -> None:
    exe = _fake_gtopt(tmp_path)
    case = upstream.case.case_dir / "case.json"
    out = tmp_path / "cli"
    rc = main(
        [
            "sced",
            str(case),
            "--upstream-out",
            str(upstream.results.out_dir),
            "--interval-minutes",
            "5",
            "--horizon",
            "4",
            "--steps",
            "2",
            "--out",
            str(out),
            "--gtopt",
            exe,
            "--solver",
            "highs",
            "--warm-basis",
            "--set",
            "model_options.demand_fail_cost=500",
        ]
    )
    assert rc == 3  # the fake fails its second call -> one fallback
    assert (out / "dispatch.csv").exists()
    log = (out / "steps" / "step_00000" / "gtopt.log").read_text()
    assert log == ""
    units = tmp_path / "units.csv"
    units.write_text(
        "name,reg_up,reg_down,ramp_mw_min,offer\ng1,5,5,2,10\n", encoding="utf-8"
    )
    replay = tmp_path / "ace.csv"
    replay.write_text(
        "minute,kind,name,value\n0,ace,a,-1\n1,ace,a,0.5\n2,demand,d1,3\n",
        encoding="utf-8",
    )
    agc_out = tmp_path / "agc.csv"
    rc = main(
        [
            "agc",
            "--sced-out",
            str(out),
            "--units",
            str(units),
            "--snapshots",
            str(replay),
            "--out",
            str(agc_out),
        ]
    )
    assert rc == 0
    rows = list(csv.DictReader(agc_out.open(encoding="utf-8")))
    assert [r["unit"] for r in rows] == ["g1", "__area__", "g1", "__area__"]
    assert float(rows[0]["regulation"]) == pytest.approx(1.0)


def test_cli_errors(
    upstream: Upstream, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import gtopt_sced.main as cli  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(cli, "find_gtopt_binary", lambda: None)
    case = upstream.case.case_dir / "case.json"
    args = ["sced", str(case), "--upstream-out", "x", "--out", str(tmp_path / "o")]
    assert main(["-v", *args]) == 1
    assert main([*args, "--gtopt", "/bin/true", "--horizon", "0"]) == 1
    sced_out = tmp_path / "s"
    sced_out.mkdir()
    (sced_out / "dispatch.csv").write_text(
        "minute,generator,mw\n0,g1,10\n", encoding="utf-8"
    )
    (sced_out / "lmp.csv").write_text("minute,bus,lmp\n0,b1,20\n", encoding="utf-8")
    units = tmp_path / "u.csv"
    units.write_text("name,reg_up,reg_down,ramp_mw_min\nzz,1,1,1\n", encoding="utf-8")
    replay = tmp_path / "r.csv"
    replay.write_text("minute,kind,name,value\n0,demand,d,1\n", encoding="utf-8")
    agc = ["agc", "--sced-out", str(sced_out), "--units", str(units), "--snapshots"]
    assert main([*agc, str(replay), "--out", str(tmp_path / "a.csv")]) == 1
    units.write_text("name,reg_up,reg_down,ramp_mw_min\ng1,1,1,1\n", encoding="utf-8")
    assert main([*agc, str(replay), "--out", str(tmp_path / "a.csv")]) == 1  # no ace


def test_snapshot_telemetry_trip_and_offer(upstream: Upstream) -> None:
    snap = Snapshot(
        60.0,
        gen_mw={"g1": 66.0, "pv": 9.0},
        status={"g2": 0.0, "g1": 1.0},
        offer={"g1": 12.5},
    )
    cfg = ScedConfig(interval_minutes=5, horizon=6, ramps={"g2": (1.0, 1.0)})
    p = build_step(upstream, cfg, IntervalGrid(60, 5, 6), State(), snap)
    g1 = _uc(p, "g1_uc")
    assert g1["initial_power"] == 66.0  # telemetry wins over the upstream
    g2 = _uc(p, "g2_uc")
    assert g2["fixed_status"] == 0.0 and g2["initial_power"] == 0.0
    gens = {g["name"]: g for g in p["system"]["generator_array"]}
    assert gens["g2"]["pmax"] == 0.0
    assert gens["g1"]["gcost"] == 12.5
    # A tripped unit gets no ramp-only commitment.
    p2 = build_step(
        upstream,
        ScedConfig(ramps={"pv": (1.0, 1.0)}),
        IntervalGrid(0, 5, 12),
        State(),
        Snapshot(0.0, status={"pv": 0.0}),
    )
    names = [c["name"] for c in p2["system"]["commitment_array"]]
    assert "pv__sced_ramp" not in names
    for bad in (Snapshot(0.0, offer={"zz": 1.0}), Snapshot(0.0, status={"zz": 0.0})):
        with pytest.raises(ValueError, match="unknown generator"):
            build_step(upstream, ScedConfig(), IntervalGrid(0, 5, 12), State(), bad)


def test_snapshot_json_roundtrip() -> None:
    snap = Snapshot(5.0, demand={"d1": 10.0}, ace={"a": -1.0}, offer={"g": 3.0})
    data = snap.to_json()
    assert data == {
        "minute": 5.0,
        "demand": {"d1": 10.0},
        "offer": {"g": 3.0},
        "ace": {"a": -1.0},
    }
    assert Snapshot.from_json(json.loads(json.dumps(data))) == snap
    with pytest.raises(ValueError, match="unknown keys"):
        Snapshot.from_json({"minute": 0, "breakers": {}})
    with pytest.raises(ValueError, match="non-finite"):
        Snapshot.from_json({"minute": 0, "demand": {"d": "inf"}})


def test_regulation_bands() -> None:
    planning = {
        "system": {
            "generator_array": [
                {"uid": 1, "name": "a", "pmax": [[100.0, 90.0]]},
                {"uid": 2, "name": "b", "capacity": 50.0},
                {"uid": 3, "name": "c", "pmax": 30.0},
            ],
            "commitment_array": [
                {"generator": "a", "pmin": 20, "ramp_up": 60, "ramp_down": 120},
                {"generator": 2, "fixed_status": [[0.0, 1.0]]},
                {"generator": "c"},
                {"generator": "zz"},
            ],
        }
    }
    bands = regulation_bands(planning, {"a": 97.0, "b": 0.0, "c": 10.0}, 5)
    assert bands["a"] == (pytest.approx(3.0), pytest.approx(10.0))
    assert bands["b"] == (0.0, 0.0)  # offline
    assert bands["c"] == (20.0, 10.0)  # no ramp: headroom only


def test_engine_fixed_snapshots(upstream: Upstream, tmp_path: Path) -> None:
    """The engine API on fixed snapshots: result JSON and state carry."""
    engine = ScedEngine(
        upstream,
        ScedConfig(interval_minutes=5, horizon=3),
        tmp_path / "e",
        _fake_gtopt(tmp_path),
    )
    first = engine.dispatch(0.0, Snapshot(0.0, gen_mw={"g1": 50.0}))
    assert not first.fallback
    assert first.base_points["g1"] == 11.0
    assert first.prices == {"b1": 21.0}
    out = first.to_json()
    assert out["base_points"]["g1"] == 11.0
    assert set(out["bands"]["g1"]) == {"up", "down"}
    assert out["advisory"]["dispatch"]["g1"] == [11.0, 12.0, 13.0]
    assert out["storage"] == {"Battery:bat": 11.0}
    json.dumps(out)  # serialisable
    failed = engine.dispatch(5.0)  # the fake fails its 2nd call
    assert failed.fallback and failed.base_points["g1"] == 11.0
    assert failed.bands["g1"] == (0.0, 0.0)
    assert failed.prices == {"b1": 21.0}
    third = engine.dispatch(10.0)
    assert third.base_points["g1"] == 211.0
    step = json.loads((tmp_path / "e" / "step_00002" / "sced.json").read_text())
    assert _uc(step, "g1_uc")["initial_power"] == 11.0


def test_variable_granularity_window(upstream: Upstream) -> None:
    cfg = ScedConfig(interval_minutes=5, horizon=12, far_minutes=15, far_count=4)
    p = build_step(upstream, cfg, IntervalGrid(60, 5, 12, 15, 4), State())
    durs = [b["duration"] for b in p["simulation"]["block_array"]]
    assert durs == pytest.approx([5 / 60] * 12 + [0.25] * 4)
    assert p["simulation"]["stage_array"][0]["count_block"] == 16
    lmax = p["system"]["demand_array"][0]["lmax"][0]
    assert lmax == [80.0] * 12 + [100.0] * 4
    with pytest.raises(ValueError, match="divide 60"):
        ScedConfig(far_minutes=7, far_count=2)


def test_is_free_unit() -> None:
    fast = {"min_up_time": 0.5, "min_down_time": 1.0}
    slow = {"min_up_time": 4.0}
    assert not is_free_unit(fast, ScedConfig())
    assert is_free_unit(fast, ScedConfig(recommit="fast"))
    assert not is_free_unit(slow, ScedConfig(recommit="fast"))
    assert is_free_unit(slow, ScedConfig(recommit="fast", fast_start_hours=4))
    assert is_free_unit(slow, ScedConfig(recommit="all"))
    assert is_free_unit({}, ScedConfig(recommit="fast"))
    typed = {**fast, "cold_min_up_time": 4.0}
    assert not is_free_unit(typed, ScedConfig(recommit="fast"))
    assert not is_free_unit({"fast_start": False}, ScedConfig(recommit="fast"))
    assert is_free_unit({**slow, "fast_start": True}, ScedConfig(recommit="fast"))
    with pytest.raises(ValueError, match="recommit"):
        ScedConfig(recommit="sometimes")


def test_recommit_window_keeps_uc_rows(upstream: Upstream) -> None:
    """A free unit keeps its status decision; the others stay fixed."""
    cfg = ScedConfig(recommit="fast", fast_start_hours=2.0, horizon=3)
    p = build_step(upstream, cfg, IntervalGrid(0, 5, 3), State())
    free = _uc(p, "g2_uc")
    assert "fixed_status" not in free
    assert free["relax"] is False
    assert free["initial_hours"] == 1.0e3
    assert free["min_down_time"] == 2
    fixed = _uc(p, "g1_uc")
    assert fixed["fixed_status"] == 1.0
    assert fixed["relax"] is True
    assert "min_up_time" not in fixed


def test_plan_overrides_upstream_status(upstream: Upstream) -> None:
    """A re-commitment decision replaces the upstream status it covers."""
    state = State(plan={"g2_uc": [(0.0, 10.0 / 60.0, 1.0)]})
    p = build_step(upstream, ScedConfig(horizon=3), IntervalGrid(0, 5, 3), state)
    # Upstream g2 is off in hour 0; the plan turns the first two on.
    assert _uc(p, "g2_uc")["fixed_status"] == [[1.0, 1.0, 0.0]]


def test_recommit_on_shortfall(upstream: Upstream, tmp_path: Path) -> None:
    """Tiered scheme: LP first, fast-start MIP only on a shortfall."""
    cfg = ScedConfig(
        horizon=3,
        recommit_on_shortfall=True,
        shortfall_mw=0.1,
        fast_start_hours=2.0,
    )
    engine = ScedEngine(upstream, cfg, tmp_path / "e", _fake_gtopt(tmp_path))
    # Call 0 (LP) leaves 0.5 MW unserved; call 1 (MIP) fails -> LP kept.
    first = engine.dispatch(0.0)
    assert not first.fallback and not first.recommitted
    assert first.base_points["g1"] == 11.0
    assert (tmp_path / "e" / "step_00000_recommit" / "sced.json").exists()
    assert "g2_uc" not in engine.state.plan
    # Call 2 (LP) short again; call 3 (MIP) succeeds and is applied.
    second = engine.dispatch(5.0)
    assert second.recommitted and second.to_json()["recommitted"]
    assert second.base_points["g1"] == 311.0
    mip = json.loads((tmp_path / "e" / "step_00001_recommit" / "sced.json").read_text())
    assert "fixed_status" not in _uc(mip, "g2_uc")
    assert "fixed_status" in _uc(mip, "g1_uc")
    plan = engine.state.plan["g2_uc"]
    assert [u for *_, u in plan] == [1.0, 1.0, 1.0]
    assert plan[0][0] == pytest.approx(5.0 / 60.0)
    # The next LP window honours the decision (upstream says off).
    engine.dispatch(10.0)
    nxt = json.loads((tmp_path / "e" / "step_00002" / "sced.json").read_text())
    assert _uc(nxt, "g2_uc")["fixed_status"] == [[1.0, 1.0, 0.0]]


def test_recommit_off_without_shortfall(upstream: Upstream, tmp_path: Path) -> None:
    cfg = ScedConfig(horizon=3, recommit_on_shortfall=True, shortfall_mw=1.0)
    engine = ScedEngine(upstream, cfg, tmp_path / "e", _fake_gtopt(tmp_path))
    assert not engine.dispatch(0.0).recommitted
    assert not list((tmp_path / "e").glob("*_recommit"))


def test_initial_power_follows_resample_mode(upstream: Upstream) -> None:
    """At 01:00 the step rule takes hour 0 (60); linear interpolates (65)."""
    grid = IntervalGrid(60, 5, 3)
    step = build_step(upstream, ScedConfig(horizon=3), grid, State())
    lin = build_step(
        upstream, ScedConfig(horizon=3, resample_mode="linear"), grid, State()
    )
    assert _uc(step, "g1_uc")["initial_power"] == 60.0
    assert _uc(lin, "g1_uc")["initial_power"] == pytest.approx(65.0)


def test_unresampled_block_field_rejected(upstream: Upstream) -> None:
    """A per-block field the window does not resample is an error."""
    upstream.case.planning["system"]["bus_array"][0]["voltage"] = [[1, 1, 1, 1]]
    with pytest.raises(ValueError, match=r"bus_array\[0\]\.voltage"):
        build_step(upstream, ScedConfig(horizon=3), IntervalGrid(0, 5, 3), State())


def test_qload_resampled(upstream: Upstream) -> None:
    upstream.case.planning["system"]["demand_array"][0]["qload"] = [[6, 8, 10, 7]]
    p = build_step(upstream, ScedConfig(horizon=3), IntervalGrid(0, 5, 3), State())
    assert p["system"]["demand_array"][0]["qload"] == 6.0


def test_pinned_status_ramps_only_at_transitions(upstream: Upstream) -> None:
    """Relaxed pinned units get SU / SD only where the schedule switches."""
    p = build_step(upstream, ScedConfig(horizon=4), IntervalGrid(50, 5, 4), State())
    g2 = _uc(p, "g2_uc")  # upstream: off in hour 0, on in hour 1
    assert g2["relax"] is True
    assert g2["fixed_status"] == [[0.0, 0.0, 1.0, 1.0]]
    assert g2["startup_ramp"] == [[0.0, 0.0, 50.0, 0.0]]  # capacity
    assert g2["shutdown_ramp"] == 0.0
    g1 = _uc(p, "g1_uc")  # always on: no start, no stop
    assert g1["startup_ramp"] == 0.0 and g1["shutdown_ramp"] == 0.0
