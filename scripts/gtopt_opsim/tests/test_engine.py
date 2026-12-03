# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Engine interface, stub engines, allocation and the deadline adapter."""

from __future__ import annotations

import math
import sys
import types
from collections.abc import Iterator

import numpy as np
import pytest
from scipy.optimize import linprog

from gtopt_opsim.config import EngineOptions, UnitSpec
from gtopt_opsim.engine import (
    EdUnit,
    EngineAdapter,
    EngineResult,
    EngineSnapshot,
    MeritOrderEngine,
    ParticipationEngine,
    allocate_merit,
    allocate_pro_rata,
    economic_dispatch,
    make_stub,
)

UNITS = [
    UnitSpec(name="cheap", pmin=20, pmax=100, ramp_up=2, ramp_down=2, cost=[0, 10, 0]),
    UnitSpec(
        name="mid",
        pmin=0,
        pmax=100,
        ramp_up=10,
        ramp_down=10,
        cost=[0, 30, 0],
        reg_up=10,
        reg_down=10,
        pf=2,
    ),
    UnitSpec(
        name="dear",
        pmin=0,
        pmax=50,
        ramp_up=20,
        ramp_down=20,
        cost=[0, 90, 0],
        reg_up=5,
        reg_down=5,
    ),
    UnitSpec(name="pv", pmax=80, profile="pv", droop=None, agc=False),
]


def _snap(
    load: float, pv: float, gen: dict[str, float], **kw: object
) -> EngineSnapshot:
    snap = EngineSnapshot(
        time_s=0.0,
        minute=0.0,
        period_s=300.0,
        demand={"d": load},
        gen_avail={"pv": pv},
        gen_mw=gen,
        status={"cheap": 1.0, "mid": 1.0, "dear": 1.0, "pv": 1.0},
        forecast={"d": [load, load], "pv": [pv, pv]},
        forecast_step_s=300.0,
    )
    for k, v in kw.items():
        setattr(snap, k, v)
    return snap


def test_economic_dispatch_quadratic_matches_lp() -> None:
    units = [EdUnit("a", 10.0, 0.05, 0.0, 200.0), EdUnit("b", 20.0, 0.02, 10.0, 150.0)]
    out, lam = economic_dispatch(units, 200.0)
    assert sum(out.values()) == pytest.approx(200.0)
    # Equal marginal costs at the optimum.
    assert 10.0 + 0.1 * out["a"] == pytest.approx(lam, abs=1e-6)
    assert 20.0 + 0.04 * out["b"] == pytest.approx(lam, abs=1e-6)


def test_economic_dispatch_linear_merit_and_lp() -> None:
    units = [
        EdUnit("a", 30.0, 0.0, 0.0, 100.0),
        EdUnit("b", 10.0, 0.0, 0.0, 50.0),
        EdUnit("c", 30.0, 0.0, 0.0, 100.0),
    ]
    out, lam = economic_dispatch(units, 120.0)
    assert out["b"] == pytest.approx(50.0)
    assert out["a"] + out["c"] == pytest.approx(70.0)
    assert lam == pytest.approx(30.0, abs=1e-6)
    res = linprog(
        [30.0, 10.0, 30.0],
        A_eq=[[1, 1, 1]],
        b_eq=[120.0],
        bounds=[(0, 100), (0, 50), (0, 100)],
    )
    cost = 30.0 * out["a"] + 10.0 * out["b"] + 30.0 * out["c"]
    assert cost == pytest.approx(res.fun)
    low, lam_low = economic_dispatch(units, -5.0)
    assert all(v == 0.0 for v in low.values()) and lam_low == 10.0
    high, lam_high = economic_dispatch(units, 1e4)
    assert high["a"] == 100.0 and lam_high == 30.0
    assert economic_dispatch([], 10.0)[0] == {}


