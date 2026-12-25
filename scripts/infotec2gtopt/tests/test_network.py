# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Topology builder, per-unit data and 3-winding star (hand-checked)."""

from __future__ import annotations

import math
from datetime import date

import pytest

from infotec2gtopt._network import (
    BuildOptions,
    Network,
    _Index,
    build_network,
    islands,
    phase_shift_consistency,
    star_from_delta,
    tech_type,
)
from infotec2gtopt._parse import power_unit_factor
from infotec2gtopt._quality import Policy
from infotec2gtopt.tests.synthetic import (
    ficha,
    line_sheet,
    tr2_sheet,
    raw_fixture,
    row,
    section,
)


def _net(**kw: object) -> Network:
    return build_network(raw_fixture(), BuildOptions(**kw))  # type: ignore[arg-type]


def _bus(net: Network, name: str) -> int:
    return next(b.uid for b in net.buses if b.name == name)


def _branch(net: Network, name: str):  # noqa: ANN202
    return next(br for br in net.branches if br.name == name)


def test_buses_merge_bars_and_voltage_levels() -> None:
    net = _net()
    names = [b.name for b in net.buses]
    assert names[:4] == ["NORTE 220", "CENTRO 220", "CENTRO 66", "SUR 220"]
    norte = net.bus(_bus(net, "NORTE 220"))
    assert norte.barras == ["BA S/E NORTE 220KV BP1", "BA S/E NORTE 220KV BP2"]
    # the 230 kV step-up winding joins the PLANTA 220 kV bus (4.5 % apart)
    assert "PLANTA 230" not in names and "PLANTA 220" in names
    assert net.quality.events["bar_without_kv"] == 1
    assert len(net.islands) == 1 and net.islands[0]["buses"] == len(net.buses)


def test_line_series_sections_and_charging() -> None:
    net = _net()
    ln = _branch(net, "NORTE - CENTRO 220KV C1")
    # 50 + 30 km at 0.05 / 0.40 Ohm/km and 4 uS/km
    assert ln.r_ohm == pytest.approx(4.0)
    assert ln.x_ohm == pytest.approx(32.0)
    assert ln.b_us == pytest.approx(320.0)
    assert ln.length_km == 80
    # thermal limit: min over sections (1.0 / 0.9 kA summer) x 220 kV x sqrt3
    assert ln.rate_mva == pytest.approx(math.sqrt(3) * 220 * 0.9)
    assert ln.commissioning == date(2001, 1, 1)
    # charging Q = V^2 B: half at each end
    q = 220**2 * (320 + 160 + 80) * 1e-6 / 2  # NORTE ends of 3 lines
    assert net.bus(_bus(net, "NORTE 220")).charging_q == pytest.approx(q)
    # "1100 A" read as 1.1 kA
    assert _branch(net, "TAP ESTE - SUR 220KV").rate_mva == pytest.approx(
        math.sqrt(3) * 220 * 1.1
    )
    assert net.bus(_bus(net, "TAP ESTE 220")).kind == "tap"


def test_policy_and_plausibility() -> None:
    net = _net()
    # rejected R (0.9) falls back to the 220 kV typical 0.06 Ohm/km
    assert _branch(net, "CENTRO - SUR 220KV C1").r_ohm == pytest.approx(6.0)
    assert net.quality.events["line.r_per_km.rejected_fallback"] == 1
    # X = 40 Ohm/km is implausible -> typical 0.40
    assert _branch(net, "NORTE - PLANTA 220KV").x_ohm == pytest.approx(8.0)
    cov = net.quality.coverage()["line"]["x_per_km"]["outcomes"]
    assert cov["typical"] == 1
    assert net.quality.events["line_end_unresolved"] == 1

    use = _net(policy=Policy(rejected="use"))
    assert use.quality.events["line_r_implausible_replaced"] == 1  # 0.9 Ohm/km
    use = _net(policy=Policy(rejected="use"), implausible="keep")
    assert _branch(use, "CENTRO - SUR 220KV C1").r_ohm == pytest.approx(90.0)
    keep = _net(implausible="keep")
    assert _branch(keep, "NORTE - PLANTA 220KV").x_ohm == pytest.approx(800.0)
    skip = _net(policy=Policy(rejected="skip", missing="drop"))
    assert "CENTRO - SUR 220KV C1" not in [b.name for b in skip.branches]
    assert skip.quality.events["line_section_dropped"] == 1
    with pytest.raises(ValueError, match="rejected"):
        Policy(rejected="maybe")
    with pytest.raises(ValueError, match="missing"):
        Policy(missing="maybe")


def test_seasons() -> None:
    ln = "NORTE - TAP ESTE 220KV"
    assert _branch(_net(season="winter"), ln).rate_mva == pytest.approx(
        math.sqrt(3) * 220 * 1.2
    )
    assert _branch(_net(season="min"), ln).rate_mva == pytest.approx(
        math.sqrt(3) * 220 * 1.0
    )


