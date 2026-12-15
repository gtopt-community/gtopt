# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Static extraction: node-breaker collapse, branches, units, loads."""

from __future__ import annotations

import cmath
import math

import pytest

from pf2gtopt.dgs_reader import DgsFile, parse_dgs_text
from pf2gtopt.network import (
    Branch,
    ConvertOptions,
    Network,
    extract_network,
    is_reactive_compensation,
    refer_transformer,
    series_from_uk,
    shunt_q_step,
    strip_accents,
    tap_factor,
    wrap_angle,
    technology,
)
from pf2gtopt.tests.dgs_builder import DgsBuilder, synthetic_case
from pf2gtopt.topology import islands


def _branch(net: Network, name: str) -> Branch:
    return next(b for b in net.branches if b.name == name)


def _skips(net: Network) -> dict[str, str]:
    return {s.name: s.reason for s in net.skipped}


def test_node_breaker_collapse(synthetic_net: Network) -> None:
    net = synthetic_net
    topo = net.topology
    assert topo.couplers_total == 4
    assert topo.couplers_closed == 2
    assert topo.open_cubicles == 1
    assert set(topo.dropped_terminals.values()) == {"out of service", "DC terminal"}
    b1 = next(b for b in net.buses.values() if b.name == "B1")
    assert sorted(b1.terminals) == ["101", "102", "103"]
    assert b1.substation == "S1; Norte"
    assert (b1.zone, b1.area, b1.grid) == ("Z1", "A1", "Grid Ñuble")
    assert (b1.lat, b1.lon) == (-36.6, -72.1)  # from the substation
    assert (b1.vmin_pu, b1.vmax_pu) == (0.95, 1.05)
    b5 = next(b for b in net.buses.values() if b.name == "B5")
    assert b5.terminals == ["107"]  # open / out-of-service couplers
    assert net.dead_buses == 1
    assert net.dead_load_mw == pytest.approx(20.0)
    assert "Dead" not in {b.name for b in net.buses.values()}
    assert net.frequency_hz == 50.0


def test_lines(synthetic_net: Network) -> None:
    net = synthetic_net
    l1 = _branch(net, "L1")
    assert (l1.r_ohm, l1.x_ohm) == (pytest.approx(2.5), pytest.approx(20.0))
    assert l1.charging_mvar == pytest.approx(220**2 * 280e-6 * 2)
    assert l1.rate_mva == pytest.approx(math.sqrt(3) * 220 * 1.2 * 2 * 0.9)
    l2 = _branch(net, "L2")
    assert l2.note == "calculated c:R1/c:X1"
    assert l2.rate_mva == pytest.approx(math.sqrt(3) * 220 * 1.0)
    l3a, l3b = _branch(net, "L3a"), _branch(net, "L3b")
    assert l3a.note == "ElmTow/TypTow"
    assert (l3a.r_ohm, l3a.x_ohm) == (pytest.approx(3.0), pytest.approx(21.0))
    assert (l3b.r_ohm, l3b.x_ohm) == (pytest.approx(3.5), pytest.approx(22.0))
    assert l3a.rate_mva == pytest.approx(math.sqrt(3) * 220 * 0.9)
    l4 = _branch(net, "L4")
    assert l4.note == "ElmLnesec"
    assert l4.x_ohm == pytest.approx(5.75)
    b_us = 28.0 + 2 * math.pi * 50 * 0.01 * 5
    assert l4.charging_mvar == pytest.approx(220**2 * b_us * 1e-6)
    assert l4.rate_mva == pytest.approx(math.sqrt(3) * 220 * 0.8)
    skips = _skips(net)
    assert skips["L5"] == "no line type (typ_id empty or not exported)"
    assert skips["L6"] == "out of service"
    assert skips["L7"] == "side 1 switched open"
    assert skips["L8"].startswith("tower coupling on a TypGeo")
    assert skips["Ldc"].startswith("DC line type")
    assert skips["L9"] == "side 1 not connected"
    assert skips["L10"] == "side 1 on a dropped terminal (out of service)"
    assert skips["L11"].startswith("tower geometry type (TypGeo)")
    assert skips["VSC1"].startswith("HVDC")
    assert skips["F1"] == "class not supported by pf2gtopt"
    assert net.approximations["mutual coupling of tower circuits ignored"] == 2