def test_allocate_pro_rata_and_merit() -> None:
    w = {"a": 1.0, "b": 1.0, "c": 2.0}
    up = {"a": 5.0, "b": 100.0, "c": 100.0}
    dn = {"a": 1.0, "b": 1.0, "c": 1.0}
    moves = allocate_pro_rata(40.0, w, up, dn)
    assert moves["a"] == pytest.approx(5.0)
    assert moves["b"] == pytest.approx(35.0 / 3.0)
    assert moves["c"] == pytest.approx(70.0 / 3.0)
    moves = allocate_pro_rata(-10.0, w, up, dn)
    assert sum(moves.values()) == pytest.approx(-3.0)  # all saturate down
    merit = allocate_merit(30.0, {"a": 5.0, "b": 1.0, "c": 9.0}, up, dn)
    assert merit == {"a": 0.0, "b": 30.0, "c": 0.0}
    merit = allocate_merit(-1.5, {"a": 5.0, "b": 1.0, "c": 9.0}, up, dn)
    assert merit["c"] == -1.0 and merit["a"] == -0.5


def test_merit_engine_ramp_headroom_and_price() -> None:
    eng = MeritOrderEngine(UNITS, EngineOptions(forecast_correction="none"))
    res = eng.dispatch(_snap(150.0, 40.0, {"cheap": 50.0, "mid": 60.0, "dear": 0.0}))
    sp = res.setpoints
    # cheap ramps at most 2 MW/min x 5 min.
    assert sp["cheap"] == pytest.approx(60.0)
    assert sp["dear"] == pytest.approx(0.0)
    assert sp["cheap"] + sp["mid"] + sp["dear"] == pytest.approx(110.0)
    assert sp["pv"] == 80.0  # not curtailed: cap = pmax
    assert res.prices["b1"] == pytest.approx(30.0, abs=1e-6)
    assert res.reg_up["mid"] == 10.0 and res.reg_up["pv"] == 0.0
    assert res.pf["mid"] == 2.0 and "pv" not in res.pf
    # Headroom: mid at most pmax - reg_up.
    res = eng.dispatch(_snap(260.0, 0.0, {"cheap": 100.0, "mid": 90.0, "dear": 0.0}))
    assert res.setpoints["mid"] <= 90.0 + 1e-9
    assert res.setpoints["dear"] > 0.0
    assert res.prices["b1"] == pytest.approx(90.0, abs=1e-6)


def test_merit_engine_curtails_at_minimum_generation() -> None:
    eng = MeritOrderEngine(UNITS, EngineOptions(forecast_correction="none"))
    res = eng.dispatch(_snap(60.0, 70.0, {"cheap": 20.0, "mid": 10.0, "dear": 0.0}))
    sp = res.setpoints
    lo = 20.0  # cheap at pmin; mid (pmin = 0) has no regulation-down floor
    assert sp["pv"] == pytest.approx(60.0 - lo)
    assert sp["cheap"] == pytest.approx(20.0)


def test_persist_correction_and_status() -> None:
    opts = EngineOptions(forecast_correction="persist")
    eng = MeritOrderEngine(UNITS, opts)
    snap = _snap(200.0, 40.0, {"cheap": 60.0, "mid": 60.0, "dear": 0.0})
    snap.forecast = {"d": [190.0, 210.0], "pv": [40.0, 40.0]}
    res = eng.dispatch(snap)
    conv = sum(res.setpoints[k] for k in ("cheap", "mid", "dear"))
    assert conv == pytest.approx(210.0 + 10.0 - 40.0)
    snap.status["mid"] = 0.0
    snap.status["pv"] = 0.0
    res = eng.dispatch(snap)
    assert res.setpoints["mid"] == 0.0 and res.setpoints["pv"] == 0.0
    assert res.reg_up["mid"] == 0.0


def test_participation_engine_and_regulate() -> None:
    eng = ParticipationEngine(UNITS, EngineOptions(forecast_correction="none"))
    snap = _snap(150.0, 30.0, {"cheap": 50.0, "mid": 40.0, "dear": 10.0})
    res = eng.dispatch(snap)
    moves = {k: res.setpoints[k] - snap.gen_mw[k] for k in ("cheap", "mid", "dear")}
    assert sum(moves.values()) == pytest.approx(20.0)
    assert moves["mid"] == pytest.approx(2.0 * moves["dear"])
    assert math.isnan(res.prices["b1"])
    snap.need_mw = 12.0
    snap.base = {"mid": 40.0, "dear": 10.0}
    snap.reg_up = {"mid": 10.0, "dear": 5.0}
    snap.reg_down = {"mid": 10.0, "dear": 5.0}
    reg = eng.regulate(snap)
    assert reg.regulation["mid"] == pytest.approx(8.0)
    assert reg.regulation["dear"] == pytest.approx(4.0)
    merit = MeritOrderEngine(UNITS, EngineOptions()).regulate(snap)
    assert merit.regulation == {"mid": 10.0, "dear": 2.0}
    assert isinstance(make_stub("merit", UNITS, EngineOptions()), MeritOrderEngine)
    with pytest.raises(ValueError, match="unknown stub"):
        make_stub("x", UNITS, EngineOptions())