def test_two_winding_transformer_per_unit() -> None:
    net = _net()
    t = _branch(net, "CENTRO 220/66KV 100MVA 1")
    zb = 220**2 / 100  # Ohm on the 220 kV rated side, 100 MVA
    r_pct = 300 / (100 * 1000) * 100  # Pcu 300 kW on 100 MVA -> 0.3 %
    assert t.r_ohm == pytest.approx(r_pct / 100 * zb)
    assert t.x_ohm == pytest.approx(math.sqrt(10**2 - r_pct**2) / 100 * zb)
    assert t.tap_ratio == pytest.approx(1.0)
    assert (t.tap_min, t.tap_max, t.tap_steps) == (0.9, 1.1, 16)
    assert t.oltc and t.tap_side == "hv"
    assert t.phase_shift_deg == 0.0  # default: shifts not emitted
    up = _branch(net, "PLANTA 230/13.8KV 150MVA")
    assert up.tap_ratio == pytest.approx(230 / 220, rel=1e-6)
    assert up.tap_min is None  # no tap range given
    # no copper losses -> typical X/R of a 230 kV unit
    assert up.x_ohm / up.r_ohm == pytest.approx(40.0)
    assert up.kv == 220.0


def test_phase_shift_from_vector_group() -> None:
    net = _net(phase_shift="vector-group")
    assert _branch(net, "CENTRO 220/66KV 100MVA 1").phase_shift_deg == 30.0
    assert _branch(net, "PLANTA 230/13.8KV 150MVA").phase_shift_deg == -30.0
    assert _branch(net, "SUR 220/66/13.2KV 120MVA L").phase_shift_deg == 30.0
    assert _branch(net, "SUR 220/66/13.2KV 120MVA M").phase_shift_deg == 0.0
    assert net.checks["phase_shift_loops"] == {"loops": 1, "inconsistent": 0}


def test_star_equivalent() -> None:
    (r1, x1), (r2, x2), (r3, x3) = star_from_delta(
        (0.0, 0.12), (0.0, 0.18), (0.0, 0.27)
    )
    assert (x1, x2, x3) == pytest.approx((0.105, 0.015, 0.165))
    assert (r1, r2, r3) == (0.0, 0.0, 0.0)
    net = _net()
    zb = 220**2 / 120
    h = _branch(net, "SUR 220/66/13.2KV 120MVA H")
    m = _branch(net, "SUR 220/66/13.2KV 120MVA M")
    lo = _branch(net, "SUR 220/66/13.2KV 120MVA L")
    # pair impedances on 120 MVA: 12 %, 6 % x 3 = 18 %, 9 % x 3 = 27 %
    assert math.hypot(h.r_ohm, h.x_ohm) == pytest.approx(0.105 * zb, rel=1e-6)
    assert math.hypot(m.r_ohm, m.x_ohm) == pytest.approx(0.015 * zb, rel=1e-6)
    assert math.hypot(lo.r_ohm, lo.x_ohm) == pytest.approx(0.165 * zb, rel=1e-6)
    star = net.bus(h.bus_b)
    assert star.kind == "star" and m.bus_a == star.uid and lo.bus_a == star.uid
    assert (h.tap_min, h.tap_max) == (0.9, 1.1)
    assert lo.rate_mva == 40.0


def test_units_and_reactive_sources() -> None:
    net = _net()
    u = {x.name: x for x in net.units}
    g1 = u["PLANTA U1"]
    assert net.bus(g1.bus).name == "PLANTA 13.8"
    assert (g1.pmax, g1.smax, g1.pf) == (135.0, 150.0, 0.9)
    q = 150 * math.sqrt(1 - 0.81)
    assert g1.qmax == pytest.approx(q, abs=1e-3)
    assert g1.qmin == pytest.approx(-0.5 * q, abs=1e-3)
    assert g1.vmin_pu == pytest.approx(0.9) and g1.vmax_pu == pytest.approx(1.05)
    assert g1.tech == "thermal" and g1.q_approx
    pv = u["PFV SUR"]
    assert pv.tech == "solar" and pv.pf == 0.95 and pv.qmin == -pv.qmax
    assert pv.smax == pytest.approx(40 / 0.95, abs=1e-3)
    svc = u["CER S/E CENTRO 66KV"]
    assert (svc.kind, svc.pmax, svc.qmin, svc.qmax) == ("svc", 0.0, -20.0, 30.0)
    assert net.bus(_bus(net, "SUR 220")).shunt_q == pytest.approx(-20.0)
    assert net.bus(_bus(net, "CENTRO 66")).shunt_q == pytest.approx(10.0)
    assert net.quality.events["series_capacitors_not_modelled"] == 1


def test_switched_shunts_and_line_reactors() -> None:
    raw = raw_fixture()
    for r in raw.fichas[("secciones-tramos", 4, "general")].values():
        if r.get("id_concepto") == 271:
            r["valor_texto"] = "15"
    net = build_network(raw, BuildOptions(shunt_mode="switched", line_reactors="ficha"))
    sw = [u for u in net.units if u.kind == "switched_shunt"]
    assert sorted((u.qmin, u.qmax) for u in sw) == [(-20.0, 0.0), (0.0, 10.0)]
    assert net.bus(_bus(net, "NORTE 220")).shunt_q == pytest.approx(-15.0)
    assert net.quality.events["line_reactor_in_ficha"] == 1