def test_missing_impedance_tie(synthetic_dgs: DgsFile) -> None:
    net = extract_network(synthetic_dgs, ConvertOptions(missing_impedance="tie"))
    names = {b.name for b in net.branches}
    assert {"L5", "L8", "L11"} <= names
    assert "Ldc" not in names  # DC stays skipped
    l5 = _branch(net, "L5")
    assert (l5.r_ohm, l5.x_ohm, l5.rate_mva) == (0.0, 0.0, None)


def test_transformers(synthetic_net: Network) -> None:
    net = synthetic_net
    tr1 = _branch(net, "TR1")
    r_pu, x_pu = series_from_uk(10, 0.3)
    k = (66 / 220) ** 2 * 220**2 / 100
    assert tr1.r_ohm == pytest.approx(r_pu * k)
    assert tr1.x_ohm == pytest.approx(x_pu * k)
    assert tr1.tap_ratio == pytest.approx(1.025)
    assert tr1.phase_shift_deg == 0.0  # Dyn5 ignored by default
    assert tr1.kv == 66.0 and tr1.rate_mva == 100.0
    gsu = _branch(net, "GSU1")
    # LV tap one step down, du = 1 % at 2 deg: complex ratio 1 - 0.01 e^{j2deg}
    tap = 1.0 - 0.01 * cmath.exp(1j * math.radians(2.0))
    assert gsu.tap_ratio == pytest.approx((230 / 220) / abs(tap))
    assert gsu.phase_shift_deg == pytest.approx(-math.degrees(cmath.phase(tap)))
    legs = [b for b in net.branches if b.pf_class == "ElmTr3"]
    assert [b.name for b in legs] == ["TR3_hv", "TR3_mv", "TR3_lv"]
    star = next(b for b in net.buses.values() if b.synthetic)
    assert star.kv == 220.0
    assert legs[0].bus_b == star.key and legs[1].bus_a == star.key
    assert legs[0].tap_ratio == pytest.approx(1.01)
    assert legs[2].rate_mva == 50.0
    # star: z_h + z_m equals the HV-MV pair impedance (referred to HV)
    zb = 220**2
    x_hm = (legs[0].x_ohm + legs[1].x_ohm * (220 / 110) ** 2) / zb * 100
    assert x_hm == pytest.approx(series_from_uk(10, 0.1)[1], rel=1e-6)
    skips = _skips(net)
    assert skips["TRx"] == "missing TypTr2 type"
    assert skips["TR3x"] == "missing TypTr3 type"
    assert net.approximations["vector-group phase shift ignored"] == 2


def test_vector_group_shift(synthetic_dgs: DgsFile) -> None:
    net = extract_network(synthetic_dgs, ConvertOptions(vector_group_shift=True))
    assert _branch(net, "TR1").phase_shift_deg == pytest.approx(150.0)
    assert _branch(net, "TR3_lv").phase_shift_deg == pytest.approx(-30.0)  # 11 x 30 deg
    assert "vector-group phase shift ignored" not in net.approximations


def test_series_elements(synthetic_net: Network) -> None:
    net = synthetic_net
    z1 = _branch(net, "Z1")
    assert (z1.r_ohm, z1.x_ohm) == (pytest.approx(0.04), pytest.approx(0.4))
    sr1 = _branch(net, "SR1")
    assert sr1.kind == "series_reactor" and sr1.rate_mva == 100.0
    assert sr1.r_ohm == pytest.approx(0.01 / 100 * 484)  # Pcu 10 kW on 100 MVA
    sc1 = _branch(net, "SC1")
    assert sc1.x_ohm == -20.0
    assert sc1.rate_mva == pytest.approx(math.sqrt(3) * 220)
    assert _skips(net)["SR2"] == "series reactor without rating Sn"


