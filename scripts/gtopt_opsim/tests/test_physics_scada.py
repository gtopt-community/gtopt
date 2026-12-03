# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit response, governors, frequency, SCADA chain."""

from __future__ import annotations

import math

import numpy as np
import pytest

from gtopt_opsim.config import ScadaOptions, SystemSpec, UnitSpec
from gtopt_opsim.physics import Frequency, Plant, frequency_response
from gtopt_opsim.scada import Scada


def _plant(**kw: object) -> Plant:
    unit = UnitSpec(name="g", pmin=10.0, pmax=100.0, ramp_up=6.0, ramp_down=3.0, **kw)  # type: ignore[arg-type]
    pv = UnitSpec(name="pv", pmax=50.0, profile="p", droop=None, agc=False)
    plant = Plant([unit, pv], f0=50.0)
    plant.initialise(np.array([50.0, 0.0]))
    plant.avail = np.array([0.0, 30.0])
    return plant


def test_ramp_limits_and_shortfall() -> None:
    plant = _plant()
    rep = plant.move_setpoints(0.0, 10.0, np.array([100.0, 50.0]))
    assert plant.p_sched[0] == pytest.approx(51.0)  # 6 MW/min * 10 s
    assert rep.ramp_limited[0] and not rep.ramp_limited[1]
    assert rep.shortfall[0] == pytest.approx(49.0)
    plant.move_setpoints(10.0, 10.0, np.array([0.0, 50.0]))
    assert plant.p_sched[0] == pytest.approx(50.5)  # down at 3 MW/min
    rep = plant.move_setpoints(20.0, 10.0, np.array([50.4, 50.0]))
    assert plant.p_sched[0] == pytest.approx(50.4)
    assert not rep.ramp_limited[0]


def test_lag_and_delay() -> None:
    lagged = _plant(lag_s=10.0)
    lagged.ramp_up[:] = math.inf
    lagged.move_setpoints(0.0, 10.0, np.array([60.0, 50.0]))
    assert lagged.p_sched[0] == pytest.approx(50.0 + 10.0 * (1 - math.exp(-1.0)))
    delayed = _plant(delay_s=8.0)
    delayed.ramp_up[:] = math.inf
    delayed.move_setpoints(0.0, 4.0, np.array([60.0, 50.0]))
    assert delayed.p_sched[0] == 50.0  # nothing recorded 8 s before
    delayed.move_setpoints(4.0, 4.0, np.array([70.0, 50.0]))
    assert delayed.p_sched[0] == 50.0
    delayed.move_setpoints(8.0, 4.0, np.array([80.0, 50.0]))
    assert delayed.p_sched[0] == 60.0  # the command of t = 0
    delayed.move_setpoints(12.0, 4.0, np.array([80.0, 50.0]))
    assert delayed.p_sched[0] == 70.0


def test_renewable_cap_and_output() -> None:
    plant = _plant()
    assert plant.output()[1] == 30.0
    plant.move_setpoints(0.0, 4.0, np.array([50.0, 20.0]))
    assert plant.output()[1] == 20.0  # curtailed
    up, dn = plant.headroom()
    assert up[0] == pytest.approx(50.0) and dn[0] == pytest.approx(40.0)
    assert up[1] == 0.0


def test_governor_steady_state_droop() -> None:
    plant = _plant(droop=0.05)
    for _ in range(400):
        plant.governors(-0.1, 0.1)
    # dP = pmax / (R f0) * df = 100 / 2.5 * 0.1 = 4 MW.
    assert plant.gov[0] == pytest.approx(4.0, rel=1e-3)
    assert plant.gov[1] == 0.0
    db = _plant(deadband_hz=0.05)
    for _ in range(400):
        db.governors(-0.1, 0.1)
    assert db.gov[0] == pytest.approx(2.0, rel=1e-3)
    nogov = _plant(droop=None)
    nogov.governors(-0.5, 1.0)
    assert nogov.gov[0] == 0.0
    # Headroom limit: at most pmax - p_sched.
    big = _plant()
    for _ in range(400):
        big.governors(-5.0, 0.1)
    assert big.gov[0] == pytest.approx(50.0, rel=1e-3)


