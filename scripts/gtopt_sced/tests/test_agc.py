# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""1-min AGC allocation: optimality, limits, participation, chaining."""

from __future__ import annotations

import math
from pathlib import Path

import numpy as np
import pytest
from scipy.optimize import linprog

from gtopt_sced.agc import (
    AREA,
    AgcUnit,
    allocate,
    base_point,
    read_units,
    units_from_dispatch,
    run_series,
)


def _units() -> list[AgcUnit]:
    return [
        AgcUnit("a", base=100, current=100, reg_up=10, reg_down=10, ramp=2, offer=20),
        AgcUnit("b", base=50, current=50, reg_up=5, reg_down=20, ramp=10, offer=40),
        AgcUnit("c", base=30, current=30, reg_up=30, reg_down=5, ramp=1, offer=90),
    ]


def test_limits_band_ramp_and_offline() -> None:
    u = _units()[0]
    assert u.limits(1.0) == (-2.0, 2.0)  # ramp-bound
    assert u.limits(10.0) == (-10.0, 10.0)  # band-bound
    off = AgcUnit("x", 0, 0, 5, 5, 5, online=False)
    assert off.limits(1.0) == (0.0, 0.0)
    capped = AgcUnit("y", 95, 95, 10, 10, 10, pmax=97.0, pmin=94.0)
    assert capped.limits(1.0) == (-1.0, 2.0)


def test_band_out_of_reach_forces_full_ramp() -> None:
    # Base point jumped 10 MW above: the unit must ramp up at full rate,
    # whatever the need; the need is then met by the others.
    lag = AgcUnit("lag", base=110, current=100, reg_up=2, reg_down=2, ramp=3)
    assert lag.limits(1.0) == (3.0, 3.0)
    high = AgcUnit("hi", base=90, current=100, reg_up=2, reg_down=2, ramp=3)
    assert high.limits(1.0) == (-3.0, -3.0)
    other = AgcUnit("o", base=50, current=50, reg_up=10, reg_down=10, ramp=10)
    res = allocate([lag, other], -1.0, 1.0)
    assert res.moves == pytest.approx({"lag": 3.0, "o": -4.0})
    assert res.unserved == pytest.approx(0.0)
    part = allocate([lag, other], 5.0, 1.0, "participation")
    assert part.moves == pytest.approx({"lag": 3.0, "o": 2.0})


def test_economic_merit_order_raise_and_lower() -> None:
    up = allocate(_units(), 5.0, 1.0, "economic")
    assert up.moves == pytest.approx({"a": 2.0, "b": 3.0, "c": 0.0})
    assert up.unserved == pytest.approx(0.0)
    down = allocate(_units(), -4.0, 1.0, "economic")
    # Lowering: the most expensive first (c: 1, b: 3).
    assert down.moves == pytest.approx({"a": 0.0, "b": -3.0, "c": -1.0})
    short = allocate(_units(), 50.0, 1.0)
    assert short.unserved == pytest.approx(50.0 - (2 + 5 + 1))


def test_economic_is_the_lp_optimum() -> None:
    rng = np.random.default_rng(7)
    for _ in range(50):
        n = int(rng.integers(2, 8))
        units = [
            AgcUnit(
                f"u{i}",
                base=100.0,
                current=100.0,
                reg_up=rng.uniform(0, 10),
                reg_down=rng.uniform(0, 10),
                ramp=rng.uniform(0.5, 6),
                offer=rng.uniform(10, 100),
                price=rng.uniform(10, 60),
            )
            for i in range(n)
        ]
        bounds = [u.limits(1.0) for u in units]
        lo = sum(b[0] for b in bounds)
        hi = sum(b[1] for b in bounds)
        need = rng.uniform(lo, hi)
        res = allocate(units, need, 1.0, "economic")
        k = [u.offer - u.price for u in units]
        # Moves share the sign of the need (AGC does not re-dispatch).
        same_sign = [(0.0, b[1]) if need >= 0 else (b[0], 0.0) for b in bounds]
        lp = linprog(k, A_eq=[[1.0] * n], b_eq=[need], bounds=same_sign)
        assert lp.success
        assert res.unserved == pytest.approx(0.0, abs=1e-9)
        got = sum(ki * res.moves[u.name] for ki, u in zip(k, units))
        assert got == pytest.approx(lp.fun, abs=1e-7)
        assert res.cost == pytest.approx(lp.fun / 60.0, abs=1e-7)


