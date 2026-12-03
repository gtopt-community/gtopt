# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt JSON, sidecar, mapping and quality report."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path

import pytest

from infotec2gtopt._network import BuildOptions, Network, build_network
from infotec2gtopt._writer import (
    MISSING_GTOPT_FIELDS,
    bus_key,
    canon,
    gen_keys,
    extras,
    mapping_rows,
    match_names,
    plausibility,
    quality_markdown,
    quality_report,
    read_mapping,
    reference_unit,
    site_variants,
    split_abbreviated,
    to_planning,
    unit_index,
    unit_key,
    unit_keys,
    units_for,
    write_all,
    write_mapping,
)
from infotec2gtopt.tests.synthetic import raw_fixture


@pytest.fixture(name="net")
def _net() -> Network:
    return build_network(raw_fixture(), BuildOptions(phase_shift="vector-group"))


def test_planning_fields(net: Network) -> None:
    p = to_planning(net, vlimits=(0.95, 1.05))
    sys_ = p["system"]
    norte = sys_["bus_array"][0]
    assert norte["voltage"] == 220.0
    assert norte["vmin_pu"] == 0.95 and norte["vmax_pu"] == 1.05
    q = net.buses[0].shunt_q + net.buses[0].charging_q
    assert norte["shunt_q"] == pytest.approx(q, abs=1e-4)
    slack = [b for b in sys_["bus_array"] if "reference_theta" in b]
    assert len(slack) == 1 and slack[0]["name"] == "PLANTA 13.8"
    lines = {ln["name"]: ln for ln in sys_["line_array"]}
    t = lines["CENTRO 220/66KV 100MVA 1"]
    assert t["type"] == "transformer"
    assert (t["tap_ratio_min"], t["tap_ratio_max"]) == (0.9, 1.1)
    assert "tap_ratio" not in t and t["phase_shift_deg"] == 30.0
    assert lines["PLANTA 230/13.8KV 150MVA"]["tap_ratio"] == pytest.approx(1.045455)
    ln = lines["NORTE - CENTRO 220KV C1"]
    assert (ln["resistance"], ln["reactance"]) == (4.0, 32.0)
    assert ln["tmax_ab"] == ln["tmax_ba"] > 0
    gens = {g["name"]: g for g in sys_["generator_array"]}
    assert gens["CER S/E CENTRO 66KV"]["pmax"] == 0.0
    assert gens["PLANTA U1"]["qmin"] < 0 < gens["PLANTA U1"]["qmax"]
    off = to_planning(net, active_branches={1: False}, active_units={1: False})
    assert off["system"]["line_array"][0]["active"] == 0
    assert off["system"]["generator_array"][0]["active"] == 0
    net.branches[0].in_service = False
    assert to_planning(net)["system"]["line_array"][0]["active"] == 0


def test_reference_unit(net: Network) -> None:
    assert reference_unit(net).name == "PLANTA U1"  # type: ignore[union-attr]
    assert reference_unit(net, "centro u1").name == "CENTRO U1"  # type: ignore[union-attr]
    assert reference_unit(net, "PFV").name == "PFV SUR"  # type: ignore[union-attr]
    assert reference_unit(net, "nobody").name == "PLANTA U1"  # type: ignore[union-attr]
    assert reference_unit(Network()) is None
    bare = Network(units=net.units)
    assert reference_unit(bare).name == "PLANTA U1"  # type: ignore[union-attr]


def test_extras_and_missing_fields(net: Network) -> None:
    net.branches[-1].commissioning = date(2009, 11, 15)
    ex = extras(net)
    assert ex["base_mva"] == 100.0 and "CEN" in ex["source"]
    b1 = ex["branches"]["1"]
    assert b1["b_us"] == 320.0 and b1["length_km"] == 80
    assert ex["branches"][str(net.branches[-1].uid)]["commissioning"] == "2009-11-15"
    assert ex["units"]["1"]["pmin_technical"] == 20.0
    assert ex["buses"]["1"]["key"] == "norte220"
    assert "Line.shunt_susceptance" in MISSING_GTOPT_FIELDS
    assert "Generator.vset" in ex["missing_gtopt_fields"]


def test_mapping(net: Network, tmp_path: Path) -> None:
    rows = mapping_rows(net)
    assert {r["kind"] for r in rows} == {"bus", "unit"}
    assert not any("*" in r["name"] for r in rows)  # no star buses
    got = match_names(
        rows, ["Norte220", "Centro_066", "X"], ["CENTRO_HIDRO", "PFV SUR"]
    )
    assert got == {"bus": 2, "unit": 2}
    by = {r["name"]: r["match_name"] for r in rows}
    assert by["NORTE 220"] == "Norte220"
    assert by["CENTRO U1"] == "CENTRO_HIDRO"
    rows[0]["match_name"] = "kept"
    match_names(rows, ["NORTE 220"], [])
    assert rows[0]["match_name"] == "kept"
    p = tmp_path / "m.csv"
    write_mapping(p, rows)
    back = read_mapping(p)
    assert back[0]["match_name"] == "kept" and len(back) == len(rows)
    assert bus_key("ALTO JAHUEL", 220.0) == "altojahuel220"
    assert unit_key(None, "HE X U1") == "hexu1"
    assert unit_keys("HE COLBÚN", "HE COLBUN U1") >= {"colbun", "hecolbun"}
    assert unit_keys("", "U1") == {"u1"}
    assert unit_keys(None, "") == set()
    assert canon("Arica066") == "arica66"