def test_commissioning_and_states() -> None:
    raw = raw_fixture()
    sheet = raw.fichas[("transformadores-2d", 1, "general")]
    for r in sheet.values():
        if r.get("id_concepto") == 487:
            r["valor_texto"] = "RF"
    net = build_network(raw, BuildOptions(as_of=date(2004, 1, 1)))
    names = [b.name for b in net.branches]
    assert "CENTRO 220/66KV 100MVA 1" not in names  # commissioned 2005
    assert "SUR 220/66/13.2KV 120MVA H" not in names  # 2009
    net = build_network(raw)
    t = _branch(net, "CENTRO 220/66KV 100MVA 1")
    assert not t.in_service
    assert net.quality.events["transformer_cold_reserve_open"] == 1
    for r in sheet.values():
        if r.get("id_concepto") == 487:
            r["valor_texto"] = "RS"
    net = build_network(raw)
    assert net.quality.events["transformer_retired"] == 1
    assert net.quality.events["unit_moved_to_connected_bus"] == 2


def test_degenerate_records() -> None:
    raw = raw_fixture()
    raw.lists["transformadores_2d"] += [
        {"id": 50, "nombre": "SIN SITIO", "id_conexion1": 999},
        {"id": 51, "nombre": "SIN KV", "id_subestacion": 1},
        {"id": 52, "nombre": "NORTE 220/220KV 50MVA", "id_subestacion": 1},
        {"id": 53, "nombre": "NORTE 220/66KV", "id_subestacion": 1},
        {"id": 54, "nombre": "NORTE 66/220KV 30MVA", "id_conexion1": 106},
    ]
    raw.fichas[("transformadores-2d", 54, "general")] = ficha(
        row(None, "2.8 Impedancia de secuencia positiva ... tap máxima tensión", "9"),
        row(None, "2.8 Impedancia de secuencia positiva ... tap mínima tensión", "11"),
    )
    raw.lists["transformadores_3d"] += [
        {"id": 60, "nombre": "X", "id_conexion1": 999},
        {"id": 61, "nombre": "Y 220KV", "id_subestacion": 1},
        {"id": 62, "nombre": "Z 220/220/13KV 10MVA", "id_subestacion": 1},
        {"id": 63, "nombre": "W 220/66/66KV", "id_subestacion": 1},
        {"id": 64, "nombre": "V 220/66KV 30MVA", "id_subestacion": 1},
    ]
    raw.lists["unidades"] += [
        {"id": 70, "nombre": "SIN SITIO", "id_conexion1": 999},
        {"id": 71, "nombre": "SIN P", "id_conexion1": 105},
        {"id": 72, "nombre": "SIN KV", "id_conexion1": 107},
        {"id": 73, "nombre": "PUNTO", "id_conexion1": 108},
        {"id": 74, "nombre": "SOLO S", "id_conexion1": 101},
        {"id": 75, "nombre": "TEXTO", "tipo_tecnologia_nombre": "Eólica"},
        {"id": 76, "nombre": "SIN KV EN SITIO", "id_conexion1": 101},
    ]
    raw.fichas[("unidades-generadoras", 72, "general")] = ficha(
        row(311, "pmax", "5"),
    )
    raw.fichas[("unidades-generadoras", 74, "general")] = ficha(
        row(1581, "smax", "10"), row(1417, "kv", "66")
    )
    raw.fichas[("unidades-generadoras", 75, "general")] = ficha(
        row(311, "pmax", "5"),
        row(1580, "Puntos de conexión al SI", "S/E SUR 220KV"),
        row(1418, "Fecha de entrada en operación", "2050"),
    )
    raw.fichas[("unidades-generadoras", 76, "general")] = ficha(row(311, "pmax", "3"))
    raw.lists["reactores"] += [
        {"id": 80, "nombre": "RE SIN SITIO"},
        {"id": 81, "nombre": "RE SIN Q", "id_subestacion": 1},
        {"id": 82, "nombre": "RE 66KV", "id_subestacion": 2},
        {"id": 83, "nombre": "RE FUTURO 220KV 5MVAR", "id_subestacion": 1},
    ]
    raw.fichas[("reactores", 82, "general")] = ficha(
        row(196, "Reactivos por paso", "5"), row(195, "Máximo número de pasos", "2")
    )
    raw.fichas[("reactores", 83, "general")] = ficha(
        row(1307, "Fecha de entrada en operación", "2099")
    )
    raw.lists["cer"] += [
        {"id": 90, "nombre": "CER SIN SITIO"},
        {"id": 91, "nombre": "CER 66KV 15MVAR", "id_subestacion": 2},
        {"id": 92, "nombre": "CER SIN DATOS", "id_subestacion": 2},
    ]
    raw.lists["condensadores_sincronos"] = [
        {"id": 1, "nombre": "CSI S/E CENTRO", "id_conexion": 101}
    ]
    raw.fichas[("condensadores-sincronos", 1, "general")] = ficha(
        row(None, "Tensión nominal", "66"), row(None, "Potencia aparente", "50")
    )
    raw.lists["secciones_tramos"] += [
        {"id": 200, "tramo_id": 30, "nombre": "SIN KV", "tramo_extremo1": "Paño : S/E NORTE J1",
         "tramo_extremo2": "Paño : S/E SUR J1"},
        {"id": 201, "tramo_id": 31, "nombre": "SIN LARGO 220KV",
         "tramo_extremo1": "Paño : S/E NORTE J1", "tramo_extremo2": "Paño : S/E SUR J1"},
        {"id": 202, "tramo_id": 32, "nombre": "LAZO 220KV",
         "tramo_extremo1": "Paño : S/E NORTE J1", "tramo_extremo2": "Paño : S/E NORTE J2"},
        {"id": 203, "tramo_id": 33, "nombre": "FUTURA 220KV",
         "tramo_extremo1": "Punto : P1", "tramo_extremo2": "Tap : TAP OESTE/NOPE"},
        {"id": 204, "tramo_id": 34, "nombre": "SIN SUB 220KV",
         "tramo_extremo1": "Paño : S/E ATLANTIDA J1", "tramo_extremo2": "Paño : NORTE"},
        {"id": 205, "nombre": "SIN TRAMO"},
    ]  # fmt: skip
    raw.fichas[("secciones-tramos", 201, "general")] = ficha(
        row(124, "1.41 Longitud estimada del trazado", "NO APLICA")
    )
    raw.fichas[("secciones-tramos", 202, "general")] = ficha(
        row(123, "1.2 Longitud conductor", "10")
    )
    raw.fichas[("secciones-tramos", 203, "general")] = ficha(
        row(123, "1.2 Longitud conductor", "10"),
        row(1187, "1.22 Fecha de entrada en operación", "2077"),
        row(1081, "verano", "0"),
    )
    net = build_network(raw, BuildOptions(as_of=date(2030, 1, 1)))
    ev = net.quality.events
    for key in (
        "transformer_site_unresolved",
        "transformer_without_kv",
        "transformer_same_bus",
        "transformer3w_site_unresolved",
        "transformer3w_without_kv",
        "transformer3w_same_bus",
        "transformer3w_without_rating",
        "unit_site_unresolved",
        "unit_without_pmax",
        "unit_kv_missing_site_bus",
        "unit_kv_missing_new_bus",
        "unit_not_yet_commissioned",
        "reactor_site_unresolved",
        "reactor_without_q_or_kv",
        "reactor_not_yet_commissioned",
        "svc_site_unresolved",
        "svc_without_q_or_kv",
        "svc_q_from_rating",
        "synchronous_condenser_q_from_rating",
        "line_section_without_kv",
        "line_section_length_assumed",
        "line_self_loop",
        "line_not_yet_commissioned",
        "line_dropped",
    ):
        assert ev[key] >= 1, key
    t = _branch(net, "NORTE 66/220KV 30MVA")
    assert net.bus(t.bus_a).kv == 220.0  # windings sorted HV first
    assert "transformer_z_typical" in ev  # 53: no sheet at all
    assert any(u.name == "SOLO S" and u.pmax == pytest.approx(9.0) for u in net.units)


