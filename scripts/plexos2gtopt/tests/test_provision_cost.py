# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reserve-provision-cost`` / ``--reserve-offers`` (synthetic data only)."""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._provision_cost import (
    RE636,
    Awards,
    apply_provision_cost,
    awards_from_solution,
    cen_thermal_tech,
    classify_generator,
    classify_thermal,
    load_theta_file,
    offer_prices,
    re636_table,
    read_cen_awards,
    read_res_awards,
    reserve_is_up,
    reserve_product,
    reservoir_generators,
)
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos_solution import PlexosSolution, csv_table_source


def _system() -> dict[str, Any]:
    return {
        "generator_array": [
            {"uid": 1, "name": "COAL_1", "type": "thermal:carbon"},
            {"uid": 2, "name": "GAS_CC_TG1+TV", "type": "thermal:gas", "pmax": 300},
            {"uid": 3, "name": "GAS_TG", "type": "thermal:gas", "pmax": 100},
            {"uid": 4, "name": "MOTOR", "type": "thermal:diesel", "pmax": 10},
            {"uid": 5, "name": "DIESEL_BIG", "type": "thermal:diesel", "pmax": 90},
            {"uid": 6, "name": "GAS_BIG", "type": "thermal:gas", "pmax": [[200, 210]]},
            {"uid": 7, "name": "DAM", "type": "renewable:hydro"},
            {"uid": 8, "name": "ROR", "type": "renewable:hydro"},
            {"uid": 9, "name": "PV", "type": "renewable:solar"},
            {"uid": 10, "name": "B1_gen"},
            {"uid": 11, "name": "BIO", "type": "thermal:biomasa"},
            {"uid": 12, "name": "X", "type": "nuclear"},
            {"uid": 13, "name": "DAM2", "type": "renewable:hydro"},
            {"uid": 14, "name": "DAM3", "type": "renewable:hydro"},
        ],
        "battery_array": [{"name": "B1"}],
        "reservoir_array": [{"name": "RES", "junction": "J1"}],
        "junction_array": [{"uid": 1, "name": "J1"}, {"uid": 2, "name": "J2"}],
        "waterway_array": [
            {"uid": 1, "name": "W1", "junction_a": "J1"},
            {"uid": 2, "name": "W2", "junction_a": 2},
            {"uid": 3, "name": "W3", "junction_a": 1},
        ],
        "turbine_array": [
            {"generator": "DAM", "waterway": "W1"},
            {"generator": "ROR", "waterway": "W2"},
            {"generator": "DAM2", "main_reservoir": "RES"},
            {"generator": "DAM3", "waterway": 3},
            {"generator": "NOWAY", "waterway": "W9"},
        ],
        "reserve_provision_array": [
            {
                "name": "provision_COAL_1",
                "generator": "COAL_1",
                "reserve_zones": ["CPF_RS", "CPF_LW"],
            },
            {
                "name": "provision_DAM",
                "generator": "DAM",
                "reserve_zones": "CSF_RS,CSF_LW",
            },
            {"name": "provision_PV", "generator": "PV", "reserve_zones": ["CTF_RS"]},
            {
                "name": "prov_B1",
                "generator": "B1_gen",
                "reserve_zones": ["CPF_RS_BESS"],
                "urcost": 9.0,
            },
            {"name": "provision_X", "generator": "X", "reserve_zones": ["OTHER"]},
        ],
    }


def test_classification() -> None:
    sys_d = _system()
    res = reservoir_generators(sys_d)
    assert res == {"DAM", "DAM2", "DAM3"}
    got = {g["name"]: classify_generator(g, res) for g in sys_d["generator_array"]}
    assert got == {
        "COAL_1": "coal",
        "GAS_CC_TG1+TV": "ccgt",
        "GAS_TG": "ocgt",
        "MOTOR": "engine",
        "DIESEL_BIG": "ocgt",
        "GAS_BIG": "ccgt",
        "DAM": "hydro_reservoir",
        "ROR": "hydro_ror",
        "PV": "solar",
        "B1_gen": "bess",
        "BIO": "biomass",
        "X": "other",
        "DAM2": "hydro_reservoir",
        "DAM3": "hydro_reservoir",
    }
    assert (
        classify_generator({"name": "Y", "type": "thermal:gas", "pmax": "file"})
        == "engine"
    )