def test_units(synthetic_net: Network) -> None:
    net = synthetic_net
    units = {u.name: u for u in net.units}
    g1 = units["G1"]
    assert (g1.pmin, g1.pmax, g1.p0) == (100.0, 400.0, 300.0)
    assert (g1.qmin, g1.qmax, g1.vset) == (-100.0, 200.0, 1.02)
    assert g1.reference and g1.tech == "thermal" and g1.sn_mva == 500.0
    g2 = units["G2"]
    assert g2.pmax == pytest.approx(90.0)  # sgn * cosn
    assert (g2.qmin, g2.qmax) == (-30.0, 60.0)  # q_min/q_max in pu of sgn
    assert g2.vset is None and g2.tech == "hydro"
    g3 = units["G3"]
    assert g3.p0 == g3.pmax == 150.0  # scale0 0.5, pmax raised
    assert units["G4"].pmax == 10.0  # no type
    assert units["WF1"].pmax == 180.0 and units["WF1"].tech == "wind"
    bess = units["BESS1"]
    assert bess.storage and bess.p0 == -10.0
    assert (bess.qmin, bess.qmax) == (-10.0, 10.0)
    assert units["PV1"].tech == "solar"
    grid = units["Grid"]
    assert grid.kind == "xnet" and not grid.reference and grid.pmax == 99999.0
    assert units["DFIG"].pmin == units["DFIG"].pmax == 14.0
    assert units["SVC"].kind == "svc"
    skips = _skips(net)
    assert skips["M1"] == "synchronous motor (not converted)"
    assert skips["G5"] == "out of service"
    assert net.approximations["pmax raised to the load-flow dispatch pgini"] == 2


def test_loads_and_shunts(synthetic_net: Network) -> None:
    net = synthetic_net
    loads = {ld.name: ld for ld in net.loads}
    assert (loads["Ld1"].p, loads["Ld1"].q) == (120.0, 30.0)
    assert loads["Ld2"].p == pytest.approx(45.0)
    assert loads["Ld2"].q == pytest.approx(50 * math.sqrt(1 - 0.81))
    assert loads["Ld3"].q == pytest.approx(-40 * math.tan(math.acos(0.95)))
    assert (loads["LdSP"].p, loads["LdSP"].q) == (
        pytest.approx(15.0),
        pytest.approx(20.0),
    )
    assert loads["LdIC"].q == pytest.approx(0.0)
    assert loads["LdNeg"].p == -15.0
    assert loads["Motor"].pf_class == "ElmAsm"
    assert loads["LV1"].pf_class == "ElmLodlv"
    shunts = {b.name: b.shunt_q for b in net.buses.values()}
    assert shunts["B2"] == pytest.approx(40 * (220 / 230) ** 2)
    assert shunts["B3"] == -10.0
    # R-L-C filter (qcapn 5, qrean 2 MVAr): series, 1/(1/5 - 1/2) MVAr
    assert shunts["B9"] == pytest.approx(-10.0 / 3.0)
    assert net.merged["ElmShnt"] == 3
    assert _skips(net)["LdDead"] == "de-energised island"


def test_shunt_q_step() -> None:
    """Filters are series R-L-C: the MVAr of L and C do not add."""
    assert shunt_q_step(2, 40.0, 0.0) == 40.0
    assert shunt_q_step(1, 0.0, 24.0) == -24.0
    # CEN 'BBCC VSC Diego de Almagro' (tuned 217.9 Hz): qtotn +34.18 MVAr
    q = shunt_q_step(0, 32.38276, 615.0062, 34.18262, 217.8978, 50.0)
    assert q == pytest.approx(34.18262, rel=1e-5)
    # CEN 'BBCC CER Polpaico 5th' (248 Hz): +83 MVAr, not 79.6 - 1959
    assert shunt_q_step(0, 79.62624, 1958.933) == pytest.approx(83.0, rel=1e-3)
    # damped filters use qtotn, signed by the tuning frequency
    assert shunt_q_step(3, 10.0, 200.0, 10.5, 250.0, 50.0) == 10.5
    assert shunt_q_step(4, 10.0, 200.0, 7.0, 40.0, 50.0) == -7.0
    assert shunt_q_step(3, 10.0, 200.0) == pytest.approx(1 / (0.1 - 0.005))
    # resonant at the fundamental, or one part missing
    assert shunt_q_step(0, 10.0, 10.0) == 0.0
    assert shunt_q_step(0, 10.0, 0.0) == 10.0
    assert shunt_q_step(0, 0.0, 6.0) == -6.0


def test_keep_dead_islands(synthetic_dgs: DgsFile) -> None:
    net = extract_network(synthetic_dgs, ConvertOptions(keep_dead_islands=True))
    dead = next(b for b in net.buses.values() if b.name == "Dead")
    assert not dead.energized
    assert "LdDead" in {ld.name for ld in net.loads}


