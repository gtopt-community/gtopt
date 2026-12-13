# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Case reading, electrical equivalents, verdicts, geography, names."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_check_system._case import (
    BASE_MVA,
    CaseLine,
    detect_source_format,
    dump_case_summary,
    impedance_pu,
    kv_from_bus_name,
    load_case,
)
from gtopt_check_system._electrical import Branch, ratio, two_terminal
from gtopt_check_system._geo import (
    _num,
    haversine_km,
    read_centrals,
    read_substations,
    utm_to_latlon,
)
from gtopt_check_system._names import case_keys, case_tech, info_keys, nrm
from gtopt_check_system._verdict import (
    CASE_WRONG,
    INFOTEC_SUSPECT,
    UNRESOLVED,
    Opinion,
    agrees,
    battery_plausible,
    hydro_plausible,
    line_plausible,
    rel_err,
    trafo_plausible,
    xr_range,
)


def test_load_case(case):
    assert case.name == "case" and case.source_format == "plp"
    assert len(case.lines) == 9 and len(case.batteries) == 2
    ln = case.lines[0]
    assert ln.kv == 220.0
    assert ln.x_pu == pytest.approx(0.1)
    assert ln.ohm(ln.x_pu) == pytest.approx(48.4)
    assert ln.ohm(None) is None
    nuevo = next(g for g in case.generators if g.name == "NUEVO_FV")
    assert nuevo.pmax == 40.0 and nuevo.pmax_first == 0.0
    ter = next(g for g in case.generators if g.name == "TER_GAMMA")
    assert ter.commitment_pmin == 90.0
    # turbine generator given by uid resolves to the name
    assert case.turbines[0].generator == "ALFA_U1"
    assert not case.lines[8].active
    assert json.loads(dump_case_summary(case))["lines"] == 9


def test_load_case_errors(tmp_path):
    p = tmp_path / "x.json"
    p.write_text("[1, 2]", encoding="utf-8")
    with pytest.raises(ValueError):
        load_case(p)


def test_case_name_and_formats(tmp_path):
    plan = {"system": {"name": "my_sys", "bus_array": [
        {"uid": 1, "name": "A220", "description": "PLEXOS node"}]}}  # fmt: skip
    p = tmp_path / "c.json"
    p.write_text(json.dumps(plan), encoding="utf-8")
    c = load_case(p)
    assert c.name == "my_sys" and c.source_format == "plexos"
    assert detect_source_format({"system": {}}, tmp_path) == "gtopt"
    (tmp_path / "plp2gtopt_state.json").write_text("{}", encoding="utf-8")
    assert detect_source_format({"system": {}}, tmp_path) == "plp"


def test_line_kv_and_units(tmp_path):
    plan = {
        "options": {"model_options": {"line_impedance_units": "pu",
                                      "ac_check_base_mva": 100}},
        "system": {
            "bus_array": [{"uid": 1, "name": "A220", "voltage": 220},
                          {"uid": 2, "name": "B220", "voltage": 220}],
            "line_array": [
                # PLEXOS 10 kV p.u. trick: the impedance base, not the level
                {"uid": 1, "bus_a": 1, "bus_b": 2, "voltage": 10.0,
                 "reactance": 0.1, "tmax_ab": 5, "tmax_ba": 10,
                 "overload_penalty": 1.0, "tmax_normal_ab": 4,
                 "line_losses_mode": "piecewise"},
                {"uid": 2, "bus_a": "A220", "bus_b": "B220", "reactance": 0.2},
                {"uid": 3, "bus_a": True, "bus_b": 2, "reactance": "x"},
            ],
        },
    }  # fmt: skip
    p = tmp_path / "c.json"
    p.write_text(json.dumps(plan), encoding="utf-8")
    c = load_case(p)
    l1, l2, l3 = c.lines
    assert l1.kv == 220.0 and l1.voltage == 10.0 and l1.soft_cap and l1.use_losses
    assert l1.x_pu == pytest.approx(0.1)
    assert l1.tmax == 10
    assert l2.x_pu == pytest.approx(0.2)  # p.u. on ac_check_base_mva
    assert l3.bus_a == "" and l3.x_pu is None
    assert impedance_pu(1.0, None, None, BASE_MVA) == BASE_MVA
    assert impedance_pu(None, 220.0, None, BASE_MVA) is None
    assert CaseLine(1, "x", "a", "b", None, None, None, None, None).tmax is None


def test_kv_from_bus_name():
    assert kv_from_bus_name("Cardones220_BP1") == 220.0
    assert kv_from_bus_name("Arica066") == 66.0
    assert kv_from_bus_name("NoKv") is None


def _br(k, a, b, x, rate=100.0, **kw):
    return Branch(k, f"b{k}", a, b, x / 10, x, rate, **kw)


def test_two_terminal_series_parallel_n1():
    brs = [
        _br(1, "a", "m", 0.1, 100.0, length_km=10.0),
        _br(2, "m", "b", 0.1, 50.0, alt_rate=80.0, length_km=10.0),
        _br(3, "a", "b", 0.2, 100.0, kind="transformer"),
        _br(4, "b", "z", 0.1),  # dead end beyond B
    ]
    eq = two_terminal(brs, {"a"}, {"b"})
    assert eq is not None
    assert eq.x == pytest.approx(0.1, rel=1e-6)  # 0.2 // 0.2
    assert eq.cap == pytest.approx(100.0)  # branch 2 binds at 0.5 share
    assert eq.cap_alt == pytest.approx(160.0)
    assert eq.cap_n1 == pytest.approx(50.0)  # trafo out: 50 MW path left
    assert eq.length_km == pytest.approx(10.0)
    assert eq.n_elements == 3 and "transformer" in eq.kinds
    assert two_terminal(brs, {"a"}, {"b"}, n1=False).cap_n1 is None