def test_participation_pro_rata_with_redistribution() -> None:
    units = [
        AgcUnit("a", 100, 100, 10, 10, 100, pf=1),
        AgcUnit("b", 100, 100, 1, 10, 100, pf=1),
        AgcUnit("c", 100, 100, 10, 10, 100, pf=2),
        AgcUnit("z", 100, 100, 10, 10, 100, pf=0),
    ]
    res = allocate(units, 9.0, 1.0, "participation")
    # Shares 2.25 / 2.25 / 4.5: b clips at 1, the 1.25 left goes 1:2.
    assert res.moves["b"] == pytest.approx(1.0)
    assert res.moves["a"] == pytest.approx(2.25 + 1.25 / 3)
    assert res.moves["c"] == pytest.approx(4.5 + 2.5 / 3)
    assert res.moves["z"] == 0.0
    assert res.unserved == pytest.approx(0.0)
    all_clip = allocate(units, -100.0, 1.0, "participation")
    assert all_clip.unserved == pytest.approx(-70.0)
    setp = res.setpoints(units)
    assert setp["b"] == pytest.approx(101.0)


def test_allocate_errors() -> None:
    with pytest.raises(ValueError, match="unknown AGC mode"):
        allocate(_units(), 1.0, 1.0, "pid")
    with pytest.raises(ValueError, match="positive"):
        allocate(_units(), 1.0, 0.0)
    dup = _units() + [AgcUnit("a", 0, 0, 0, 0, 0)]
    with pytest.raises(ValueError, match="duplicate"):
        allocate(dup, 1.0)


def test_base_point_profiles() -> None:
    starts, vals = [0.0, 5.0, 10.0], [100.0, 110.0, 90.0]
    assert base_point(2.0, starts, vals, "step") == 100.0
    assert base_point(2.0, starts, vals, "ramp") == pytest.approx(104.0)
    assert base_point(12.0, starts, vals, "ramp") == 90.0
    assert base_point(-1.0, starts, vals, "ramp") == 100.0
    with pytest.raises(ValueError, match="no SCED"):
        base_point(0.0, [], [], "step")
    with pytest.raises(ValueError, match="unknown base profile"):
        base_point(1.0, starts, vals, "spline")


def test_run_series_follows_base_and_closes_ace() -> None:
    units = [
        AgcUnit("a", 0, 100, 10, 10, 5, offer=20),
        AgcUnit("b", 0, 50, 10, 10, 5, offer=40),
        AgcUnit("off", 0, 0, 10, 10, 5, offer=1),
    ]
    base = {
        "a": ([0.0, 5.0], [100.0, 105.0]),
        "b": ([0.0, 5.0], [50.0, 50.0]),
        "off": ([0.0, 5.0], [0.0, 0.0]),
    }
    prices = {"a": ([0.0], [30.0])}
    needs = [(float(t), 2.0 if t < 3 else -1.0) for t in range(5)]
    rows = run_series(units, base, prices, needs, minutes=1.0, profile="ramp")
    area = [r for r in rows if r["unit"] == AREA]
    assert len(area) == 5
    assert all(r["unserved"] == pytest.approx(0.0) for r in area)
    off = [r for r in rows if r["unit"] == "off"]
    assert all(r["setpoint"] == 0.0 for r in off)
    a_rows = [r for r in rows if r["unit"] == "a"]
    assert a_rows[0]["price"] == 30.0
    assert a_rows[2]["base"] == pytest.approx(102.0)
    b_rows = [r for r in rows if r["unit"] == "b"]
    assert math.isnan(float(b_rows[0]["need"]))
    # Ramp per minute is never exceeded by base + regulation together.
    prev = {"a": 100.0, "b": 50.0}
    for r in rows:
        if r["unit"] in prev:
            assert abs(float(r["setpoint"]) - prev[str(r["unit"])]) <= 5.0 + 1e-9
            prev[str(r["unit"])] = float(r["setpoint"])


def test_read_units(tmp_path: Path) -> None:
    f = tmp_path / "u.csv"
    f.write_text(
        "name,reg_up,reg_down,ramp_mw_min,offer,pf\nc1,5,4,2,20,\nc2,1,1,,30,3\n",
        encoding="utf-8",
    )
    u = read_units(f)
    assert [x.name for x in u] == ["c1", "c2"]
    assert u[0].pf == 1.0 and u[0].reg_down == 4.0
    assert math.isinf(u[1].ramp) and u[1].pf == 3.0


def test_units_from_dispatch_chain() -> None:
    units = units_from_dispatch(
        {"a": 100.0, "b": 50.0, "c": 0.0},
        {"a": (5.0, 5.0), "b": (2.0, 1.0)},
        {"a": 2.0},
        {"a": 20.0, "b": 40.0},
        30.0,
        current={"a": 101.0},
    )
    by = {u.name: u for u in units}
    assert by["a"].current == 101.0 and by["a"].price == 30.0
    assert math.isinf(by["b"].ramp)
    assert not by["c"].online
    res = allocate(units, 4.0, 1.0)
    assert res.moves["a"] == pytest.approx(2.0)  # ramp-bound
    assert res.moves["b"] == pytest.approx(2.0)  # band-bound
    per_unit = units_from_dispatch({"a": 1.0}, {"a": (1.0, 1.0)}, {}, {}, {"a": 7.0})
    assert per_unit[0].price == 7.0
