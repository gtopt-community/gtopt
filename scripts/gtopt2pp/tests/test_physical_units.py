"""gtopt2pp on physical-unit lines.
A gtopt line with ``voltage`` carries R / X in ohm and charging
``shunt_q`` in MVAr on that kV.  The pandapower network must keep the
per-unit impedances, charging, taps, voltage set-points and Q data, so
an AC power flow of the round trip pandapower -> pp2gtopt --ac ->
gtopt2pp equals the original's.
"""

import json
import math
from pathlib import Path
from typing import Any

import numpy as np
import pandapower as pp
import pytest

from gtopt2pp.convert import convert

_FIXTURES = Path(__file__).parents[2] / "pp2gtopt" / "tests" / "fixtures"


def _two_bus(line: dict[str, Any], kv_a: float = 230.0, kv_b: float = 230.0) -> dict:
    return {
        "options": {},
        "simulation": {"block_array": [{"uid": 1, "duration": 1}]},
        "system": {
            "name": "phys",
            "bus_array": [
                {"uid": 1, "name": "b1", "reference_theta": 0, "voltage": kv_a},
                {
                    "uid": 2,
                    "name": "b2",
                    "voltage": kv_b,
                    "shunt_q": 20.0,
                    "vmin_pu": 0.95,
                    "vmax_pu": 1.05,
                },
            ],  # fmt: skip
            "generator_array": [
                {
                    "uid": 1,
                    "name": "g1",
                    "bus": 1,
                    "pmax": 200,
                    "gcost": 10,
                    "vset": 1.03,
                    "qmin": -50,
                    "qmax": 80,
                },
            ],  # fmt: skip
            "demand_array": [
                {"uid": 1, "name": "d1", "bus": 2, "lmax": [[100]], "qload": 30},
                {"uid": 2, "name": "dq", "bus": 2, "lmax": [[0]], "qload": 5},
            ],
            "line_array": [{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, **line}],
        },
    }


def _ppc_branch(net: pp.pandapowerNet) -> np.ndarray:
    pp.runpp(net)
    return np.real(net._ppc["branch"][0])  # pylint: disable=protected-access


def test_physical_line_keeps_per_unit_data() -> None:
    line = {"voltage": 230.0, "reactance": 52.9, "resistance": 5.29,
            "shunt_q": 26.45, "tmax_ab": 300.0, "tmax_ba": 300.0}  # fmt: skip
    net = convert(_two_bus(line))
    row = _ppc_branch(net)
    # z_base 529 ohm on 100 MVA: r 0.01, x 0.1 p.u.; b 0.2645 p.u.
    assert row[2] == pytest.approx(0.01) and row[3] == pytest.approx(0.1)
    assert row[4] == pytest.approx(0.2645)
    assert float(net.line["max_i_ka"].iloc[0]) == pytest.approx(
        300.0 / (230.0 * math.sqrt(3))
    )
    assert float(net.ext_grid["vm_pu"].iloc[0]) == pytest.approx(1.03)
    assert float(net.ext_grid["max_q_mvar"].iloc[0]) == pytest.approx(80.0)
    assert sorted(net.load["q_mvar"]) == pytest.approx([5.0, 30.0])
    assert float(net.shunt["q_mvar"].iloc[0]) == pytest.approx(-20.0)
    assert float(net.bus["max_vm_pu"].iloc[1]) == pytest.approx(1.05)


def test_unrated_physical_line_and_bus_kv_from_line() -> None:
    line = {"voltage": 345.0, "reactance": 119.025, "resistance": 0.0}
    case = _two_bus(line)
    for bus in case["system"]["bus_array"]:
        del bus["voltage"]
    net = convert(case)
    assert net.bus["vn_kv"].tolist() == [345.0, 345.0]
    assert float(net.line["max_i_ka"].iloc[0]) == pytest.approx(99999.0)
    assert _ppc_branch(net)[3] == pytest.approx(0.1)


@pytest.mark.parametrize("tap", [0.95, 1.05])
def test_transformer_tap_on_either_side(tap: float) -> None:
    """bus_a on the HV side with tap t and z equals bus_a on the LV side with
    tap 1/t and z * t^2 (gtopt / MATPOWER convention)."""
    z_hv = 230.0**2 / 100.0  # 1 p.u. on the HV side
    fwd = {"voltage": 230.0, "reactance": 0.1 * z_hv, "resistance": 0.005 * z_hv,
           "tap_ratio": tap, "type": "transformer", "shunt_q": 4.0}  # fmt: skip
    rev = dict(fwd, tap_ratio=1.0 / tap, reactance=fwd["reactance"] * tap**2,
               resistance=fwd["resistance"] * tap**2)  # fmt: skip
    case_f = _two_bus(fwd, 230.0, 115.0)
    case_r = _two_bus(rev, 230.0, 115.0)
    line_r = case_r["system"]["line_array"][0]
    line_r["bus_a"], line_r["bus_b"] = 2, 1
    net_f, net_r = convert(case_f), convert(case_r)
    pp.runpp(net_f)
    pp.runpp(net_r)
    assert net_f.res_bus["vm_pu"].tolist() == pytest.approx(
        net_r.res_bus["vm_pu"].tolist(), abs=1e-10
    )
    assert net_f.res_bus["va_degree"].tolist() == pytest.approx(
        net_r.res_bus["va_degree"].tolist(), abs=1e-8
    )
    row = np.real(net_f._ppc["branch"][0])  # pylint: disable=protected-access
    assert row[8] == pytest.approx(tap)
    assert row[3] == pytest.approx(0.1, rel=1e-6)
    assert len(net_f.shunt) == 3  # bus shunt + transformer charging halves


def test_round_trip_case30_ac_power_flow(tmp_path: Path) -> None:
    """PGLib case30: pandapower -> pp2gtopt --ac -> gtopt2pp, AC PF equal.

    Before the fix (every bus at 110 kV, ohm read as p.u., no R / B):
    case14 max dtheta 18.2 deg, case30 / case118 no convergence.
    """
    pytest.importorskip("matpowercaseframes")
    # pylint: disable=import-outside-toplevel
    from pp2gtopt.convert import convert as pp2gtopt, load_network

    r1 = load_network(_FIXTURES / "pglib_opf_case30_ieee.m")
    pp.runpp(r1, init="dc", calculate_voltage_angles=True)
    out = tmp_path / "c30.json"
    pp2gtopt(out, net=r1, name="c30", solver_type="monolithic", ac=True)
    r3 = convert(json.loads(out.read_text()))
    pos = {int(i): k for k, i in enumerate(r1.bus.index)}
    p_bus: dict[int, float] = {}
    for table in ("gen", "sgen"):
        res = getattr(r1, "res_" + table)
        for i, row in res.iterrows():
            b = pos[int(getattr(r1, table).loc[i, "bus"])]
            p_bus[b] = p_bus.get(b, 0.0) + float(row["p_mw"])
    for i, row in r3.gen.iterrows():
        b = int(row["bus"])
        r3.gen.at[i, "p_mw"] = p_bus.get(b, 0.0) / int((r3.gen["bus"] == b).sum())
    pp.runpp(r3, init="dc", calculate_voltage_angles=True)
    assert r3.res_bus["vm_pu"].to_numpy() == pytest.approx(
        r1.res_bus["vm_pu"].to_numpy(), abs=1e-8
    )
    assert r3.res_bus["va_degree"].to_numpy() == pytest.approx(
        r1.res_bus["va_degree"].to_numpy(), abs=1e-6
    )