@pytest.mark.parametrize(
    ("name", "gtype", "capacity", "pmin", "tech"),
    [
        # engine banks: >= 40 MW, started one set at a time
        ("BANK", "thermal:diesel", 100.0, 0.5, "engine"),
        ("BANK_GLP", "thermal:glp", 43.0, 0.4, "engine"),
        ("TURBINE", "thermal:diesel", 100.0, 30.0, "ocgt"),
        ("NO_PMIN", "thermal:diesel", 100.0, 0.0, "ocgt"),
        # a TG marker beats the size, a combined-cycle one beats both
        ("PLANT-TG3_DIE", "thermal:diesel", 24.0, 3.0, "ocgt"),
        ("PLANT-TG1A_GN_A", "thermal:gas", 240.0, 110.0, "ocgt"),
        ("PLANT_CA", "thermal:gas", 0.0, 0.0, "ocgt"),
        ("PLANT-TG1+0.5TV_GN_A", "thermal:gas", 20.0, 1.0, "ccgt"),
        # unmarked gas: one open-cycle turbine below 200 MW
        ("GAS_GN_A", "thermal:gas", 125.0, 60.0, "ocgt"),
        ("GAS_GN_A", "thermal:gas", 375.0, 115.0, "ccgt"),
        # packaged CEN exceptions, whatever the fuel suffix
        ("EL_PENON", "thermal:diesel", 81.7, 77.4, "engine"),
        ("NEWEN_GNL_INF", "thermal:gas", 14.5, 3.0, "ocgt"),
        ("HORCONES_DIE", "thermal:diesel", 24.3, 4.0, "ocgt"),
    ],
)
def test_thermal_split(
    name: str, gtype: str, capacity: float, pmin: float, tech: str
) -> None:
    assert classify_thermal(name, gtype, capacity, pmin) == tech


def test_cen_thermal_tech_table() -> None:
    table = cen_thermal_tech()
    assert table["OLIVOS_BL1"] == "engine"
    assert set(table.values()) <= set(RE636)


def test_unavailable_turbine_is_not_an_engine() -> None:
    """A weekly pmax of 0 says nothing: the nameplate sizes the unit."""
    planning = {
        "system": {
            "generator_array": [
                {"uid": 1, "name": "GT_GNL_B", "type": "thermal:gas", "pmax": 0.0},
                {"uid": 2, "name": "BANK", "type": "thermal:diesel", "pmax": [[0, 90]]},
            ],
            "commitment_array": [{"generator": 2, "pmin": [[0.0, 0.5]]}],
            "reserve_provision_array": [
                {"generator": "GT_GNL_B", "reserve_zones": ["CSF_RS"]},
                {"generator": "BANK", "reserve_zones": ["CTF_RS"]},
            ],
        }
    }
    rep = apply_provision_cost(planning, mode="ceiling", nameplates={"GT_GNL_B": 120.0})
    assert rep.by_tech == {"ocgt": 1, "engine": 1}
    gt, bank = planning["system"]["reserve_provision_array"]
    assert gt["urcost"] == pytest.approx(RE636["ocgt"])
    assert bank["urcost"] == pytest.approx(RE636["engine"])


def test_reserve_names() -> None:
    assert reserve_product("CPF_RS_BESS") == "cpf"
    assert reserve_product("Inertia") is None
    assert reserve_is_up("CSF_RS") and not reserve_is_up("CSF_LW_BESS")


def test_theta_file_forms(tmp_path: Path) -> None:
    single = tmp_path / "t1.csv"
    single.write_text("tech,theta\ncoal,4.5\n,1\nwind,\n", encoding="utf-8")
    t1 = load_theta_file(single)
    assert t1.get("coal") == pytest.approx(4.5)
    assert t1.get("wind") is None
    per = tmp_path / "t2.csv"
    per.write_text("Tech,cpf,csf,ctf\nccgt,1,2,3\n", encoding="utf-8")
    t2 = load_theta_file(per)
    assert t2.get("ccgt", ("cpf",)) == pytest.approx(1.0)
    assert t2.get("ccgt", ("csf", "ctf")) == pytest.approx(2.5)
    assert t2.get("ccgt", ("zzz",)) == pytest.approx(2.0)
    bad = tmp_path / "t3.csv"
    bad.write_text("name,theta\n", encoding="utf-8")
    with pytest.raises(ValueError, match="tech"):
        load_theta_file(bad)