def test_trip_restore_derate_cost() -> None:
    plant = _plant()
    plant.cost[0] = [10.0, 20.0, 0.1]
    assert plant.cost_rate() == pytest.approx(10.0 + 20.0 * 50.0 + 0.1 * 2500.0)
    plant.trip("g")
    assert plant.output()[0] == 0.0
    assert plant.cost_rate() == 0.0
    plant.restore("g")
    assert plant.output()[0] == 10.0
    plant.derate("g", 5.0)
    assert plant.pmax[0] == 10.0 and plant.p_sched[0] == 10.0
    plant.restore("pv")
    assert plant.p_sched[1] == 0.0


def test_frequency_rocof_and_settling() -> None:
    spec = SystemSpec(f0_hz=50.0, inertia_s=5.0, load_damping=0.0)
    f = Frequency(spec, base_mva=1000.0)
    imb = f.advance(900.0, 1000.0, 0.1)
    assert imb == pytest.approx(-100.0)
    # RoCoF = dP f0 / (2 H S) = -100 * 50 / 10000 = -0.5 Hz/s.
    assert f.df == pytest.approx(-0.05)
    assert f.hz == pytest.approx(49.95)
    with pytest.raises(ValueError, match="base"):
        Frequency(spec, 0.0)
    # Governors + load damping settle at -dP / beta.
    spec2 = SystemSpec(f0_hz=50.0, inertia_s=5.0, load_damping=1.0)
    unit = UnitSpec(name="g", pmax=1000.0, droop=0.05, governor_s=2.0)
    plant = Plant([unit], 50.0)
    plant.initialise(np.array([500.0]))
    f2 = Frequency(spec2, 1000.0)
    for _ in range(3000):
        f2.advance(float(plant.output().sum()), 600.0, 0.05)
        plant.governors(f2.df, 0.05)
    beta = frequency_response(plant, spec2, 600.0)
    assert beta == pytest.approx(1000.0 / 2.5 + 600.0 / 50.0)
    # Load with damping: steady state solves P_gen = L (1 + D df/f0).
    assert f2.df == pytest.approx(-100.0 / beta, rel=0.02)


def test_scada_latency_noise_dropout_freeze() -> None:
    sc = Scada(ScadaOptions(latency_s=4.0), seed=0)
    with pytest.raises(RuntimeError, match="no recorded"):
        sc.measure(0.0)
    for k in range(5):
        sc.record(2.0 * k, {"gen_mw:g": float(k), "status:g": 1.0, "freq": 50.0})
    assert sc.measure(8.0)["gen_mw:g"] == 2.0  # value of t = 4
    assert sc.measure(1.0)["gen_mw:g"] == 2.0  # oldest kept record
    noisy = Scada(
        ScadaOptions(latency_s=0.0, noise_mw=1.0, noise_rel=0.01, noise_hz=0.01),
        seed=3,
    )
    noisy.record(0.0, {"gen_mw:g": 100.0, "status:g": 1.0, "line:l": 1.0, "freq": 50.0})
    m = noisy.measure(0.0)
    assert m["status:g"] == 1.0 and m["line:l"] == 1.0
    assert m["gen_mw:g"] != 100.0 and m["freq"] != 50.0
    again = Scada(
        ScadaOptions(latency_s=0.0, noise_mw=1.0, noise_rel=0.01, noise_hz=0.01),
        seed=3,
    )
    again.record(0.0, {"gen_mw:g": 100.0, "status:g": 1.0, "line:l": 1.0, "freq": 50.0})
    assert again.measure(0.0) == m  # deterministic
    stale = Scada(ScadaOptions(latency_s=0.0, dropout=0.999), seed=1)
    stale.record(0.0, {"gen_mw:g": 1.0})
    assert stale.measure(0.0)["gen_mw:g"] == 1.0  # first reading always delivered
    stale.record(1.0, {"gen_mw:g": 2.0})
    assert stale.measure(1.0)["gen_mw:g"] == 1.0
    frozen = Scada(ScadaOptions(latency_s=0.0), seed=1)
    frozen.record(0.0, {"gen_mw:g": 1.0})
    frozen.measure(0.0)
    frozen.freeze(10.0)
    frozen.record(5.0, {"gen_mw:g": 5.0})
    assert frozen.measure(5.0)["gen_mw:g"] == 1.0
    frozen.record(10.0, {"gen_mw:g": 9.0})
    assert frozen.measure(10.0)["gen_mw:g"] == 9.0
