# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the gtopt -> PowerFactory element mapping and its units."""

import math

import pytest

from gtopt_shared.case_reader import GtoptCase

from gtopt2pf.network import (
    ExportOptions,
    OperatingPoint,
    PfLine,
    PfTrafo,
    build_network,
    charging_us,
    classify_generator,
    impedance_pu,
    network_summary,
    pu_to_ohm,
    reactive_from_pf,
    select_block,
    tap_changer,
    transformer_uk_ur,
)


def _case(system, simulation=None, tmp_path="."):
    planning = {
        "options": {},
        "simulation": simulation
        or {
            "scenario_array": [{"uid": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
            "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
        },
        "system": {"name": "t", **system},
    }
    return GtoptCase(planning, tmp_path)


# ── unit conversions (literature values) ────────────────────────────────


def test_impedance_units():
    # p.u. mode: value already on the system base.
    assert impedance_pu(0.05917, None, 100.0) == pytest.approx(0.05917)
    # ohm at 230 kV -> p.u. on 100 MVA (Zb = 529 ohm).
    assert impedance_pu(44.965, 230.0, 100.0) == pytest.approx(0.085)
    # The ieee cases' "voltage: 10" trick is per unit on 100 MVA.
    assert impedance_pu(0.0139, 10.0, 100.0) == pytest.approx(0.0139)
    with pytest.raises(ValueError, match="positive"):
        impedance_pu(1.0, 0.0, 100.0)


def test_literature_wscc9_line_4_5():
    """WSCC 9-bus line 4-5: R 0.01, X 0.085, B 0.176 p.u. at 230 kV.

    PowerFactory's own WSCC 9 export (VeraGrid fixture, DGS 7.0) has
    rline 5.29, xline 44.965 ohm/km and bline 332.7 uS/km for 1 km.
    """
    assert pu_to_ohm(0.01, 230.0, 100.0) == pytest.approx(5.29)
    assert pu_to_ohm(0.085, 230.0, 100.0) == pytest.approx(44.965)
    # B = 0.176 p.u. -> shunt_q = 17.6 MVAr at nominal voltage.
    assert charging_us(17.6, 230.0) == pytest.approx(332.7, rel=1e-4)


def test_literature_ieee14_line_1_2():
    """IEEE 14-bus line 1-2: X = 0.05917 p.u. on 100 MVA at 138 kV."""
    assert pu_to_ohm(0.05917, 138.0, 100.0) == pytest.approx(11.2683348)


def test_literature_wscc9_t1():
    """WSCC 9-bus T1: x = 0.0576 p.u. on 100 MVA = uk 14.4 % on 250 MVA."""
    uk, ur = transformer_uk_ur(0.0, 0.0576, 250.0, 100.0)
    assert uk == pytest.approx(14.4)
    assert ur == 0.0
    uk, ur = transformer_uk_ur(0.003, 0.04, 100.0, 100.0)
    assert uk == pytest.approx(100 * math.hypot(0.003, 0.04))
    assert ur == pytest.approx(0.3)


def test_tap_changer_roundtrip():
    assert tap_changer(1.0, 0.0) == (0.0, 0.0)
    du, phi = tap_changer(1.03, 0.0)
    assert du == pytest.approx(3.0)
    assert phi == pytest.approx(0.0)
    du, phi = tap_changer(0.95, 0.0)
    assert du == pytest.approx(5.0)
    assert phi == pytest.approx(180.0)
    # PowerFactory's one-step factor 1 + du/100·e^{jφ} gives back t∠shift.
    du, phi = tap_changer(1.02, -10.0)
    factor = 1.0 + du / 100.0 * complex(
        math.cos(math.radians(phi)), math.sin(math.radians(phi))
    )
    assert abs(factor) == pytest.approx(1.02)
    assert math.degrees(math.atan2(factor.imag, factor.real)) == pytest.approx(-10.0)


def test_reactive_from_pf():
    assert reactive_from_pf(10.0, 1.0) == 0.0
    assert reactive_from_pf(10.0, 0.0) == 0.0
    assert reactive_from_pf(10.0, 0.8) == pytest.approx(7.5)
    assert reactive_from_pf(10.0, -0.8) == pytest.approx(-7.5)


@pytest.mark.parametrize(
    ("gtype", "storage", "expected"),
    [
        ("solar", False, ("static", "Photovoltaic")),
        ("pv", False, ("static", "Photovoltaic")),
        ("wind", False, ("static", "Wind")),
        ("Eolica", False, ("static", "Wind")),
        ("bateria", False, ("static", "Storage")),
        ("thermal", True, ("static", "Storage")),
        ("embalse", False, ("sync", "Hydro")),
        ("hydro_ror", False, ("sync", "Hydro")),
        ("coal", False, ("sync", "Coal")),
        ("diesel", False, ("sync", "Oil")),
        ("gas", False, ("sync", "Gas")),
        ("nuclear", False, ("sync", "Nuclear")),
        ("geothermal", False, ("sync", "Geothermal")),
        ("biomass", False, ("sync", "Biogas")),
        ("termica", False, ("sync", "Others")),
        ("", False, ("sync", "Others")),
    ],
)
def test_classify_generator(gtype, storage, expected):
    assert classify_generator(gtype, storage) == expected


def test_line_and_trafo_properties():
    line = PfLine(1, "l", 1, 2, 220.0, 1.0, 10.0, rate_mva=100.0)
    assert line.rate_ka == pytest.approx(100.0 / (math.sqrt(3) * 220.0))
    assert PfLine(1, "l", 1, 2, 220.0, 1.0, 10.0).rate_ka is None
    tr = PfTrafo(1, "t", 1, 2, 220.0, 66.0, 100.0, 10.0, 0.3)
    assert not tr.has_tap
    assert tr.pcu_kw == pytest.approx(300.0)


# ── network building ────────────────────────────────────────────────────


def _two_bus(**line):
    return {
        "bus_array": [
            {"uid": 1, "name": "b1", "reference_theta": 0},
            {"uid": 2, "name": "b2"},
        ],
        "line_array": [{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, **line}],
        "generator_array": [{"uid": 1, "name": "g", "bus": 1, "pmax": 100}],
        "demand_array": [{"uid": 1, "name": "d", "bus": "b2", "lmax": 40}],
    }


def test_pu_line_default_kv():
    net = build_network(
        _case(_two_bus(reactance=0.1, resistance=0.01, tmax_ab=80, tmax_ba=90)),
        ExportOptions(default_kv=220.0),
    )
    (line,) = net.lines
    assert line.kv == 220.0
    assert line.x_ohm == pytest.approx(0.1 * 220**2 / 100)
    assert line.r_ohm == pytest.approx(0.01 * 220**2 / 100)
    assert line.rate_mva == 90.0  # larger direction
    assert net.notes["bus voltage defaulted to 220.0 kV"] == 2
    assert {b.kv_source for b in net.buses} == {"default"}


def test_physical_line_and_shunt():
    system = _two_bus(
        reactance=40.0, resistance=4.0, voltage=220.0, shunt_q=20.0, smax=300
    )
    system["bus_array"][0]["voltage"] = 220.0
    system["bus_array"][1]["voltage"] = 220.0
    system["bus_array"][1].update(shunt_q=-15.0, lat=-33.4, lon=-70.6)
    net = build_network(_case(system))
    (line,) = net.lines
    assert line.x_ohm == pytest.approx(40.0)
    assert line.r_ohm == pytest.approx(4.0)
    assert line.b_us == pytest.approx(20.0 / 220**2 * 1e6)
    assert line.rate_mva == 300.0
    bus2 = net.bus_by_uid()[2]
    assert (bus2.shunt_q, bus2.lat, bus2.lon) == (-15.0, -33.4, -70.6)


def test_bus_kv_from_name():
    system = _two_bus(reactance=0.1)
    system["bus_array"][0]["name"] = "Salar110"
    system["bus_array"][1]["name"] = "Tamaya110"
    system["generator_array"][0]["bus"] = "Salar110"
    system["demand_array"][0]["bus"] = "2"  # uid given as a string
    net = build_network(_case(system))
    assert [b.kv for b in net.buses] == [110.0, 110.0]
    assert [b.kv_source for b in net.buses] == ["name", "name"]
    assert net.loads[0].bus == 2


def test_transformer_detection():
    def one(**line):
        system = _two_bus(**line)
        system["bus_array"][0]["voltage"] = 220.0
        system["bus_array"][1]["voltage"] = 66.0 if line.pop("lv", False) else 220.0
        return build_network(_case(system))

    assert len(one(reactance=0.1).lines) == 1
    assert len(one(reactance=0.1, type="transformer").trafos) == 1
    assert len(one(reactance=0.1, lv=True).trafos) == 1
    assert len(one(reactance=0.1, tap_ratio=1.05).trafos) == 1
    assert len(one(reactance=0.1, phase_shift_deg=5.0).trafos) == 1


def test_transformer_values_hv_tap():
    system = _two_bus(reactance=0.05, resistance=0.005, tap_ratio=1.02, tmax_ab=200)
    system["bus_array"][0]["voltage"] = 220.0
    system["bus_array"][1]["voltage"] = 66.0
    (tr,) = build_network(_case(system)).trafos
    assert (tr.bus_hv, tr.bus_lv, tr.kv_hv, tr.kv_lv) == (1, 2, 220.0, 66.0)
    assert not tr.swapped
    assert tr.strn_mva == 200.0
    assert tr.uk_pct == pytest.approx(math.hypot(0.005, 0.05) * 2 * 100)
    assert tr.ur_pct == pytest.approx(0.005 * 2 * 100)
    assert tr.tap_du_pct == pytest.approx(2.0)
    assert tr.has_tap


def test_transformer_swapped_tap():
    """bus_a on the LV side: HV tap 1/t∠-φ, impedance x t²."""
    system = _two_bus(reactance=0.05, tap_ratio=1.05, phase_shift_deg=3.0, voltage=10.0)
    system["bus_array"][0]["voltage"] = 66.0
    system["bus_array"][1]["voltage"] = 220.0
    (tr,) = build_network(_case(system)).trafos
    assert tr.swapped
    assert (tr.bus_hv, tr.bus_lv) == (2, 1)
    assert tr.strn_mva == 100.0  # no rating: system base
    assert tr.uk_pct == pytest.approx(0.05 * 1.05**2 * 100)
    du, phi = tap_changer(1 / 1.05, -3.0)
    assert (tr.tap_du_pct, tr.tap_phi_deg) == (pytest.approx(du), pytest.approx(phi))


def test_negative_reactances_noted():
    net = build_network(_case(_two_bus(reactance=-0.01)))
    assert net.notes["negative reactance (series capacitor)"] == 1
    net = build_network(_case(_two_bus(reactance=-0.01, type="transformer")))
    assert net.notes["transformer with negative reactance (|X| used)"] == 1


def test_coupler_and_dc_link():
    net = build_network(_case(_two_bus(reactance=0.0)))
    assert len(net.couplers) == 1 and not net.lines
    system = _two_bus(tmax_ab=50, tmax_ba=60)  # no reactance: DC link
    point = OperatingPoint(line_flow={1: 25.0}, generation={1: 40.0})
    net = build_network(_case(system), point=point)
    dc = [g for g in net.gens if g.category == "HVDC"]
    assert [(g.name, g.bus, g.p0, g.pmin, g.pmax) for g in dc] == [
        ("l_dc_a", 1, -25.0, -60.0, 60.0),
        ("l_dc_b", 2, 25.0, -60.0, 60.0),
    ]
    assert all(g.q_limits_pu == (0.0, 0.0) for g in dc)
    net = build_network(_case(system), ExportOptions(dc_link_mode="skip"))
    assert not net.gens[1:] and net.skipped[0][0] == "Line"
    # Without a solution the DC link starts at 0 MW.
    net = build_network(_case(system))
    assert [g.p0 for g in net.gens if g.category == "HVDC"] == [0.0, 0.0]


def test_missing_buses_skipped():
    system = _two_bus(reactance=0.1)
    system["line_array"][0]["bus_b"] = 9
    system["generator_array"].append({"uid": 2, "name": "gx", "bus": "nowhere"})
    system["demand_array"].append({"uid": 2, "name": "dx", "bus": 99})
    system["battery_array"] = [{"uid": 1, "name": "bx", "bus": 77}]
    net = build_network(_case(system))
    assert sorted(s[0] for s in net.skipped) == [
        "Battery",
        "Demand",
        "Generator",
        "Line",
    ]


def test_generators_and_storage():
    system = _two_bus(reactance=0.1)
    system["generator_array"] = [
        {"uid": 1, "name": "g", "bus": 1, "capacity": 100, "type": "coal"},
        {
            "uid": 2,
            "name": "pv",
            "bus": 2,
            "pmax": [[30, 20]],
            "type": "solar",
            "qmin": -5,
            "qmax": 5,
            "vset": 1.02,
        },
        {"uid": 3, "name": "falla", "bus": 2, "pmax": 999, "type": "falla"},
        {"uid": 4, "name": "bdis", "bus": 2, "pmax": 10, "smax": 12},
        {"uid": 5, "name": "nocap", "bus": 2, "power_factor": 0.9},
    ]
    system["converter_array"] = [{"uid": 1, "generator": "bdis"}]
    system["battery_array"] = [
        {"uid": 1, "name": "bconv", "generator": 4},  # converter form
        {"uid": 2, "name": "bess", "bus": 1, "pmax_discharge": 8},
        {"uid": 3, "name": "bess2", "bus": 1, "power_capacity": 6, "pmax_charge": 4},
    ]
    net = build_network(_case(system), ExportOptions(block=2))
    by = {g.name: g for g in net.gens}
    assert set(by) == {"g", "pv", "bdis", "nocap", "bess", "bess2"}
    assert net.skipped == [("Generator", "falla", "type 'falla' not exported")]
    assert (by["g"].kind, by["g"].category, by["g"].pmax) == ("sync", "Coal", 100.0)
    assert by["g"].sgn_mva == pytest.approx(100 / 0.85)
    assert by["g"].reference  # at the reference_theta bus
    pv = by["pv"]
    assert (pv.kind, pv.category, pv.pmax) == ("static", "Photovoltaic", 20.0)
    assert pv.sgn_mva == pytest.approx(20 / 0.95)
    assert pv.q_limits_pu == (
        pytest.approx(-5 / pv.sgn_mva),
        pytest.approx(5 / pv.sgn_mva),
    )
    assert pv.vset == 1.02
    assert (by["bdis"].category, by["bdis"].sgn_mva) == ("Storage", 12.0)
    assert by["nocap"].pmax == 0.0 and by["nocap"].cosn == 0.9
    assert net.notes["generator without pmax / capacity (0 MW)"] == 1
    assert (by["bess"].pmin, by["bess"].pmax) == (-8.0, 8.0)
    assert (by["bess2"].pmin, by["bess2"].pmax) == (-4.0, 6.0)
    assert by["bess"].p0 == 0.0
    # 40 MW load shared over 100 + 20 + 10 MW of pmax (storage at 0).
    share = 40.0 / (100 + 20 + 10 + 8 + 6)
    assert by["g"].p0 == pytest.approx(100 * share)
    assert net.notes["set-points: load shared in proportion to pmax"] == 1
    summary = network_summary(net)
    assert summary["generators_static"] == 4
    assert summary["load_mw"] == 40.0


def test_reference_fallback_and_none():
    system = _two_bus(reactance=0.1)
    del system["bus_array"][0]["reference_theta"]
    system["generator_array"].append({"uid": 2, "name": "big", "bus": 2, "pmax": 300})
    net = build_network(_case(system))
    assert [g.name for g in net.gens if g.reference] == ["big"]
    system["generator_array"] = [
        {"uid": 1, "name": "w", "bus": 1, "pmax": 5, "type": "wind"}
    ]
    net = build_network(_case(system))
    assert not any(g.reference for g in net.gens)
    assert net.notes["no synchronous unit: no reference machine"] == 1
    empty = build_network(_case({"bus_array": [{"uid": 1, "name": "b"}]}))
    assert network_summary(empty)["generation_mw"] == 0.0
    assert network_summary(empty)["load_mw"] == 0.0


def test_operating_point_and_loads():
    system = _two_bus(reactance=0.1)
    system["demand_array"] = [
        {"uid": 1, "name": "d", "bus": 2, "lmax": 40, "power_factor": 0.8},
        {"uid": 2, "name": "dq", "bus": 2, "lmax": [[10, 20]], "qload": 4},
        {"uid": 3, "name": "dc", "bus": 2, "capacity": 5, "qload": 1},
        {"uid": 4, "name": "dz", "bus": 2, "qload": 2},
        {"uid": 5, "name": "off", "bus": 2, "lmax": 1, "active": 0},
    ]
    point = OperatingPoint(generation={}, load={1: 30.0}, label="sol")
    net = build_network(_case(system), point=point)
    by = {ld.name: ld for ld in net.loads}
    assert (by["d"].p, by["d"].q) == (30.0, pytest.approx(22.5))
    assert (by["dq"].p, by["dq"].q) == (10.0, pytest.approx(4.0))
    assert (by["dc"].p, by["dc"].q) == (5.0, 1.0)
    assert (by["dz"].p, by["dz"].q) == (0.0, 2.0)
    assert by["off"].outserv
    assert net.gens[0].p0 == 0.0  # not in the (sparse) solution
    assert net.point == "sol"


def test_active_schedules():
    system = _two_bus(reactance=0.1, active=[1, 0])
    simulation = {
        "scenario_array": [{"uid": 1}],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 1},
            {"uid": 2, "first_block": 1, "count_block": 1},
        ],
        "block_array": [{"uid": 1}, {"uid": 2}],
    }
    case = _case(system, simulation)
    assert not build_network(case, ExportOptions(stage=1)).lines[0].outserv
    assert build_network(case, ExportOptions(stage=2)).lines[0].outserv
    system["line_array"][0]["active"] = []
    assert not build_network(_case(system, simulation)).lines[0].outserv
    system["line_array"][0]["active"] = False
    system["line_array"][0]["type"] = "transformer"
    assert build_network(_case(system, simulation)).trafos[0].outserv