def test_snapshot_forecast_and_to_sced(monkeypatch: pytest.MonkeyPatch) -> None:
    snap = _snap(100.0, 10.0, {}, ace={"area": -3.0})
    snap.forecast["d"] = [100.0, 130.0, 160.0]
    assert snap.forecast_at("d", 150.0) == pytest.approx(115.0)
    assert snap.forecast_at("d", 9999.0) == pytest.approx(160.0)
    assert snap.forecast_at("d", -5.0) == pytest.approx(100.0)
    snap.forecast_step_s = 0.0
    assert snap.forecast_at("d", 150.0) == 100.0
    monkeypatch.setitem(sys.modules, "gtopt_sced", None)
    monkeypatch.setitem(sys.modules, "gtopt_sced.snapshot", None)
    payload = snap.to_sced()
    assert payload["ace"] == {"area": -3.0} and payload["minute"] == 0.0
    fake = types.ModuleType("gtopt_sced.snapshot")

    class Snapshot:  # the gtopt_sced dataclass shape
        def __init__(self, **kw: object) -> None:
            self.kw = kw

    fake.Snapshot = Snapshot  # type: ignore[attr-defined]
    pkg = types.ModuleType("gtopt_sced")
    pkg.snapshot = fake  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "gtopt_sced", pkg)
    monkeypatch.setitem(sys.modules, "gtopt_sced.snapshot", fake)
    out = snap.to_sced()
    assert isinstance(out, Snapshot)
    assert vars(out)["kw"]["demand"] == {"d": 100.0}


class _Engine:
    name = "fake"

    def __init__(self, status: str = "optimal", fail: bool = False) -> None:
        self.status = status
        self.fail = fail

    def dispatch(self, snap: EngineSnapshot) -> EngineResult:
        if self.fail:
            raise RuntimeError("boom")
        return EngineResult(setpoints={"g": 1.0}, status=self.status)

    def regulate(self, snap: EngineSnapshot) -> EngineResult:
        return EngineResult(regulation={"g": 0.5})


def _clock(step: float) -> Iterator[float]:
    t = 0.0
    while True:
        yield t
        t += step


def test_adapter_deadline_modes() -> None:
    snap = _snap(1.0, 0.0, {})
    ok = EngineAdapter(_Engine(), EngineOptions(latency_s=2.0, deadline_s=5.0))
    rec = ok.call("dispatch", snap)
    assert not rec.missed and rec.result is not None and rec.latency_s == 2.0
    assert rec.available_at == pytest.approx(2.0)
    reg = ok.call("regulate", snap)
    assert reg.result is not None and reg.result.regulation == {"g": 0.5}
    late = EngineAdapter(_Engine(), EngineOptions(latency_s=9.0, deadline_s=5.0))
    rec = late.call("dispatch", snap)
    assert rec.missed and rec.result is None and "deadline" in rec.error
    assert rec.available_at == pytest.approx(5.0)
    clock = _clock(3.0)
    measured = EngineAdapter(
        _Engine(),
        EngineOptions(latency="measured", deadline_s=5.0),
        clock=lambda: next(clock),
    )
    rec = measured.call("dispatch", snap)
    assert rec.wall_s == pytest.approx(3.0) and not rec.missed
    rec = measured.call("dispatch", snap, deadline_s=1.0)
    assert rec.missed
    bad = EngineAdapter(_Engine(fail=True), EngineOptions())
    rec = bad.call("dispatch", snap)
    assert rec.missed and "boom" in rec.error and rec.status == "error"
    infeasible = EngineAdapter(_Engine(status="infeasible"), EngineOptions())
    assert infeasible.call("dispatch", snap).missed
    forced = EngineAdapter(_Engine(), EngineOptions())
    rec = forced.call("dispatch", snap, forced_failure="engine outage")
    assert rec.missed and rec.error == "engine outage"
    assert len(forced.records) == 1
    assert np.isfinite(rec.wall_s)