def test_islands_and_loops_helpers() -> None:
    net = _net()
    for br in net.branches:
        if br.name.startswith("CENTRO 220/66"):
            br.in_service = False
    isl = islands(net)
    assert isl[0]["buses"] == len(net.buses) - 1
    assert len(islands(net, in_service_only=False)) == 1
    t = _branch(net, "SUR 220/66/13.2KV 120MVA M")
    t.notes = ["clock=5"]
    assert phase_shift_consistency(net)["inconsistent"] == 0
    # close a loop through two transformers with different clocks
    t2 = _branch(net, "CENTRO 220/66KV 100MVA 1")
    t2.in_service = True
    t2.notes = ["clock=1"]
    net.branches.append(
        type(t)(uid=99, name="tie", kind="line", bus_a=t2.bus_b, bus_b=t.bus_b,
                kv=66.0, r_ohm=1.0, x_ohm=1.0)
    )  # fmt: skip
    assert phase_shift_consistency(net)["inconsistent"] == 1


@pytest.mark.parametrize(
    ("text", "tag"),
    [
        ("Hidroeléctrica de Pasada", "hydro"),
        ("Solar Fotovoltaica", "solar"),
        ("Eólica", "wind"),
        ("Almacenamiento", "storage"),
        ("Geotérmica", "geothermal"),
        ("Termoeléctrica", "thermal"),
        ("Biomasa", "thermal"),
        ("Otra", "other"),
    ],
)
def test_tech_type(text: str, tag: str) -> None:
    assert tech_type(text) == tag


def test_rejected_value_kept_without_alternative() -> None:
    raw = raw_fixture()
    for rec in raw.lists["transformadores_2d"]:
        if rec["id"] == 2:
            rec["nombre"] = "T2D S/E PLANTA KT1"  # no kV in the name
    sheet = raw.fichas[("transformadores-2d", 2, "general")]
    for r in sheet.values():
        if r.get("id_concepto") in (46, 24):
            r["estado_certificacion_nombre"] = "Rechazado"
    net = build_network(raw)
    assert "T2D S/E PLANTA KT1" in [b.name for b in net.branches]
    assert net.quality.events["transformer.kv_hv.kept_no_alternative"] == 1
    assert net.quality.events["transformer_without_kv"] == 0
    net = build_network(raw, BuildOptions(policy=Policy(rejected="skip")))
    assert net.quality.events["transformer_without_kv"] == 1


def test_cable_values_kept_absurd_b_replaced() -> None:
    raw = raw_fixture()
    raw.fichas[("secciones-tramos", 4, "general")] = line_sheet(
        "220", "40", "0,06", "0,12", "80"
    )  # XLPE cable: kept as given
    raw.fichas[("secciones-tramos", 5, "general")] = line_sheet(
        "220", "60", "0,06", "0,23", "49900"
    )  # a total entered as per km: replaced
    net = build_network(raw)
    ev = net.quality.events
    assert ev["line_b_implausible_cable"] == 1
    assert ev["line_x_implausible_cable"] == 1
    assert ev["line_b_implausible_replaced"] == 1
    bs = sorted(br.b_us for br in net.branches if br.kind == "line")
    assert max(bs) < 49900.0