def test_two_terminal_edge_cases():
    brs = [_br(1, "a", "b", 0.1), _br(2, "c", "d", 0.1), _br(3, "b", "e", 0.0)]
    assert two_terminal(brs, set(), {"b"}) is None
    assert two_terminal(brs, {"a"}, {"a"}) is None
    assert two_terminal(brs, {"a"}, {"c"}) is None  # not connected
    assert two_terminal(brs, {"a"}, {"x"}) is None  # unknown
    assert two_terminal(brs, {"a"}, {"b"}, {"a"}) is not None
    # radial: the only branch is a bridge -> N-1 capacity 0
    assert two_terminal(brs, {"a"}, {"b"}).cap_n1 == 0.0
    # zero reactance is floored, no division by zero
    eq = two_terminal(brs, {"b"}, {"e"})
    assert eq is not None and eq.x > 0
    assert (
        ratio(2.0, 1.0) == 2.0 and ratio(None, 1.0) is None and ratio(1.0, 0.0) is None
    )


def test_verdict_rules():
    assert rel_err(2.0, 1.0) == 1.0
    assert rel_err(None, 1.0) is None and rel_err(1.0, 0.0) is None
    assert rel_err(float("inf"), 1.0) is None
    assert agrees(1.05, 1.0, 0.1) and agrees(1.0, 2.0, 0.1) is False
    assert agrees(0.0, 0.0, 0.1) is True and agrees(0.0, 1.0, 0.1) is None
    assert agrees(None, 1.0, 0.1) is None
    # infotecnica + independent peer against the case
    v = Opinion(3.0, {"infotecnica": 1.0, "peer": 1.0}).verdict(0.1)
    assert v == (CASE_WRONG, "high", ["infotecnica", "peer"])
    # a peer that copies the case is not a source
    v = Opinion(3.0, {"infotecnica": 1.0, "peer": 3.0}).verdict(0.1)
    assert v[0] == UNRESOLVED
    # a peer that agrees with the case (not a copy) backs it
    v = Opinion(3.0, {"infotecnica": 1.0, "peer": 3.1}).verdict(0.1)
    assert v[0] == INFOTEC_SUSPECT and v[2] == ["peer"]
    v = Opinion(3.0, {"infotecnica": 1.0}, case_plausible=False).verdict(0.1)
    assert v == (CASE_WRONG, "medium", ["infotecnica", "plausibility"])
    v = Opinion(3.0, {"infotecnica": 1.0}, infotec_plausible=False).verdict(0.1)
    assert v == (INFOTEC_SUSPECT, "", ["plausibility"])
    v = Opinion(3.0, {"infotecnica": 1.0, "x": None, "y": 2.0}).verdict(0.1)
    assert v[0] == UNRESOLVED


def test_plausibility():
    assert xr_range(None) is None and xr_range(500) == (8.0, 40.0)
    assert xr_range(13.8) == (0.5, 8.0) and xr_range(-1.0) is None
    assert line_plausible(0.01, 0.1, 220.0, 100.0) is True
    assert line_plausible(0.05, 0.1, 220.0, 100.0) is False  # X/R 2
    assert line_plausible(0.0, 0.1, 220.0, 1000.0) is False  # 0.05 ohm/km
    assert line_plausible(None, None, 220.0, None) is None
    assert trafo_plausible(0.1, 100.0) is True and trafo_plausible(1.0, 100.0) is False
    assert trafo_plausible(0.1, None) is None
    assert hydro_plausible(None) is None and hydro_plausible(5.0)
    assert hydro_plausible(50.0) is False
    assert battery_plausible(10, 40) and battery_plausible(10, 400) is False
    assert (
        battery_plausible(10, 40, 0.5) is False and battery_plausible(None, 4) is None
    )


def test_geo(inputs):
    lat, lon = utm_to_latlon(350000, 6300000, 19)
    assert lat == pytest.approx(-33.43, abs=0.01) and lon == pytest.approx(
        -70.61, abs=0.01
    )
    lat_n, _ = utm_to_latlon(350000, 3000000, 19, south=False)
    assert lat_n > 0
    assert haversine_km(0, 0, 0, 1) == pytest.approx(111.2, abs=0.1)
    assert haversine_km(None, 0, 0, 0) is None
    subs = read_substations(inputs["substations"])
    assert set(subs) == {"ALFA", "BETA", "GAMMA", "DELTA"}
    assert subs["ALFA"].region == "Región X"
    cen = read_centrals(inputs["centrals"])
    assert cen["PFV SOL"]["id"] == 3
    p = inputs["centrals"].parent / "list.json"
    p.write_text(json.dumps([{"nombre": "X"}]), encoding="utf-8")
    assert list(read_centrals(p)) == ["X"]
    assert _num("1.234.567") == 1234567.0 and _num("1.234,5") == 1234.5
    assert _num("3,5") == 3.5 and _num("") is None and _num(None) is None
    assert _num("abc") is None and _num(2) == 2.0


def test_names():
    assert nrm("Peñón 220") == "PENON 220"
    assert "SAUCE" in info_keys("PMGD PFV EL SAUCE")
    assert "NEHUENCO 2" in case_keys("NEHUENCO_II_TG_GNL")
    assert case_keys("BAT_ANDES_FV")[0] == "ANDES"
    assert case_tech("solar") == "solar" and case_tech("Hydro_RoR") == "hydro"
    assert case_tech("thermal") == "thermal" and case_tech("", "X_FV") == "solar"
    assert case_tech("", "X") == "?"


def test_cli_module_entry():
    import gtopt_check_system  # pylint: disable=import-outside-toplevel

    assert callable(gtopt_check_system.main)
    assert Path(gtopt_check_system.__file__).name == "__init__.py"