def test_reference_units(
    synthetic_dgs: DgsFile, caplog: pytest.LogCaptureFixture
) -> None:
    net = extract_network(
        synthetic_dgs, ConvertOptions(reference_units=("Grid", "nope"))
    )
    refs = [u.name for u in net.units if u.reference]
    assert refs == ["Grid"]
    assert sum(b.reference for b in net.buses.values()) == 1
    assert "'nope' not found" in caplog.text


def test_reactive_compensation_has_no_active_power() -> None:
    """A STATCOM's MVA is reactive capability: pmax is its dispatch, not sgn."""
    assert is_reactive_compensation("Comp_reactiva")
    assert is_reactive_compensation("STATCOM")
    assert is_reactive_compensation("Compensación Reactiva")
    assert not is_reactive_compensation("Fotovoltaica")
    b = DgsBuilder()
    b.add("ElmTerm", ["ID(a:40)", "loc_name(a:40)", "uknom(r)"], [1, "A", 220])
    b.add(
        "ElmGenstat",
        ["ID(a:40)", "loc_name(a:40)", "sgn(r)", "pgini(r)", "cCategory(a:40)"],
        [10, "STATCOM X", 170, 0, "Comp_reactiva"],
        [11, "PV X", 100, 40, "Fotovoltaica"],
    )
    for gid in (10, 11):
        b.connect(gid, 0, 1)
    units = {u.name: u for u in extract_network(parse_dgs_text(b.render())).units}
    assert (units["STATCOM X"].pmin, units["STATCOM X"].pmax) == (0.0, 0.0)
    assert units["PV X"].pmax == 100.0


def test_reference_largest_unit_without_flags() -> None:
    b = DgsBuilder()
    cols = ["ID(a:40)", "loc_name(a:40)", "uknom(r)"]
    b.add("ElmTerm", cols, [1, "A", 110], [2, "B", 110])
    b.add(
        "ElmGenstat",
        ["ID(a:40)", "loc_name(a:40)", "sgn(r)", "ip_ctrl(i)"],
        [10, "small", 10, 0],
        [11, "big", 50, 0],
        [12, "flag2", 5, 1],
        [13, "flag1", 8, 1],
    )
    for gid, term in ((10, 1), (11, 1), (12, 2), (13, 2)):
        b.connect(gid, 0, term)
    net = extract_network(parse_dgs_text(b.render()))
    assert sorted(u.name for u in net.units if u.reference) == ["big", "flag1"]
    assert net.approximations["reference machine chosen as the largest unit"] == 1
    assert net.frequency_hz == 50.0  # no ElmNet


def test_mixed_kv_and_duplicate_names() -> None:
    b = DgsBuilder()
    b.add("ElmSubstat", ["ID(a:40)", "loc_name(a:40)"], [5, "SA"], [6, "SB"])
    b.add(
        "ElmTerm",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "uknom(r)", "iUsage(i)"],
        [1, "BB", 5, 110, 0],
        [2, "J", 5, 115, 1],
        [3, "BB", 6, 110, 0],
        [4, "BB", None, 110, 0],
        [7, "BB", None, 110, 0],
    )
    b.add("ElmCoup", ["ID(a:40)", "loc_name(a:40)", "on_off(i)"], [20, "c", 1])
    b.connect(20, 0, 1).connect(20, 1, 2)
    b.add("ElmXnet", ["ID(a:40)", "loc_name(a:40)", "bustp(a:2)"], [30, "x", "PQ"])
    b.connect(30, 0, 1)
    net = extract_network(
        parse_dgs_text(b.render()), ConvertOptions(keep_dead_islands=True)
    )
    names = sorted(bus.name for bus in net.buses.values())
    assert names == ["BB", "BB#2", "SA/BB", "SB/BB"]
    assert net.approximations["bus with mixed terminal kV"] == 1
    xnet = net.units[0]
    assert xnet.vset is None and xnet.reference  # fallback reference


def test_wrap_angle() -> None:
    assert wrap_angle(330.0) == -30.0
    assert wrap_angle(-180.0) == 180.0
    assert wrap_angle(-200.0) == 160.0
    assert wrap_angle(180.0) == 180.0