def test_duplicate_plant_switchyard_merged() -> None:
    raw = raw_fixture()
    raw.lists["subestaciones"] = [
        {**s, "nombre": "S/E CENTRAL NORTE (GENERADORA)"} if s["id"] == 4 else s
        for s in raw.lists["subestaciones"]
    ]
    raw.lists["secciones_tramos"] = [
        s for s in raw.lists["secciones_tramos"] if s["id"] != 6
    ]  # the plant's only line is listed at the other substation record
    net = build_network(raw)
    assert net.quality.events["switchyard_merged"] == 1
    t = _branch(net, "PLANTA 230/13.8KV 150MVA")
    assert net.bus(t.bus_a).name == "NORTE 220"
    assert net.islands[0]["units"] == len(net.units)  # one island again
    kept = build_network(raw, BuildOptions(merge_switchyards=False))
    assert kept.quality.events["switchyard_merged"] == 0
    assert len(kept.islands) > len(net.islands) - 1


def test_line_ends_from_the_line_name() -> None:
    """Both bays at NORTE (a self-loop) but the name says NORTE - SUR;
    unknown bays, the name gives the ends; a lost line is listed."""
    raw = raw_fixture()
    raw.lists["secciones_tramos"] += [
        section(31, 31, "NORTE - SUR 220KV C9", "Paño : PA S/E NORTE J1/PA001N",
                "Paño : PA S/E NORTE J1/PA001N"),
        section(32, 32, "CENTRO - SUR 220KV C8", "Paño : X/NOPE1", "Paño : Y/NOPE2"),
    ]  # fmt: skip
    for sid in (31, 32):
        raw.fichas[("secciones-tramos", sid, "general")] = line_sheet(
            "220", "10", "0,05", "0,4", "4"
        )
    net = build_network(raw)
    ev = net.quality.events
    assert ev["line_self_loop_fixed_by_name"] == 1
    assert ev["line_end_from_name"] >= 1
    names = {b.uid: b.name for b in net.buses}
    c9 = _branch(net, "NORTE - SUR 220KV C9")
    assert {names[c9.bus_a], names[c9.bus_b]} == {"NORTE 220", "SUR 220"}
    c8 = _branch(net, "CENTRO - SUR 220KV C8")
    assert {names[c8.bus_a], names[c8.bus_b]} == {"CENTRO 220", "SUR 220"}
    lost = net.checks["line_problems"]
    assert {"line": "ROTA 220KV", "problem": "end_unresolved"}.items() <= lost[
        0
    ].items()


def test_circuit_split_at_a_tap_named_in_its_sections() -> None:
    """Both sections carry the circuit's bays (NORTE / SUR); the section
    names put TAP ESTE between them: two lines through the tap."""
    raw = raw_fixture()
    ends = ("Paño : PA S/E NORTE J1/PA001N", "Paño : PA S/E SUR J1/PA001S")
    s1 = section(41, 40, "NORTE - TAP ESTE 220KV C7", *ends, 1)
    s2 = section(42, 40, "TAP ESTE - SUR 220KV C7", *ends, 2)
    for s in (s1, s2):
        s["tramo_nombre"] = "NORTE - SUR 220KV C7"
        raw.fichas[("secciones-tramos", s["id"], "general")] = line_sheet(
            "220", "10", "0,05", "0,4", "4"
        )
    raw.lists["secciones_tramos"] += [s1, s2]
    net = build_network(raw)
    assert net.quality.events["line_split_at_tap"] == 1
    names = {b.uid: b.name for b in net.buses}
    got = {
        br.name: {names[br.bus_a], names[br.bus_b]}
        for br in net.branches
        if br.name.startswith("NORTE - SUR 220KV C7")
    }
    assert got == {
        "NORTE - SUR 220KV C7 [1]": {"NORTE 220", "TAP ESTE 220"},
        "NORTE - SUR 220KV C7 [2]": {"TAP ESTE 220", "SUR 220"},
    }


def test_section_bypassing_a_tap_takes_it_from_the_name() -> None:
    """A one-section circuit ``TAP ESTE - SUR`` whose bays say NORTE /
    SUR: the end at the tap's place in the name becomes the tap; a name
    whose other end disagrees with the bays is left alone."""
    raw = raw_fixture()
    ends = ("Paño : PA S/E NORTE J1/PA001N", "Paño : PA S/E SUR J1/PA001S")
    raw.lists["secciones_tramos"] += [
        section(51, 50, "TAP ESTE - SUR 220KV C6", *ends),
        section(52, 51, "TAP ESTE - CENTRO 220KV C5", *ends),
    ]
    for sid in (51, 52):
        raw.fichas[("secciones-tramos", sid, "general")] = line_sheet(
            "220", "10", "0,05", "0,4", "4"
        )
    net = build_network(raw)
    assert net.quality.events["line_tap_from_name"] == 1
    names = {b.uid: b.name for b in net.buses}
    c6 = _branch(net, "TAP ESTE - SUR 220KV C6")
    assert {names[c6.bus_a], names[c6.bus_b]} == {"TAP ESTE 220", "SUR 220"}
    c5 = _branch(net, "TAP ESTE - CENTRO 220KV C5")
    assert {names[c5.bus_a], names[c5.bus_b]} == {"NORTE 220", "SUR 220"}