def test_select_block():
    simulation = {
        "scenario_array": [{"uid": 3}, {"uid": 4}],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 2},
            {"uid": 2, "first_block": 2, "count_block": 1},
        ],
        "block_array": [{"uid": 10}, {"uid": 11}, {"uid": 12}],
    }
    case = _case({"bus_array": []}, simulation)
    at = select_block(case, ExportOptions())
    assert (at.scenario, at.stage, at.block) == (0, 0, 0)
    at = select_block(case, ExportOptions(scenario=4, stage=2))
    assert (at.scenario, at.stage, at.block) == (1, 1, 2)
    assert at.label == "scenario 4, stage 2, block 12"
    at = select_block(case, ExportOptions(block=11))
    assert (at.stage, at.block) == (0, 1)
    with pytest.raises(ValueError, match="scenario uid 9"):
        select_block(case, ExportOptions(scenario=9))
    with pytest.raises(ValueError, match="stage uid 9"):
        select_block(case, ExportOptions(stage=9))
    with pytest.raises(ValueError, match="block uid 9"):
        select_block(case, ExportOptions(block=9))
    with pytest.raises(ValueError, match="does not belong"):
        select_block(case, ExportOptions(stage=2, block=10))


def test_grid_name_and_scalars():
    system = _two_bus(reactance=0.1)
    system["bus_array"][0]["voltage"] = True  # not a number: ignored
    net = build_network(_case(system), ExportOptions(grid_name="SEN"))
    assert net.name == "SEN"
    assert net.buses[0].kv_source == "default"


def test_degenerate_values():
    net = build_network(_case(_two_bus(reactance=0.1, voltage=0.0)))
    # A non-positive line voltage falls back to per unit.
    assert net.lines[0].x_ohm == pytest.approx(0.1 * 110**2 / 100)
    gen = net.gens[0]
    gen.sgn_mva = 0.0
    assert gen.q_limits_pu == (None, None)