def test_physical_uses_file_missing_tech_zero(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    theta = tmp_path / "t.csv"
    theta.write_text("tech,theta\ncoal,4.54\nhydro_reservoir,0.72\n", encoding="utf-8")
    planning = {"system": _system()}
    with caplog.at_level(logging.INFO):
        rep = apply_provision_cost(planning, theta=load_theta_file(theta))
    prov = {p["name"]: p for p in planning["system"]["reserve_provision_array"]}
    assert prov["provision_COAL_1"]["urcost"] == pytest.approx(4.54)
    assert prov["provision_COAL_1"]["drcost"] == pytest.approx(4.54)
    assert prov["provision_DAM"]["urcost"] == pytest.approx(0.72)
    # missing from the theta_fis file: 0 (never the RE 636 theta_tec) ...
    for name in ("provision_PV", "prov_B1", "provision_X"):
        assert "urcost" not in prov[name] and "drcost" not in prov[name]
    assert rep.missing_theta == {"solar": 1, "bess": 1, "other": 1}
    assert rep.as_dict()["provisions_by_tech"]["coal"] == 1
    assert "no theta_fis for bess x1, other x1, solar x1" in caplog.text
    # ... while ceiling prices the same missing tech at RE 636
    ceil = {"system": _system()}
    apply_provision_cost(ceil, mode="ceiling", theta=load_theta_file(theta))
    cprov = {p["name"]: p for p in ceil["system"]["reserve_provision_array"]}
    assert cprov["provision_PV"]["urcost"] == pytest.approx(RE636["solar"])
    assert cprov["prov_B1"]["urcost"] == pytest.approx(RE636["bess"])


def test_physical_without_file_is_zero() -> None:
    planning = {"system": _system()}
    rep = apply_provision_cost(planning)
    assert rep.theta_source == "none"
    for prov in planning["system"]["reserve_provision_array"]:
        assert "urcost" not in prov and "drcost" not in prov


def test_ceiling_and_zero() -> None:
    planning = {"system": _system()}
    rep = apply_provision_cost(planning, mode="ceiling", ceiling_margin=0.25)
    prov = {p["name"]: p for p in planning["system"]["reserve_provision_array"]}
    assert prov["provision_COAL_1"]["urcost"] == pytest.approx(12.5)
    assert rep.ceiling["coal"] == pytest.approx(12.5)
    apply_provision_cost(planning, mode="zero")
    assert all(
        "urcost" not in p and "drcost" not in p
        for p in planning["system"]["reserve_provision_array"]
    )
    with pytest.raises(ValueError, match="must be one of"):
        apply_provision_cost(planning, mode="bad")


def test_synthetic_awarded_offers() -> None:
    awards = Awards(
        provision={
            ("COAL_1", "CPF_RS"): [10.0, 30.0],
            ("B1", "CPF_RS_BESS"): [5.0, 0.0],
            ("COAL_1", "CPF_LW"): [10.0, 10.0],
            ("GHOST", "CTF_RS"): [1.0, 1.0],
        },
        price={"CPF_RS": [20.0, 40.0], "CPF_RS_BESS": [8.0], "CPF_LW": [-5.0, -1.0]},
        source="res",
    )
    planning = {"system": _system()}
    rep = apply_provision_cost(planning, awards=awards)
    prov = {p["name"]: p for p in planning["system"]["reserve_provision_array"]}
    # coal up: (10*20 + 30*40) / 40 = 35; down prices clamp at 0 -> drop cost
    assert prov["provision_COAL_1"]["urcost"] == pytest.approx(35.0)
    assert "drcost" not in prov["provision_COAL_1"]
    assert prov["prov_B1"]["urcost"] == pytest.approx(8.0)
    # non-offerers keep the physical cost: 0 without a theta_fis file
    assert "urcost" not in prov["provision_PV"]
    assert rep.offerers == 2
    assert rep.offer_price["coal"] == {
        "up": pytest.approx(35.0),
        "dn": 0.0,
        "cpf_up": pytest.approx(35.0),
        "cpf_dn": 0.0,
    }
    assert rep.offer_price["other"]["up"] == pytest.approx(0.0)
    assert not offer_prices(Awards(provision={("U", "CSF_RS"): [0.0]}), {})


def test_cen_award_reader_is_a_hook() -> None:
    with pytest.raises(NotImplementedError, match="OfertasSSCCAdj"):
        read_cen_awards("x.zip")


def _solution() -> PlexosSolution:
    tables = {
        "t_class": "class_id,name\n1,System\n2,Generator\n7,Battery\n14,Reserve\n",
        "t_collection": (
            "collection_id,parent_class_id,child_class_id,name\n"
            "10,1,14,Reserves\n20,14,2,Generators\n21,14,7,Batteries\n"
        ),
        "t_property": (
            "property_id,collection_id,name\n"
            "100,10,Cleared Offer Price\n200,20,Provision\n201,21,Provision\n"
            "202,20,Available Response\n"
        ),
        "t_object": ("object_id,name\n1,SEN\n2,G1\n3,CPF_RS\n4,B1\n5,G2\n"),
        "t_membership": (
            "membership_id,collection_id,parent_object_id,child_object_id\n"
            "1,10,1,3\n2,20,3,2\n3,21,3,4\n4,20,3,5\n"
        ),
        "t_key": (
            "key_id,membership_id,property_id,phase_id,band_id,sample_id\n"
            "1,1,100,3,1,0\n2,2,200,3,1,0\n3,3,201,3,1,0\n4,4,200,3,1,0\n"
            "5,2,202,3,1,0\n6,2,200,4,1,0\n"
        ),
        "t_phase_3": "interval_id,period_id\n1,1\n2,2\n",
        "t_data_0": (
            "key_id,period_id,value\n"
            "1,1,20\n1,2,40\n2,1,10\n2,2,30\n3,1,5\n4,1,0\n4,2,0\n5,1,99\n6,1,7\n"
            "2,x,1\n"
        ),
    }
    return PlexosSolution(csv_table_source(tables))


def test_awards_from_solution() -> None:
    aw = awards_from_solution(_solution(), hours=2, source="res")
    assert aw.provision == {
        ("G1", "CPF_RS"): [10.0, 30.0],
        ("B1", "CPF_RS"): [5.0, 0.0],
    }
    assert aw.price == {"CPF_RS": [20.0, 40.0]}
    empty = PlexosSolution(
        csv_table_source(
            {
                "t_class": "class_id,name\n14,Reserve\n",
                "t_collection": "collection_id,parent_class_id,child_class_id,name\n",
                "t_property": "property_id,collection_id,name\n",
            }
        )
    )
    assert not empty.fetch_members("Reserve", ("Generators",), ("Provision",))


def test_read_res_awards_without_mdbtools(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr("shutil.which", lambda _name: None)
    aw = read_res_awards(tmp_path / "x.accdb")
    assert not aw.provision and aw.source.endswith("x.accdb")
    monkeypatch.setattr(
        PlexosSolution, "from_accdb", classmethod(lambda cls, _p: _solution())
    )
    assert read_res_awards(tmp_path / "x.accdb", hours=2).price["CPF_RS"] == [
        20.0,
        40.0,
    ]


def test_re636_table_and_cli() -> None:
    assert re636_table().get("coal") == pytest.approx(10.0)
    args = make_parser().parse_args(["-i", "x"])
    assert args.reserve_provision_cost == "physical"
    assert args.reserve_offers == "none"
    args = make_parser().parse_args(
        [
            "-i",
            "x",
            "--reserve-provision-cost",
            "ceiling",
            "--reserve-ceiling-margin",
            "0.1",
            "--reserve-offers",
            "synthetic-awarded",
            "--reserve-award-source",
            "cen",
        ]
    )
    assert (args.reserve_provision_cost, args.reserve_ceiling_margin) == (
        "ceiling",
        0.1,
    )
    assert args.reserve_award_source == "cen"


def test_pipeline_helpers(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    # pylint: disable=protected-access,import-outside-toplevel
    from plexos2gtopt import plexos2gtopt as conv

    theta = tmp_path / "t.csv"
    theta.write_text("tech,theta\ncoal,3\n", encoding="utf-8")
    planning = {"system": _system()}
    rep = conv._apply_reserve_provision_cost(
        planning, {"reserve_theta_file": str(theta)}, tmp_path
    )
    assert rep.theta_source == str(theta) and rep.offers == "none"
    with pytest.raises(NotImplementedError):
        conv._reserve_awards(
            {"reserve_offers": "synthetic-awarded", "reserve_award_source": "cen"},
            tmp_path,
        )
    monkeypatch.setattr(conv, "open_solution", lambda **_kw: None)
    with pytest.raises(ValueError, match="RES solution"):
        conv._reserve_awards({"reserve_offers": "synthetic-awarded"}, tmp_path)
    monkeypatch.setattr(conv, "open_solution", lambda **_kw: _solution())
    aw = conv._reserve_awards(
        {"reserve_offers": "synthetic-awarded", "plexos_solution_accdb": "x.accdb"},
        tmp_path,
    )
    assert aw is not None and ("G1", "CPF_RS") in aw.provision


def _hydro_planning() -> dict[str, Any]:
    gens = [
        {"uid": 1, "name": "DAM", "type": "renewable:hydro"},
        {"uid": 2, "name": "GT", "type": "thermal:diesel", "pmax": 20},
    ]
    provs = [
        {"name": "p_DAM__CPF", "generator": "DAM", "reserve_zones": ["CPF_RS"]},
        {"name": "p_DAM__CTF", "generator": "DAM", "reserve_zones": ["CTF_RS"]},
        {"name": "p_GT", "generator": "GT", "reserve_zones": ["CTF_RS"]},
        {
            "name": "p_GT__CTFOFF",
            "generator": "GT",
            "reserve_zones": ["CTF_UpMinProvision"],
            "offline": True,
        },
    ]
    return {"system": {"generator_array": gens, "reserve_provision_array": provs}}


def test_offers_per_product_and_offline(tmp_path: Path) -> None:
    awards = Awards(
        provision={("DAM", "CPF_RS"): [10.0], ("DAM", "CTF_RS"): [10.0]},
        price={"CPF_RS": [0.0], "CTF_RS": [100.0]},
        source="res",
    )
    theta = tmp_path / "t.csv"
    theta.write_text("tech,theta\nengine,3\n", encoding="utf-8")
    # product (default): the CPF offer is the CPF price, not the CTF one
    planning = _hydro_planning()
    rep = apply_provision_cost(planning, awards=awards, theta=load_theta_file(theta))
    prov = {p["name"]: p for p in planning["system"]["reserve_provision_array"]}
    assert "urcost" not in prov["p_DAM__CPF"]
    assert prov["p_DAM__CTF"]["urcost"] == pytest.approx(100.0)
    # offline (cold) provisions follow the online rule: theta_fis of the tech
    assert prov["p_GT"]["urcost"] == pytest.approx(3.0)
    assert prov["p_GT__CTFOFF"]["urcost"] == pytest.approx(3.0)
    assert rep.offer_granularity == "product"
    assert rep.as_dict()["offer_granularity"] == "product"
    # tech: one blended offer per direction (former behaviour)
    planning = _hydro_planning()
    apply_provision_cost(planning, awards=awards, granularity="tech")
    prov = {p["name"]: p for p in planning["system"]["reserve_provision_array"]}
    assert prov["p_DAM__CPF"]["urcost"] == pytest.approx(50.0)
    assert "urcost" not in prov["p_GT__CTFOFF"]
    # ceiling: offline gets the RE 636 value of its technology, as online
    planning = _hydro_planning()
    apply_provision_cost(planning, mode="ceiling")
    prov = {p["name"]: p for p in planning["system"]["reserve_provision_array"]}
    assert prov["p_GT__CTFOFF"].get("urcost") == prov["p_GT"].get("urcost")
    with pytest.raises(ValueError, match="granularity"):
        apply_provision_cost(_hydro_planning(), granularity="bad")
    args = make_parser().parse_args(["-i", "x"])
    assert args.reserve_offer_granularity == "product"
