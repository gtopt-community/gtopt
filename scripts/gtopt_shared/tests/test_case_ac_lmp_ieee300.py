# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""cases/ac_lmp_ieee300/make_case.py: the DC flow magnitudes that size tmax."""

from __future__ import annotations

import importlib.util
from pathlib import Path
from types import ModuleType

import pytest

pytest.importorskip("numpy")

_CASE = Path(__file__).resolve().parents[3] / "cases" / "ac_lmp_ieee300"


def _module() -> ModuleType:
    path = _CASE / "make_case.py"
    if not path.exists():
        pytest.skip(f"case script missing: {path}")
    spec = importlib.util.spec_from_file_location("ac_lmp_ieee300_case", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _bus(n: int, kind: int, pd: float) -> list[float]:
    # MATPOWER bus row: bus, type, Pd, Qd, Gs, Bs, area, Vm, Va, baseKV,
    # zone, Vmax, Vmin
    return [n, kind, pd, 0, 0, 0, 1, 1, 0, 230, 1, 1.1, 0.9]


def _branch(f: int, t: int, x: float, tap: float = 0.0) -> list[float]:
    # fbus, tbus, r, x, b, rateA, rateB, rateC, ratio, angle, status
    return [f, t, 0.0, x, 0.0, 0, 0, 0, tap, 0, 1]


def test_negative_reactance_gives_a_positive_flow_magnitude() -> None:
    """A series capacitor (x < 0) carries |f| >= 0, like any branch."""
    mod = _module()
    bus = [_bus(1, 3, 0.0), _bus(2, 1, 0.0), _bus(3, 1, 100.0)]
    gen = [[1, 100.0, 0, 0, 0, 1, 100, 1]]
    # 1-2 positive x, 2-3 a compensated (negative-x) branch with a tap
    br = [_branch(1, 2, 0.1), _branch(2, 3, -0.05, 0.98)]
    flows = mod.dc_flows(bus, gen, br)
    assert all(f >= 0.0 for f in flows)
    # radial: both branches carry the 100 MW load (in p.u. of MW here)
    assert flows[0] == pytest.approx(100.0)
    assert flows[1] == pytest.approx(100.0)