def test_device_at_equipment_voltage_goes_to_the_system_bus() -> None:
    """A reactor sheet giving Um = 245 kV lands on SUR 220, not on a new,
    unconnected SUR 245 bus."""
    raw = raw_fixture()
    raw.fichas[("reactores", 1, "general")] = ficha(
        row(1300, "8.5.3 Tensión nominal", "245"),
        row(187, "8.5.6 Capacidad total del reactor", "20"),
    )
    net = build_network(raw)
    assert net.quality.events["device_kv_rated_mapped"] == 1
    assert all(b.name != "SUR 245" for b in net.buses)
    sur = next(b for b in net.buses if b.name == "SUR 220")
    assert sur.shunt_q == pytest.approx(-20.0 * (220 / 245) ** 2)


def test_device_with_no_level_at_its_site_goes_to_the_hv_bus() -> None:
    raw = raw_fixture()
    raw.fichas[("reactores", 1, "general")] = ficha(
        row(1300, "8.5.3 Tensión nominal", "123"),
        row(187, "8.5.6 Capacidad total del reactor", "20"),
    )
    net = build_network(raw)
    assert net.quality.events["device_kv_not_at_site"] == 1
    assert all(b.name != "SUR 123" for b in net.buses)
    sur = next(b for b in net.buses if b.name == "SUR 220")
    assert sur.shunt_q == pytest.approx(-20.0)  # rating kept


def _reactor_q(
    name: str, q_text: str, kv: str = "220", svc_at_sur: bool = False, **kw: object
) -> tuple[float, dict[str, int]]:
    raw = raw_fixture()
    if svc_at_sur:
        raw.lists["cer"].append({"id": 2, "nombre": "CER S/E SUR", "id_conexion": 103})
    raw.lists["reactores"][0]["nombre"] = name
    raw.fichas[("reactores", 1, "general")] = ficha(
        row(1300, "8.5.3 Tensión nominal", kv),
        row(187, "8.5.6 Capacidad total del reactor", q_text),
    )
    net = build_network(raw, BuildOptions(**kw))  # type: ignore[arg-type]
    sur = next(b for b in net.buses if b.name == "SUR 220")
    return sur.shunt_q, net.quality.events


def test_single_phase_reactor_sheet_is_a_third_of_the_bank() -> None:
    q, ev = _reactor_q("RE S/E SUR K10Z 25MVAR", "25 (Unidad Monofásica)")
    assert q == pytest.approx(-75.0) and ev["reactor_single_phase_x3"] == 1
    q, _ = _reactor_q(
        "RE S/E SUR K10Z", "25 (Unidad Monofásica)", single_phase_banks=False
    )
    assert q == pytest.approx(-25.0)


@pytest.mark.parametrize(
    "name", ["RE S/E SUR K7Z-R 25MVAR", "RE S/E SUR KZR-1", "RE S/E SUR R-R2",
             "RE S/E SUR KZR 525KV", "RE S/E SUR KZ1- KZ2 RESESRVA"],
)  # fmt: skip
def test_spare_reactor_units_are_left_out(name: str) -> None:
    q, ev = _reactor_q(name, "20")
    assert q == pytest.approx(0.0) and ev["reactor_spare_skipped"] == 1
    q, _ = _reactor_q(name, "20", skip_spare_shunts=False)
    assert q == pytest.approx(-20.0)


def test_mv_reactor_at_a_hv_only_svc_site_is_left_out() -> None:
    q, ev = _reactor_q("RE S/E SUR E1Z", "19", kv="24", svc_at_sur=True)
    assert q == pytest.approx(0.0) and ev["reactor_mv_at_hv_skipped"] == 1
    q, _ = _reactor_q(
        "RE S/E SUR E1Z", "19", kv="24", svc_at_sur=True, skip_mv_shunt_at_hv=False
    )
    assert q == pytest.approx(-19.0)
    q, ev = _reactor_q("RE S/E SUR E1Z", "19", kv="24")  # no SVC there: kept
    assert q == pytest.approx(-19.0) and "reactor_mv_at_hv_skipped" not in ev


def test_reactor_voltage_in_the_name_beats_a_mv_sheet_value() -> None:
    q, ev = _reactor_q("RE S/E SUR KZ5 220KV 20MVAR", "20", kv="7,2", svc_at_sur=True)
    assert q == pytest.approx(-20.0) and ev["reactor_kv_from_name"] == 1


def _unit_q(
    smax: str, pf: str, tech: str = "Termoeléctrica", **kw: object
) -> tuple[float, float, dict[str, int]]:
    """(qmin, qmax, events) of PLANTA U1 rebuilt from one sheet."""
    raw = raw_fixture()
    raw.lists["unidades"][0]["tipo_tecnologia_nombre"] = tech
    rows = [row(311, "11.1.4 Potencia máxima bruta", "100")]
    if smax:
        rows.append(row(1581, "11.1.3 Potencia aparente máxima", smax))
    if pf:
        rows.append(row(317, "11.1.9 Factor de potencia nominal", pf))
    raw.fichas[("unidades-generadoras", 1, "general")] = ficha(*rows)
    raw.fichas.pop(("unidades-generadoras", 1, "generadores"), None)
    net = build_network(raw, BuildOptions(**kw))  # type: ignore[arg-type]
    u = next(x for x in net.units if x.name == "PLANTA U1")
    return u.qmin or 0.0, u.qmax or 0.0, net.quality.events