def test_quality_report(net: Network, tmp_path: Path) -> None:
    rep = quality_report(net)
    assert rep["summary"]["units"]["generator"] == 3
    assert rep["summary"]["islands"] == 1
    pl = plausibility(net)
    assert pl["220"]["lines"] == 5 and pl["220"]["outside_pct"]["x"] == 0.0
    md = quality_markdown(rep)
    assert "| line | r_per_km |" in md and "Islands" in md
    paths = write_all(net, tmp_path / "out", match=(["NORTE 220"], ["PLANTA"]))
    q = json.loads(paths["quality_json"].read_text(encoding="utf-8"))
    assert q["name_matches"] == {"bus": 1, "unit": 1}
    planning = json.loads(paths["network"].read_text(encoding="utf-8"))
    assert len(planning["system"]["bus_array"]) == len(net.buses)
    assert paths["quality_md"].read_text(encoding="utf-8").startswith("# SEN AC")
    write_all(net, tmp_path / "out2")  # no matching


def test_abbreviated_bus_names() -> None:
    assert split_abbreviated("NvaPAzucar220_BP1") == (["nva", "p", "azucar"], 220.0)
    assert split_abbreviated("S-AA") == ([], None)
    assert ["pan", "azucar"] in site_variants("PAN DE AZUCAR")
    assert ["guacolda"] in site_variants("CENTRAL GUACOLDA")
    assert site_variants("POLPAICO (TRANSELEC)") == [["polpaico"]]
    rows = [
        {"kind": "bus", "name": "ALTO JAHUEL 220", "site": "ALTO JAHUEL",
         "kv": 220.0, "key": "k1", "match_name": ""},
        {"kind": "bus", "name": "NUEVA PAN DE AZUCAR 230", "site":
         "NUEVA PAN DE AZUCAR", "kv": 230.0, "key": "k2", "match_name": ""},
        {"kind": "bus", "name": "A 66", "site": "ALFA", "kv": 66.0, "key": "k3",
         "match_name": ""},
        {"kind": "bus", "name": "A 66", "site": "ALBA", "kv": 66.0, "key": "k4",
         "match_name": ""},
        {"kind": "bus", "name": "COLBUN 220", "site": "COLBUN", "kv": 220.0,
         "key": "colbun220", "match_name": ""},
    ]  # fmt: skip
    got = match_names(
        rows, ["AJahuel220", "NvaPAzucar220", "Al066", "Colbun220", "X1"], []
    )
    assert got == {"bus": 3, "bus_abbrev": 2}
    assert [r["match_name"] for r in rows] == [
        "AJahuel220", "NvaPAzucar220", "", "", "Colbun220",
    ]  # fmt: skip


def test_generator_keys() -> None:
    assert gen_keys("NEHUENCO_2-TG+TV_GNL_C") == ["nehuenco2tgtvgnlc", "nehuenco2"]
    assert gen_keys("BAT_CRISTALES_FV_gen")[-1] == "cristales"
    assert gen_keys("COLBUN") == ["colbun"]
    assert "nehuenco2" in unit_keys("CC NEHUENCO II", "CC NEHUENCO II TG")
    assert "nehuenco" in unit_keys(None, "NEHUENCO 1 U1")
    rows = [
        {"kind": "unit", "uid": "1", "name": "CC NEHUENCO II TG", "central": ""},
        {"kind": "unit", "uid": "2", "name": "PFV CRISTALES", "central": ""},
        {"kind": "bus", "uid": "3", "name": "X 220"},
    ]
    idx = unit_index(rows)
    assert [r["uid"] for r in units_for("NEHUENCO_2-TG+TV_GN_A", idx)] == ["1"]
    assert [r["uid"] for r in units_for("BAT_CRISTALES_FV_gen", idx)] == ["2"]
    assert units_for("NEHUENCO_3", idx) == []


def test_gtopt_ac_fields_round_trip() -> None:
    """--ac-fields gtopt: charging on the line, switched shunts as banks;
    the pandapower net is the same as from the lumped form + sidecar."""

    net = build_network(raw_fixture(), BuildOptions(shunt_mode="switched"))
    lumped = to_planning(net)
    ac = to_planning(net, ac_fields=True, shunt_band=(0.95, 1.05))
    lines = [ln for ln in ac["system"]["line_array"] if "shunt_q" in ln]
    assert lines
    assert all(ln["smax"] == ln["tmax_ab"] for ln in lines if "smax" in ln)
    caps = ac["system"]["capacitor_array"]
    assert caps and all(c["switched"] and c["vmin_pu"] == 0.95 for c in caps)
    assert all(c["capacity"] == abs(c["q_step"]) for c in caps)
    assert len(ac["system"]["generator_array"]) + len(caps) == len(
        lumped["system"]["generator_array"]
    )
    assert "capacitor_array" not in lumped["system"]
    pytest.importorskip("pandapower")
    from infotec2gtopt._acflow import to_pandapower  # noqa: PLC0415

    ex = extras(net)
    a = to_pandapower(lumped, ex).net
    b = to_pandapower(ac, ex).net
    assert a.line.c_nf_per_km.mul(a.line.length_km).sum() == pytest.approx(
        b.line.c_nf_per_km.mul(b.line.length_km).sum(), rel=1e-3
    )
    assert a.shunt.q_mvar.sum() == pytest.approx(b.shunt.q_mvar.sum(), abs=1e-3)
    assert len(a.gen) == len(b.gen)
