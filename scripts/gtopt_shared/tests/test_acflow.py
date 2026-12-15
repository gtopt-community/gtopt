# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The shared Newton AC power flow (gtopt_shared.acflow)."""

from __future__ import annotations

import copy
from typing import Any

import numpy as np
import pytest

from gtopt_shared.acflow import (
    PQ,
    PV,
    AcResult,
    build_model,
    newton,
    solve,
)


def _case(**gen3: Any) -> dict[str, Any]:
    """Slack A - B (PQ unit, load, shunt) and A - C (PV unit, tapped)."""
    return {
        "options": {"s_base": 100.0},
        "bus_array": [
            {"uid": 1, "name": "A", "type": "slack"},
            {"uid": 2, "name": "B", "b_shunt": 10.0, "g_shunt": 1.0},
            {"uid": 3, "name": "C"},
        ],
        "line_array": [
            {"uid": 1, "bus_a": 1, "bus_b": 2, "r": 0.01, "x": 0.1, "b": 0.02},
            {"uid": 2, "bus_a": 2, "bus_b": 3, "r": 0.0, "x": 0.0, "active": False},
            {"uid": 3, "bus_a": 1, "bus_b": 3, "r": 0.01, "x": 0.1, "tap": 1.02},
            {"uid": 4, "bus_a": 2, "bus_b": 3, "r": 0.0, "x": 0.0, "shift": 0.0},
        ],
        "generator_array": [
            {"uid": 1, "bus": 1, "pgen": 0.0},
            {"uid": 2, "bus": 2, "pgen": 10.0, "qgen": 5.0},
            {"uid": 3, "bus": 3, "pgen": 20.0, "v_set": 1.01, **gen3},
        ],
        "demand_array": [{"uid": 1, "bus": 2, "p": 60.0, "q": 20.0}],
    }


def _balance(case: dict[str, Any], res: AcResult) -> np.ndarray:
    """Mismatch [p.u.] of the PQ buses of the plain model."""
    m = build_model(case, res.q_held)
    mis = res.v * np.conj(m.ybus @ res.v) - m.sbus
    return np.abs(mis[m.kind == PQ])


def test_two_bus_analytic() -> None:
    """|V2| of a lossless line: V2^2 = ... solved in closed form."""
    x, p, q = 0.1, 0.5, 0.2
    case = {
        "bus_array": [{"uid": 1, "type": "slack"}, {"uid": 2}],
        "line_array": [{"uid": 1, "bus_a": 1, "bus_b": 2, "r": 0.0, "x": x}],
        "generator_array": [{"uid": 1, "bus": 1, "pgen": 0.0}],
        "demand_array": [{"uid": 1, "bus": 2, "p": p * 100, "q": q * 100}],
    }
    res = solve(case)
    # V^4 + (2 q x - 1) V^2 + x^2 (p^2 + q^2) = 0, larger root
    b = 2 * q * x - 1
    v2 = np.sqrt((-b + np.sqrt(b * b - 4 * x * x * (p * p + q * q))) / 2)
    assert res.converged and res.vm(2) == pytest.approx(v2, abs=1e-9)
    assert res.vm(1) == pytest.approx(1.0)


def test_mesh_pv_shunts_inactive_and_zero_impedance() -> None:
    case = _case()
    res = solve(case)
    assert res.converged and res.iterations <= 6
    assert res.vm(3) == pytest.approx(1.01) and res.vm(1) == pytest.approx(1.0)
    assert float(_balance(case, res).max()) < 1e-8
    assert not res.q_held and res.outer_rounds == 0
    m = build_model(case)
    assert m.kind.tolist() == [3, PQ, PV]
    assert m.q_range[2] == (-np.inf, np.inf)


def test_warm_start_keeps_set_points() -> None:
    case = _case()
    cold = solve(case)
    assert newton(build_model(case), cold.v).iterations == 0
    warm = newton(build_model(case), cold.v * 0.98)
    assert warm.converged and abs(warm.v[2]) == pytest.approx(1.01)
    assert np.allclose(warm.v, cold.v, atol=1e-8)


@pytest.mark.parametrize(("limit", "value"), [("qmax", -5.0), ("qmin", 60.0)])
def test_reactive_limits(limit: str, value: float) -> None:
    """A PV unit past its limit is held there (PV -> PQ); off: ignored."""
    case = _case(**{"qmin": -100.0, "qmax": 100.0, limit: value})
    free = solve(case)
    assert free.vm(3) == pytest.approx(1.01) and not free.q_held
    held = solve(case, q_limits=True)
    assert held.converged and held.q_held == {3: pytest.approx(value)}
    assert held.vm(3) != pytest.approx(1.01, abs=1e-4)
    m = build_model(case, held.q_held)
    q3 = (held.v * np.conj(m.ybus @ held.v)).imag[2] * 100.0
    assert q3 == pytest.approx(value, abs=1e-5)


def test_no_solution() -> None:
    case = _case()
    case["demand_array"][0]["p"] = 50_000.0
    res = solve(case, q_limits=True)
    assert not res.converged and res.mismatch > 1e-8


class _Steps:
    """Raises the tap of line 3 by 1 % per step, ``n`` steps."""

    def __init__(self, case: dict[str, Any], n: int, bad_at: int = 0) -> None:
        self.case, self.n, self.bad_at = case, n, bad_at
        self.done = 0
        self.saved: dict[str, Any] = {}

    def step(self, result: AcResult) -> bool:
        assert result.converged
        if self.done == self.n:
            return False
        self.saved = copy.deepcopy(self.case)
        self.done += 1
        self.case["line_array"][2]["tap"] += 0.01
        if self.done == self.bad_at:
            self.case["demand_array"][0]["p"] = 50_000.0
        return True

    def undo(self) -> None:
        self.case.clear()
        self.case.update(self.saved)


def test_outer_loop() -> None:
    case = _case()
    loop = _Steps(case, 3)
    res = solve(case, outer=loop)
    assert res.converged and res.outer_rounds == 3
    assert case["line_array"][2]["tap"] == pytest.approx(1.05)
    assert np.allclose(res.v, solve(case).v, atol=1e-7)
    capped = _Steps(_case(), 5)
    assert solve(capped.case, outer=capped, max_outer=2).outer_rounds == 2


def test_outer_loop_undo_and_unsolved_start() -> None:
    case = _case()
    loop = _Steps(case, 5, bad_at=2)
    res = solve(case, outer=loop)
    assert res.converged and res.outer_rounds == 1
    assert case["line_array"][2]["tap"] == pytest.approx(1.03)
    assert case["demand_array"][0]["p"] == 60.0
    bad = _case()
    bad["demand_array"][0]["p"] = 50_000.0
    never = _Steps(bad, 1)
    assert not solve(bad, outer=never).converged and never.done == 0


def test_outer_loop_keeps_reactive_limits() -> None:
    case = _case(qmax=-5.0)
    loop = _Steps(case, 1)
    res = solve(case, q_limits=True, outer=loop)
    assert res.outer_rounds == 1 and res.q_held == {3: pytest.approx(-5.0)}
