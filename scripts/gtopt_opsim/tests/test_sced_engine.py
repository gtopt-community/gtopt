# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The gtopt_sced adapter: mapping logic on a fake package, then the real engine.

The real-engine test needs the ``gtopt_sced`` package (branch
``feat/subhourly-dispatch``), its ``cases/sced_3b_solar`` case and the
compiled gtopt (``GTOPT_BIN`` / the in-tree build); it is skipped
otherwise.
"""

from __future__ import annotations

import os
import shutil
import sys
import types
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from gtopt_opsim.config import EngineOptions, scenario_from_dict
from gtopt_opsim.engine import EngineAdapter, EngineSnapshot
from gtopt_opsim.examples import example_scenario
from gtopt_opsim.metrics import compute
from gtopt_opsim.sced_engine import ScedEngine, sced_available
from gtopt_opsim.simulator import Simulator

REPO = Path(__file__).resolve().parents[3]
CASE = REPO / "cases" / "sced_3b_solar" / "sced_3b_solar.json"


# ── fake gtopt_sced (the published interface, design doc section 6.1) ─────


@dataclass
class _Result:
    status: str = "optimal"
    fallback: bool = False
    base_points: dict[str, float] = field(default_factory=dict)
    bands: dict[str, tuple[float, float]] = field(default_factory=dict)
    prices: dict[str, float] = field(default_factory=dict)
    obj: float = 1.0
    solve_s: float = 0.01
    wall_s: float = 0.02


@pytest.fixture(name="fake_sced")
def fixture_fake_sced(monkeypatch: pytest.MonkeyPatch) -> dict[str, Any]:
    calls: dict[str, Any] = {"dispatch": [], "status": "optimal"}

    @dataclass
    class ScedConfig:
        interval_minutes: int = 5
        horizon: int = 12
        binding: int = 1
        warm_basis: bool = False

    class Upstream:
        def __init__(self, case: Any, out: Any) -> None:
            self.case, self.out = case, out

    class ScedEngine:  # noqa: D401 - fake of gtopt_sced.sced.ScedEngine
        def __init__(self, up: Any, cfg: Any, work: Path, exe: str) -> None:
            calls["init"] = (up, cfg, work, exe)

        def dispatch(self, minute: float, snap: Any) -> _Result:
            calls["dispatch"].append((minute, snap))
            bad = calls["status"] != "optimal"
            return _Result(
                status=calls["status"],
                fallback=bad,
                base_points={"coal": 150.0, "ccgt": 60.0, "peaker": 0.0, "solar": 40.0},
                bands={"coal": (7.5, 7.5), "ccgt": (20.0, 20.0), "peaker": (0.0, 0.0)},
                prices={"b1": 20.0, "b2": 45.0},
            )

    @dataclass
    class AgcUnit:
        name: str
        base: float
        current: float
        reg_up: float
        reg_down: float
        ramp: float
        offer: float = 0.0
        price: float = 0.0
        online: bool = True

    @dataclass
    class AgcResult:
        moves: dict[str, float]
        unserved: float = 0.0
        cost: float = 0.0

        def setpoints(self, units: Any) -> dict[str, float]:
            return {u.name: u.current + self.moves.get(u.name, 0.0) for u in units}

    def units_from_dispatch(base, bands, ramps, offers, price, current=None):  # type: ignore[no-untyped-def]
        calls["units"] = (base, bands, ramps, offers, price)
        return [
            AgcUnit(
                n,
                b,
                (current or {}).get(n, b),
                bands[n][0],
                bands[n][1],
                ramps[n],
                offers[n],
                price[n],
                online=bands[n][0] > 0 or bands[n][1] > 0,
            )
            for n, b in sorted(base.items())
        ]

    def allocate(units: Any, need: float, minutes: float, mode: str) -> AgcResult:
        calls["agc"] = (need, minutes, mode)
        first = next(u for u in units if u.online)
        return AgcResult(moves={first.name: need})

    @dataclass
    class Snapshot:
        minute: float
        demand: dict[str, float] = field(default_factory=dict)
        gen_avail: dict[str, float] = field(default_factory=dict)
        gen_mw: dict[str, float] = field(default_factory=dict)
        status: dict[str, float] = field(default_factory=dict)
        offer: dict[str, float] = field(default_factory=dict)
        ace: dict[str, float] = field(default_factory=dict)

    class GtoptCase:
        @staticmethod
        def load(path: Any) -> str:
            return f"case:{path}"

    pkg = types.ModuleType("gtopt_sced")
    mods: dict[str, dict[str, Any]] = {
        "gtopt_sced.sced": {
            "ScedConfig": ScedConfig,
            "Upstream": Upstream,
            "ScedEngine": ScedEngine,
        },
        "gtopt_sced.agc": {
            "AgcUnit": AgcUnit,
            "allocate": allocate,
            "units_from_dispatch": units_from_dispatch,
        },
        "gtopt_sced.snapshot": {"Snapshot": Snapshot},
        "gtopt_shared.case_reader": {"GtoptCase": GtoptCase},
    }
    monkeypatch.setitem(sys.modules, "gtopt_sced", pkg)
    for name, attrs in mods.items():
        mod = types.ModuleType(name)
        for k, v in attrs.items():
            setattr(mod, k, v)
        monkeypatch.setitem(sys.modules, name, mod)
        if name.startswith("gtopt_sced."):
            setattr(pkg, name.split(".")[1], mod)
    calls["Snapshot"] = Snapshot
    return calls


def _engine(tmp_path: Path, **kw: Any) -> ScedEngine:
    units = scenario_from_dict(example_scenario()).units
    return ScedEngine(
        "case.json", "up", tmp_path, "gtopt", units, interval_minutes=5, horizon=6, **kw
    )


def test_fake_dispatch_mapping(fake_sced: dict[str, Any], tmp_path: Path) -> None:
    assert sced_available()
    eng = _engine(tmp_path)
    up, cfg, work, exe = fake_sced["init"]
    assert up.case == "case:case.json" and (cfg.interval_minutes, cfg.horizon) == (5, 6)
    assert cfg.binding == 1 and work == tmp_path and exe == "gtopt"
    snap = EngineSnapshot(
        time_s=0.0,
        minute=390.0,
        period_s=300.0,
        gen_avail={"solar": 40.0},
        demand={"d2": 200.0},
        gen_mw={"coal": 151.0},
        ace={"area": -2.0},
    )
    res = eng.dispatch(snap)
    minute, sent = fake_sced["dispatch"][0]
    assert minute == 390.0
    assert isinstance(sent, fake_sced["Snapshot"])
    assert (
        sent.demand == {"d2": 200.0} and sent.ace == {"area": -2.0} and sent.offer == {}
    )
    assert res.setpoints["coal"] == 150.0
    assert res.setpoints["solar"] == 160.0  # not curtailed -> cap at pmax
    assert res.prices == {"b1": 20.0, "b2": 45.0}
    assert res.reg_up["ccgt"] == 20.0 and res.reg_up["solar"] == 0.0  # engine bands
    assert res.pf["ccgt"] == 2.0 and res.info["obj"] == 1.0
    snap.gen_avail["solar"] = 80.0  # SCED kept 40 of 80 MW: curtailment cap
    assert eng.dispatch(snap).setpoints["solar"] == 40.0
    fake_sced["status"] = "infeasible"
    bad = eng.dispatch(snap)
    assert bad.status == "infeasible" and not bad.setpoints
    rec = EngineAdapter(eng, EngineOptions()).call("dispatch", snap)
    assert rec.missed


@pytest.mark.parametrize(
    ("source", "ccgt_up", "coal_up"),
    [("scenario", 15.0, 5.0), ("min", 15.0, 5.0), ("engine", 20.0, 7.5)],
)
def test_band_sources_and_offers(
    fake_sced: dict[str, Any],
    tmp_path: Path,
    source: str,
    ccgt_up: float,
    coal_up: float,
) -> None:
    eng = _engine(tmp_path, band_source=source, send_offers=True)
    snap = EngineSnapshot(
        time_s=0.0, minute=0.0, period_s=300.0, gen_mw={"coal": 100.0}
    )
    res = eng.dispatch(snap)
    assert res.reg_up["ccgt"] == ccgt_up and res.reg_up["coal"] == coal_up
    sent = fake_sced["dispatch"][-1][1]
    assert sent.offer["coal"] == pytest.approx(20.0 + 2.0 * 0.01 * 100.0)
    assert "solar" not in sent.offer
    with pytest.raises(ValueError, match="band_source"):
        _engine(tmp_path, band_source="x")


@pytest.mark.parametrize("mode", ["telemetry", "consistent", "none"])
def test_gen_mw_modes(fake_sced: dict[str, Any], tmp_path: Path, mode: str) -> None:
    eng = _engine(tmp_path, gen_mw_mode=mode)
    gen = {"coal": 151.0, "ccgt": 44.5, "peaker": 3.0, "solar": 20.0}
    snap = EngineSnapshot(time_s=0.0, minute=390.0, period_s=300.0, gen_mw=gen)
    eng.dispatch(snap)
    eng.dispatch(snap)
    first = fake_sced["dispatch"][0][1].gen_mw
    second = fake_sced["dispatch"][1][1].gen_mw
    if mode == "telemetry":
        assert first == second == gen
    elif mode == "none":
        assert first == second == {}
    else:
        # First window: only the renewables; then the units the previous
        # optimal window had on (the fake puts the peaker at 0 MW).
        assert first == {"solar": 20.0}
        assert second == {"coal": 151.0, "ccgt": 44.5, "solar": 20.0}
    assert snap.gen_mw == gen  # the simulator's snapshot is not changed
    with pytest.raises(ValueError, match="gen_mw_mode"):
        _engine(tmp_path, gen_mw_mode="x")


def test_consistent_keeps_state_after_failure(
    fake_sced: dict[str, Any], tmp_path: Path
) -> None:
    eng = _engine(tmp_path)
    snap = EngineSnapshot(
        time_s=0.0, minute=0.0, period_s=300.0, gen_mw={"coal": 120.0}
    )
    eng.dispatch(snap)
    fake_sced["status"] = "error"
    eng.dispatch(snap)  # a failed window does not change the on set
    fake_sced["status"] = "optimal"
    eng.dispatch(snap)
    assert fake_sced["dispatch"][-1][1].gen_mw == {"coal": 120.0}


def test_fake_regulate(fake_sced: dict[str, Any], tmp_path: Path) -> None:
    eng = _engine(tmp_path)
    snap = EngineSnapshot(
        time_s=0.0,
        minute=0.0,
        period_s=60.0,
        base={"coal": 150.0, "ccgt": 60.0},
        gen_mw={"coal": 152.0, "ccgt": 60.0},
        reg_up={"coal": 5.0, "ccgt": 15.0},
        reg_down={"coal": 5.0, "ccgt": 15.0},
        status={"coal": 1.0, "ccgt": 1.0},
        prices={"b1": 20.0},
        need_mw=10.0,
    )
    res = eng.regulate(snap)
    need, minutes, mode = fake_sced["agc"]
    assert need == pytest.approx(8.0)  # 10 wanted, 2 already deployed
    assert minutes == 1.0 and mode == "economic"
    # The fake moves the first unit (ccgt); coal keeps its 2 MW above base.
    assert res.regulation["ccgt"] == pytest.approx(8.0)
    assert res.regulation["coal"] == pytest.approx(2.0)
    _base, _bands, ramps, offers, price = fake_sced["units"]
    assert ramps["coal"] == 1.5 and price == {"coal": 20.0, "ccgt": 0.0}
    assert offers["ccgt"] == pytest.approx(45.0 + 2.0 * 0.02 * 60.0)


def test_missing_package(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    for mod in (
        "gtopt_sced",
        "gtopt_sced.agc",
        "gtopt_sced.sced",
        "gtopt_sced.snapshot",
    ):
        monkeypatch.setitem(sys.modules, mod, None)
    assert not sced_available()
    with pytest.raises(RuntimeError, match="gtopt_sced"):
        _engine(tmp_path)


# ── real engine ──────────────────────────────────────────────────────


def _gtopt_bin() -> str | None:
    exe = os.environ.get("GTOPT_BIN") or shutil.which("gtopt")
    return exe if exe and Path(exe).exists() else None


@pytest.mark.integration
@pytest.mark.skipif(not sced_available(), reason="gtopt_sced not available")
@pytest.mark.skipif(not CASE.exists(), reason="cases/sced_3b_solar not available")
def test_real_sced_engine_closed_loop(tmp_path: Path) -> None:
    exe = _gtopt_bin()
    if exe is None:
        pytest.skip("gtopt binary not available")
    from gtopt_opsim.main import main

    # Loads consistent with the case's forecasts; a fixed (modelled)
    # latency and a deadline no solve reaches, so a miss is only an engine
    # failure -- never the wall clock of a loaded host.
    data = example_scenario(match_case=True)
    data["options"].update(
        {"duration_s": 1800.0, "start_s": 390 * 60.0, "substep_s": 0.2}
    )
    data["engine"].update(
        {
            "kind": "sced",
            "period_s": 300.0,
            "latency": "fixed",
            "latency_s": 1.0,
            "deadline_s": 1.0e6,
        }
    )
    data["events"] = ["12m trip peaker"]
    sc_path = tmp_path / "sc.json"
    import json

    sc_path.write_text(json.dumps(data), encoding="utf-8")
    out = tmp_path / "out"
    rc = main(
        [
            "run",
            str(sc_path),
            "-o",
            str(out),
            "--engine",
            "sced",
            "--sced-case",
            str(CASE),
            "--sced-upstream",
            str(tmp_path / "up"),
            "--sced-solve-upstream",
            "--gtopt",
            exe,
            "-q",
        ]
    )
    assert rc == 0
    summary = json.loads((out / "summary.json").read_text(encoding="utf-8"))
    eng = summary["engine"]["dispatch"]
    assert eng["calls"] == 6 + 1  # + contingency call
    rows = pq.read_table(out / "engine.parquet").to_pylist()
    dispatch = [r for r in rows if r["kind"] == "dispatch"]
    assert [r["status"] for r in dispatch] == ["optimal"] * len(dispatch), [
        r["error"] for r in dispatch
    ]
    assert eng["missed"] == 0
    assert abs(summary["frequency"]["rms_df_hz"]) < 0.2
    # Also usable as a library with the 1-min AGC of the engine.
    sc = scenario_from_dict({**data, "agc": {"allocation": "engine"}})
    engine = ScedEngine(CASE, tmp_path / "up", tmp_path / "w2", exe, sc.units)
    m = compute(Simulator(sc, engine).run())
    assert m["engine"]["dispatch"]["missed"] == 0
    assert m["engine"]["regulate"]["missed"] == 0