INV = 0.95 * 100 * math.tan(math.acos(0.95))  # NTSyCS Art. 3-9 at Pnom 100
SYN = 100 * math.tan(math.acos(0.92))  # NTSyCS Art. 3-7
SMX = math.sqrt(120**2 - 100**2)


@pytest.mark.parametrize(
    ("smax", "pf", "tech", "rule", "qmax", "qmin"),
    [
        ("125", "0,8", "Termoeléctrica", "sheet_pf", 75.0, -37.5),
        ("125", "", "Termoeléctrica", "smax", 75.0, -37.5),
        ("125", "1", "Termoeléctrica", "smax", 75.0, -37.5),
        ("", "", "Termoeléctrica", "ntsycs_synchronous", SYN, -0.5 * SYN),
        ("120", "", "Hidroeléctrica", "smax", SMX, -0.5 * SMX),
        ("100", "1", "Solar Fotovoltaica", "ntsycs_inverter", INV, -INV),
        ("", "", "Eólica", "ntsycs_inverter", INV, -INV),
        ("", "0,8", "Almacenamiento", "sheet_pf", 75.0, -75.0),
    ],
)  # fmt: skip
def test_unit_q_capability_rules(
    smax: str, pf: str, tech: str, rule: str, qmax: float, qmin: float
) -> None:
    lo, hi, ev = _unit_q(smax, pf, tech)
    assert ev[f"unit_q_{rule}"] >= 1
    assert hi == pytest.approx(qmax, abs=1e-3)
    assert lo == pytest.approx(qmin, abs=1e-3)


def test_unit_q_legacy_keeps_unity_pf_inverter_at_zero() -> None:
    lo, hi, ev = _unit_q("100", "1", "Solar Fotovoltaica", q_defaults="legacy")
    assert (lo, hi) == (0.0, 0.0) and ev["unit_q_legacy"] >= 1


def test_transformer_impedance_base_in_kva_is_replaced_by_the_rating() -> None:
    """The sheet's impedance base 0,1 (MVA) for a 100 MVA unit: x on the
    rating, not 1000x too large."""

    def x_of(base: str, fix: bool = True) -> tuple[float, int]:
        raw = raw_fixture()
        raw.fichas[("transformadores-2d", 1, "general")] = tr2_sheet(
            "220", "66", "100", "10", "300", "220±8x1,25%", "YNd1"
        )
        sheet = raw.fichas[("transformadores-2d", 1, "general")]
        for r in sheet.values():
            if r.get("id_concepto") == 33:
                r["valor_texto"] = base
        net = build_network(raw, BuildOptions(fix_z_base=fix))
        br = next(b for b in net.branches if b.kind == "transformer" and b.kv == 220.0)
        return br.x_ohm, net.quality.events.get("transformer_z_base_implausible", 0)

    x_ok, n_ok = x_of("100")
    x_bad, n_bad = x_of("0,1")
    assert x_bad == pytest.approx(x_ok) and n_ok == 0 and n_bad == 1
    x_keep, n_keep = x_of("0,1", fix=False)
    assert x_keep == pytest.approx(1000.0 * x_ok, rel=1e-3) and n_keep == 0


def test_tap_off_name_finds_the_tap_without_off() -> None:
    """A line name end ``TAP OFF ESTRUCTURA 9`` is the tap ``TAP ESTRUCTURA 9``."""
    raw = raw_fixture()
    raw.lists["taps"] = [*raw.items("taps"), {"id": 77, "nombre": "TAP ESTRUCTURA 9"}]
    idx = _Index(raw)
    assert idx.site_of_name_part("TAP OFF ESTRUCTURA 9") == ("tap", 77)


def test_unrecorded_tap_is_the_tap_off_substation() -> None:
    raw = raw_fixture()
    raw.lists["subestaciones"].append({"id": 991, "nombre": "TAP OFF MAURO"})
    idx = _Index(raw)
    assert idx.site_of_end("Tap: TAP MAURO C1") == ("sub", 991)
    assert idx.site_of_end("Tap: TAP MAURO C2") == ("sub", 991)
    assert idx.site_of_end("Tap: TAP NADA C1") == ("tapname", "tapnadac1")
    old = _Index(raw, tap_to_sub=False)
    assert old.site_of_end("Tap: TAP MAURO C1") == ("tapname", "tapmauroc1")


def test_generic_substation_name_matches_only_exactly() -> None:
    """A registry substation called just ``TAP OFF`` takes ``TAP OFF B1``
    (its own bay) but not the ``TAP OFF QUILPUE`` end of another line."""
    raw = raw_fixture()
    raw.lists["subestaciones"].append({"id": 990, "nombre": "TAP OFF"})
    idx = _Index(raw)
    assert idx.site_of_sub_text("TAP OFF B1") == ("sub", 990)
    assert idx.site_of_sub_text("TAP OFF (50HZ)") == ("sub", 990)
    assert idx.site_of_sub_text("TAP OFF QUILPUE J1") is None
    assert idx.site_of_sub_text("TAP OFF QUILPUE") is None
    old = _Index(raw, ())
    assert old.site_of_sub_text("TAP OFF QUILPUE J1") == ("sub", 990)


