# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""cases/ac_check_matpower/make_case.py: units come from the MATPOWER tables.

Regression for two pre-existing bugs: pandapower's ext_grid (the slack)
became an unlimited (pmax = 1e9 MW) 10 $/MWh unit, and the MATPOWER
generators that pandapower imports as ``sgen`` (every unit on a PQ bus,
every unit after the first on a bus) were netted into the loads.
"""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path
from types import ModuleType

import pytest

pytest.importorskip("pandapower")
pytest.importorskip("matpowercaseframes")

_CASE = Path(__file__).resolve().parents[3] / "cases" / "ac_check_matpower"

# Buses numbered 10..50 (not index + 1).  Slack bus 10 holds two units
# (the 2nd one becomes a pandapower sgen), bus 20 is PV, bus 30 a PQ bus
# with a unit (an sgen), bus 40 a negative load, bus 50 isolated (type
# 4) with a unit, and one unit out of service.  gencost mixes quadratic,
# linear and piecewise-linear curves.
_TINY_M = """function mpc = tiny
mpc.version = '2';
mpc.baseMVA = 100;
mpc.bus = [
\t10\t3\t0\t0\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
\t20\t2\t50\t10\t0\t5\t1\t1\t0\t230\t1\t1.1\t0.9;
\t30\t1\t80\t20\t0\t0\t1\t1\t0\t230\t2\t1.1\t0.9;
\t40\t1\t-15\t-2\t0\t0\t1\t1\t0\t230\t2\t1.1\t0.9;
\t45\t1\t0\t0\t0\t0\t1\t1\t0\t230\t2\t1.1\t0.9;
\t50\t4\t0\t0\t0\t0\t1\t1\t0\t230\t2\t1.1\t0.9;
];
mpc.gen = [
\t10\t50\t0\t100\t-100\t1.02\t100\t1\t150\t10\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
\t20\t40\t0\t80\t-80\t1.01\t100\t1\t120\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
\t30\t30\t0\t10\t-10\t1\t100\t1\t60\t5\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
\t10\t20\t0\t50\t-50\t1.02\t100\t1\t70\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
\t20\t0\t0\t50\t-50\t1.01\t100\t0\t90\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
\t50\t0\t0\t50\t-50\t1.00\t100\t1\t40\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
];
mpc.branch = [
\t10\t20\t0.01\t0.1\t0.02\t250\t250\t250\t0\t0\t1\t-360\t360;
\t20\t30\t0.01\t0.1\t0.02\t250\t250\t250\t0\t0\t1\t-360\t360;
\t30\t40\t0.01\t0.1\t0.02\t0\t0\t0\t0\t0\t1\t-360\t360;
\t40\t10\t0.01\t0.1\t0.02\t250\t250\t250\t0\t0\t1\t-360\t360;
\t40\t45\t0.01\t0.1\t0.02\t250\t250\t250\t1.02\t0\t1\t-360\t360;
\t20\t45\t0.01\t0.1\t0.02\t250\t250\t250\t0\t0\t0\t-360\t360;
];
mpc.gencost = [
\t2\t0\t0\t3\t0.01\t15\t0\t0;
\t2\t0\t0\t3\t0\t25\t0\t0;
\t1\t0\t0\t2\t0\t0\t100\t3000;
\t2\t0\t0\t2\t12\t0\t0\t0;
\t2\t0\t0\t3\t0\t50\t0\t0;
\t2\t0\t0\t3\t0\t60\t0\t0;
];
"""


def _module() -> ModuleType:
    path = _CASE / "make_case.py"
    if not path.exists():
        pytest.skip(f"case script missing: {path}")
    spec = importlib.util.spec_from_file_location("ac_check_matpower_case", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(name="tiny_m")
def fixture_tiny_m(tmp_path: Path) -> Path:
    path = tmp_path / "tiny.m"
    path.write_text(_TINY_M, encoding="utf-8")
    return path


def _units(case: dict) -> dict[str, dict]:
    return {u["name"]: u for u in case["system"]["generator_array"]}


# make_case numbers the buses by their power-flow row: the MATPOWER
# buses in file order (10, 20, 30, 40, 45 -> uids 1..5).
_UID = {10: 1, 20: 2, 30: 3, 40: 4, 45: 5}


def test_units_are_the_matpower_gen_rows(tiny_m: Path) -> None:
    """No 1e9 MW slack, sgens kept, one unit per in-service gen row."""
    mod = _module()
    case = mod.build_case(tiny_m, "tiny", [1.0] * 24)
    units = _units(case)
    matpower = {f"g{g}" for g in (1, 2, 3, 4)}  # in service, connected
    assert matpower <= set(units)
    assert "g5" not in units  # out of service
    assert "g6" not in units  # on the isolated (type 4) bus
    # the negative load of bus 40 is a fixed injection, not a demand
    injections = [n for n in units if n.startswith("inj")]
    assert len(injections) == 1
    assert len(units) == len(matpower) + len(injections)
    assert all(isinstance(u["pmax"], list) or u["pmax"] < 1e6 for u in units.values())
    # the slack unit keeps its MATPOWER limits and cost
    slack = units["g1"]
    assert slack["pmax"] == pytest.approx(150.0)
    assert slack["pmin"] == 0  # default --pmin zero
    # quadratic 0.01 P^2 + 15 P over [10, 150]: 15 + 0.01 * 160
    assert slack["gcost"] == pytest.approx(16.6)
    assert slack["bus"] == _UID[10]
    assert slack["vset"] == pytest.approx(1.02)
    # the 2nd unit on the slack bus (a pandapower sgen) is a unit
    second = units["g4"]
    assert second["pmax"] == pytest.approx(70.0)
    assert second["gcost"] == pytest.approx(12.0)  # linear (ncost 2)
    assert second["bus"] == slack["bus"]
    # the PQ-bus unit (a pandapower sgen): piecewise cost, no V set-point
    pq_unit = units["g3"]
    assert pq_unit["pmax"] == pytest.approx(60.0)
    assert pq_unit["gcost"] == pytest.approx(30.0)  # 3000 $ / 100 MW
    assert pq_unit["bus"] == _UID[30]
    assert "vset" not in pq_unit
    assert (pq_unit["qmin"], pq_unit["qmax"]) == (-10.0, 10.0)
    inj = units[injections[0]]
    assert inj["bus"] == _UID[40]
    assert inj["pmin"] == inj["pmax"] == [[15.0] * 24]
    # the loads are the MATPOWER Pd (sgen output is no longer netted in)
    lmax = {d["bus"]: d["lmax"][0][0] for d in case["system"]["demand_array"]}
    assert lmax == {
        _UID[20]: pytest.approx(50.0),
        _UID[30]: pytest.approx(80.0),
    }


def test_pmin_mpc_keeps_matpower_pmin(tiny_m: Path) -> None:
    mod = _module()
    case = mod.build_case(tiny_m, "tiny", [0.5] * 48, pmin_mode="mpc")
    units = _units(case)
    assert units["g1"]["pmin"] == pytest.approx(10.0)
    assert units["g3"]["pmin"] == pytest.approx(5.0)
    assert len(case["simulation"]["stage_array"]) == 2
    with pytest.raises(ValueError, match="pmin_mode"):
        mod.build_case(tiny_m, "tiny", [1.0] * 24, pmin_mode="bogus")


def test_unit_cost_curves() -> None:
    mod = _module()
    quad = [2, 0, 0, 3, 0.5, 10, 7]
    assert mod.unit_cost(quad, 0.0, 4.0) == pytest.approx(12.0)
    assert mod.unit_cost(quad, 2.0, 2.0) == pytest.approx(12.0, rel=1e-3)
    pwl = [1, 0, 0, 3, 0, 0, 10, 100, 20, 300]
    assert mod.unit_cost(pwl, 0.0, 20.0) == pytest.approx(15.0)
    with pytest.raises(ValueError, match="gencost model"):
        mod.unit_cost([3, 0, 0, 1, 0], 0.0, 1.0)


def test_main_writes_the_case(
    tiny_m: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    mod = _module()
    monkeypatch.setattr(mod, "fetch_case", lambda name, cache: tiny_m)
    monkeypatch.setattr(mod, "rts_load_shape", lambda cache, days, start: [1.0] * 24)
    out = tmp_path / "out.json"
    monkeypatch.setattr(
        sys,
        "argv",
        ["make_case.py", "--case", "tiny", "--days", "1", "--out", str(out)],
    )
    mod.main()
    case = json.loads(out.read_text(encoding="utf-8"))
    assert case["system"]["name"] == "ac_check_tiny"
    assert len(case["system"]["generator_array"]) == 5