def test_tap_factor() -> None:
    assert tap_factor(2, 1.25, 0.0) == (pytest.approx(1.025), pytest.approx(0.0))
    mag, ang = tap_factor(1, 10.0, 90.0)  # quadrature booster
    assert mag == pytest.approx(math.hypot(1.0, 0.1))
    assert ang == pytest.approx(math.degrees(math.atan(0.1)))
    assert tap_factor(1, 10.0, 180.0) == (
        pytest.approx(0.9),
        pytest.approx(0.0, abs=1e-9),
    )
    assert tap_factor(1, 100.0, 180.0) == (1.0, 0.0)  # degenerate: no ratio


def test_helpers() -> None:
    assert strip_accents("Eólica") == "eolica"
    assert technology("Batería", "x") == "battery"
    assert technology("unknown", "x") == "x"
    assert series_from_uk(-5.0, 0.0) == (0.0, -0.05)
    assert series_from_uk(0.0, 0.0) == (0.0, 0.0)
    z, tau = refer_transformer(10j, 0.0, 10.0, 0.0, 0.0)
    assert (z, tau) == (10j, 1.0)
    assert (
        islands({"a", "b"}, [("a", "b"), ("a", "zz")])["b"]
        == islands({"a", "b"}, [("a", "b")])["a"]
    )


def test_unknown_line_type_without_impedance() -> None:
    b = synthetic_case()
    b.add("TypFoo", ["ID(a:40)", "loc_name(a:40)"], [5000, "foo"])
    b.add(
        "ElmLne",
        [*b.sections["ElmLne"][0]],
        [5001, "LF", 10, 5000, 1, 1, 1, 0, 0, None, None, None],
    )
    b.connect(5001, 0, 104).connect(5001, 1, 107)
    b.add(
        "ElmTow",
        [*b.sections["ElmTow"][0]],
        [5002, "TowX", 10, 1, 5003, None, 1, 311, 1, 0, None, None],
    )
    b.add(
        "ElmLne",
        [*b.sections["ElmLne"][0]],
        [5003, "LT", 10, None, 1, 1, 1, 0, 0, None, None, None],
    )
    b.connect(5003, 0, 104).connect(5003, 1, 107)
    # tower circuit 1 of a geometry with a 2x2 matrix but the line on k=0 only
    net = extract_network(parse_dgs_text(b.render()))
    skips = _skips(net)
    assert skips["LF"] == "line type TypFoo without impedance data"
    assert "LT" in {br.name for br in net.branches}


def test_tower_circuit_outside_matrix() -> None:
    b = synthetic_case()
    b.add(
        "ElmTow",
        [*b.sections["ElmTow"][0]],
        [5002, "TowX", 10, 3, None, None, 1, 311, 1, 0, None, None],
    )
    tow = b.sections["ElmTow"][1][-1]
    # plines:0/1 empty -> nothing indexed; use a 3rd slot via a fresh class
    assert tow[0] == 5002
    b2 = DgsBuilder()
    b2.add(
        "ElmTerm",
        ["ID(a:40)", "loc_name(a:40)", "uknom(r)"],
        [1, "A", 110],
        [2, "B", 110],
    )
    b2.add(
        "TypTow",
        ["ID(a:40)", "loc_name(a:40)", "R_c1:0:0(r)", "X_c1:0:0(r)"],
        [3, "T", 0.1, 0.4],
    )
    b2.add(
        "ElmTow",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "plines:SIZEROW(i)",
            "plines:0(p)",
            "plines:1(p)",
            "pGeo:SIZEROW(i)",
            "pGeo:0(p)",
        ],
        [4, "Tw", 2, 5, 6, 1, 3],
    )
    b2.add(
        "ElmLne",
        ["ID(a:40)", "loc_name(a:40)", "dline(r)"],
        [5, "La", 10],
        [6, "Lb", 10],
    )
    b2.add("ElmXnet", ["ID(a:40)", "loc_name(a:40)"], [7, "x"])
    for lid in (5, 6):
        b2.connect(lid, 0, 1).connect(lid, 1, 2)
    b2.connect(7, 0, 1)
    net = extract_network(parse_dgs_text(b2.render()))
    assert (
        _skips(net)["Lb"]
        == "tower coupling circuit 1 not in the tower type's impedance matrix"
    )
    assert _branch(net, "La").x_ohm == pytest.approx(4.0)