def _with_rows(raw, key: tuple, rows: list[dict]):  # noqa: ANN001, ANN202
    sheet = raw.fichas[key]
    for r in rows:
        sheet[str(len(sheet) + 1000)] = r
    return raw


_NEXT = "3.3 Capacidad máxima con refrigeración forzada"
_NEXT_SUFFIX = "(siguientes etapas)"


def test_transformer3w_rating_uses_forced_cooling() -> None:
    """Each winding takes the largest of its nominal (ONAN) and forced-
    cooling capacities (LOS ALMENDROS 220/110KV 400MVA 1 + UR: sheet 3.1
    300 / 300 / 90 MVA, 3.2 400 / 400 / 120 MVA; it was rated 300 MVA).
    The impedance base stays the nominal AT capacity."""
    base = _net()
    h0 = _branch(base, "SUR 220/66/13.2KV 120MVA H")
    raw = _with_rows(raw_fixture(), ("transformadores-3d", 1, "general"), [
        row(1208, "3.2 Capacidad máxima con refrigeración forzada AT", "160"),
        row(1209, "3.2 Capacidad máxima con refrigeración forzada MT", "160"),
        row(1210, "3.2 Capacidad máxima con refrigeración forzada BT", "50"),
        row(1217, f"{_NEXT} AT {_NEXT_SUFFIX}", "NO APLICA"),
        row(1218, f"{_NEXT} MT {_NEXT_SUFFIX}", "200"),
        row(1219, f"{_NEXT} BT {_NEXT_SUFFIX}", "NO APLICA"),
    ])  # fmt: skip
    net = build_network(raw, BuildOptions())
    h = _branch(net, "SUR 220/66/13.2KV 120MVA H")
    m = _branch(net, "SUR 220/66/13.2KV 120MVA M")
    lo = _branch(net, "SUR 220/66/13.2KV 120MVA L")
    assert (h.rate_mva, m.rate_mva, lo.rate_mva) == (160.0, 200.0, 50.0)
    assert (h.r_ohm, h.x_ohm) == pytest.approx((h0.r_ohm, h0.x_ohm))
    assert h0.rate_mva == 120.0  # no forced-cooling rows: nominal


def test_transformer3w_forced_below_nominal_keeps_nominal() -> None:
    """A per-phase forced value (BUIN 220/110/13.8KV 400MVA 1: 3.2 = 133
    MVA of a single-phase unit) never lowers the nominal rating."""
    raw = _with_rows(raw_fixture(), ("transformadores-3d", 1, "general"), [
        row(1208, "3.2 Capacidad máxima con refrigeración forzada AT", "40"),
    ])  # fmt: skip
    net = build_network(raw, BuildOptions())
    assert _branch(net, "SUR 220/66/13.2KV 120MVA H").rate_mva == 120.0


def test_transformer2w_forced_rating_not_hidden_by_no_aplica() -> None:
    """2.4 (ONAF II) "NO APLICA" must not hide the 2.2 forced-cooling
    capacity (T2D S/E OCHAGAVIA AT1: 2.1 30, 2.2 40 MVA, rated 30)."""

    def rate(rows: list[dict]) -> float:
        raw = raw_fixture()
        raw.fichas[("transformadores-2d", 1, "general")] = tr2_sheet(
            "220", "66", "100", "10", "300", "220±8x1,25%", "YNd1"
        )
        _with_rows(raw, ("transformadores-2d", 1, "general"), rows)
        net = build_network(raw, BuildOptions())
        br = next(b for b in net.branches if b.kind == "transformer" and b.kv == 220.0)
        return br.rate_mva

    f1 = row(25, "2.2 Capacidad máxima con refrigeración forzada AT", "125")
    na = row(
        553, "2.4 Capacidad nominal con refrigeración forzada (ONAF II)", "NO APLICA"
    )
    f2 = row(553, "2.4 Capacidad nominal con refrigeración forzada (ONAF II)", "150")
    assert rate([]) == 100.0
    assert rate([na, f1]) == 125.0
    assert rate([f1, f2]) == 150.0


def test_active_compensator_rating_in_kw_becomes_mvar() -> None:
    """Infotécnica lists battery PCS as active compensators with their DC
    rating in kW: 12800 kW is +-12.8 MVAr, never +-12800."""
    raw = raw_fixture()
    raw.lists["compensadores_activos"] = [
        {"id": 7, "nombre": "CA S/E CENTRO ET1", "id_conexion": 101}
    ]
    kw = row(
        2375, "16.3 Capacidad nominal potencia del banco de baterías (DC)", "12800"
    )
    kw["unidad_nemo"] = "[kW]"
    raw.fichas[("compensadores-activos", 7, "general")] = ficha(
        kw, row(2376, "16.4 Tensión nominal del punto de conexión al SI", "66")
    )
    net = build_network(raw, BuildOptions(as_of=date(2030, 1, 1)))
    (u,) = [u for u in net.units if u.name == "CA S/E CENTRO ET1"]
    assert (u.qmin, u.qmax) == (pytest.approx(-12.8), pytest.approx(12.8))


def test_power_unit_factor() -> None:
    assert power_unit_factor("[kW]") == pytest.approx(1e-3)
    assert power_unit_factor("kVAr") == pytest.approx(1e-3)
    assert power_unit_factor("[MVA]") == 1.0
    assert power_unit_factor("[kV]") == 1.0
    assert power_unit_factor(None) == 1.0