def test_line_on_tower_type_and_bad_sections() -> None:
    b = DgsBuilder()
    b.add(
        "ElmTerm",
        ["ID(a:40)", "loc_name(a:40)", "uknom(r)"],
        [1, "A", 110],
        [2, "B", 110],
    )
    b.add(
        "TypTow",
        ["ID(a:40)", "loc_name(a:40)", "R_c1:0:0(r)", "X_c1:0:0(r)"],
        [3, "T", 0.1, 0.4],
    )
    b.add(
        "TypLne",
        ["ID(a:40)", "loc_name(a:40)", "rline(r)", "xline(r)", "systp(i)"],
        [4, "dc", 0.1, 0.0, 1],
    )
    b.add(
        "ElmLne",
        ["ID(a:40)", "loc_name(a:40)", "typ_id(p)", "dline(r)"],
        [5, "Ltow", 3, 10],
        [6, "Lsec_dc", None, 10],
        [7, "Lsec_none", None, 10],
    )
    b.add(
        "ElmLnesec",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "typ_id(p)", "dline(r)"],
        [8, "s", 6, 4, 10],
        [9, "s", 7, None, 10],
        [10, "orphan", None, None, 1],
    )
    b.add("ElmXnet", ["ID(a:40)", "loc_name(a:40)"], [11, "x"])
    for lid in (5, 6, 7):
        b.connect(lid, 0, 1).connect(lid, 1, 2)
    b.connect(11, 0, 1)
    net = extract_network(parse_dgs_text(b.render()))
    assert _branch(net, "Ltow").note == "TypTow"
    assert _branch(net, "Ltow").rate_mva is None
    skips = _skips(net)
    assert "Lsec_dc" in skips and "Lsec_none" in skips


def test_filter_q_paths() -> None:
    """Series-resonant filter shunts (CEN Polpaico 5th-harmonic numbers)."""
    from pf2gtopt.network import filter_q  # noqa: PLC0415

    b = DgsBuilder()
    b.add(
        "ElmShnt",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "shtype(i)",
            "qcapn(r)",
            "qrean(r)",
            "qtotn(r)",
            "bcap(r)",
            "xrea(r)",
            "ushnm(r)",
        ],
        [1, "qtot", 0, 79.62624, 1958.933, 83.0, 220571.3, 0.184284, 19.0],
        [2, "bx", 0, 79.62624, 1958.933, None, 220571.3, 0.184284, 19.0],
        [3, "ratings", 0, 79.62624, 1958.933, None, None, None, None],
        [4, "cap only", 0, 10.0, 0.0, None, None, None, None],
        [5, "reac only", 0, 0.0, 7.0, None, None, None, None],
        [6, "resonant", 0, 5.0, 5.0, None, 1.0, 1e6, 1.0],
    )
    shs = {o.name: o for o in parse_dgs_text(b.render()).objects("ElmShnt")}
    assert filter_q(shs["qtot"]) == 83.0
    assert filter_q(shs["bx"]) == pytest.approx(83.0, rel=1e-3)
    assert filter_q(shs["ratings"]) == pytest.approx(83.0, rel=1e-3)
    assert filter_q(shs["cap only"]) == 10.0
    assert filter_q(shs["reac only"]) == -7.0
    assert filter_q(shs["resonant"]) == 0.0


def test_reference_without_ip_ctrl_column() -> None:
    """An export without ``ip_ctrl`` (VeraGrid IEEE_39.dgs): the largest
    unit becomes the slack, even when PowerFactory's slack sits at the
    ``pgini = 0`` placeholder; ``--reference-unit`` restores the
    documented one."""

    def build() -> DgsFile:
        b = DgsBuilder()
        b.add("ElmTerm", ["ID(a:40)", "loc_name(a:40)", "uknom(r)"], [1, "A", 345])
        b.add(
            "ElmGenstat",
            ["ID(a:40)", "loc_name(a:40)", "sgn(r)", "pgini(r)"],
            [10, "G big", 1000, 1000],
            [11, "G slack", 700, 0],
        )
        for gid in (10, 11):
            b.connect(gid, 0, 1)
        return parse_dgs_text(b.render())

    net = extract_network(build())
    assert [u.name for u in net.units if u.reference] == ["G big"]
    assert net.approximations["reference machine chosen as the largest unit"] == 1
    net = extract_network(build(), ConvertOptions(reference_units=("G slack",)))
    assert [u.name for u in net.units if u.reference] == ["G slack"]
    assert net.approximations["reference machine chosen as the largest unit"] == 0
