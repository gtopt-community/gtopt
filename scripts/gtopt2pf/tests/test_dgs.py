# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the PfNetwork -> DGS object layout."""

import pytest

from gtopt2pf.dgs import COLUMNS, to_dgs
from gtopt2pf.network import (
    PfBus,
    PfCoupler,
    PfGen,
    PfLine,
    PfLoad,
    PfNetwork,
    PfTrafo,
)
from gtopt2pf.tests.dgs_parse import parse


def _net():
    net = PfNetwork(name="grid; one", frequency_hz=60.0, point="block 1")
    net.buses = [
        PfBus(1, "HV", 220.0, shunt_q=10.0, lat=-33.0, lon=-70.0, vmin_pu=0.95),
        PfBus(2, "LV", 66.0, shunt_q=-5.0),
        PfBus(3, "LV2", 66.0),
    ]
    net.lines = [PfLine(7, "L23", 2, 3, 66.0, 0.5, 4.0, 12.0, rate_mva=50.0)]
    net.trafos = [
        PfTrafo(8, "T12", 1, 2, 220.0, 66.0, 100.0, 10.0, 0.5, 2.0, 0.0),
        PfTrafo(9, "T12b", 1, 2, 220.0, 66.0, 100.0, 10.0, 0.5, outserv=True),
    ]
    net.couplers = [PfCoupler(10, "tie", 2, 3)]
    net.gens = [
        PfGen(
            "Generator",
            1,
            "G",
            1,
            "sync",
            "Hydro",
            10,
            100,
            60,
            120,
            0.85,
            220,
            qmin=-30,
            qmax=60,
            vset=1.01,
            reference=True,
        ),
        PfGen(
            "Generator", 2, "PV", 3, "static", "Photovoltaic", 0, 40, 20, 42, 0.95, 66
        ),
    ]
    net.loads = [PfLoad(1, "D", 3, 70.0, 10.0)]
    return net


def test_object_layout():
    doc = to_dgs(_net(), "7.0", banner=["extra line"])
    assert doc.counts() == {
        "ElmNet": 1,
        "ElmTerm": 3,
        "ElmShnt": 2,
        "StaCubic": 2 + 2 + 4 + 2 + 2 + 1,
        "TypLne": 1,
        "ElmLne": 1,
        "TypTr2": 2,
        "ElmTr2": 2,
        "ElmCoup": 1,
        "TypSym": 1,
        "ElmSym": 1,
        "ElmGenstat": 1,
        "ElmLod": 1,
    }
    p = parse(doc.to_text())
    assert p.version == "7.0"
    assert "* extra line" in p.banner
    assert "* Project: grid, one" in p.banner
    (net_id,) = p.objects["ElmNet"]
    assert p.objects["ElmNet"][net_id]["frnom"] == "60"
    terms = p.by_name("ElmTerm")
    assert terms["HV"]["uknom"] == "220" and terms["HV"]["vmin"] == "0.95"
    assert terms["HV"]["GPSlat"] == "-33" and terms["LV"]["vmax"] == ""
    assert {t["fold_id"] for t in terms.values()} == {net_id}
    assert terms["LV2"]["for_name"] == "gtopt:Bus:3"
    # Types live outside the grid (empty fold_id); elements in the grid.
    for cls in ("TypLne", "TypTr2", "TypSym"):
        assert {o["fold_id"] for o in p.objects[cls].values()} == {""}
    for cls in ("ElmLne", "ElmTr2", "ElmCoup", "ElmSym", "ElmGenstat", "ElmLod"):
        assert {o["fold_id"] for o in p.objects[cls].values()} == {net_id}


def test_connections_and_values():
    p = parse(to_dgs(_net()).to_text())
    term_name = {oid: t["loc_name"] for oid, t in p.objects["ElmTerm"].items()}
    ends = {
        p.find(oid)[1]["loc_name"]: {s: term_name[t] for s, t in sides.items()}
        for oid, sides in p.ends().items()
    }
    assert ends["L23"] == {0: "LV", 1: "LV2"}
    assert ends["T12"] == {0: "HV", 1: "LV"}  # obj_bus 0 = HV winding
    assert ends["tie"] == {0: "LV", 1: "LV2"}
    assert ends["G"] == {0: "HV"} and ends["D"] == {0: "LV2"}
    assert ends["HV_shunt"] == {0: "HV"}
    # Cubicle names count per terminal.
    names = sorted(
        c["loc_name"] for c in p.objects["StaCubic"].values() if c["fold_id"] == "2"
    )
    assert names[:2] == ["Cub_1", "Cub_2"]

    lne = p.by_name("ElmLne")["L23"]
    typ = p.objects["TypLne"][lne["typ_id"]]
    assert (typ["rline"], typ["xline"], typ["bline"], typ["uline"]) == (
        "0.5",
        "4",
        "12",
        "66",
    )
    assert float(typ["sline"]) == pytest.approx(50.0 / (3**0.5 * 66.0))
    assert lne["dline"] == "1" and typ["frnom"] == "60" and typ["systp"] == "0"

    tr = p.by_name("ElmTr2")
    ttyp = p.objects["TypTr2"][tr["T12"]["typ_id"]]
    assert (ttyp["utrn_h"], ttyp["utrn_l"], ttyp["strn"]) == ("220", "66", "100")
    assert (ttyp["uktr"], ttyp["pcutr"]) == ("10", "500")
    assert (ttyp["itapch"], ttyp["dutap"], ttyp["ntpmn"], ttyp["ntpmx"]) == (
        "1",
        "2",
        "-1",
        "1",
    )
    assert tr["T12"]["nntap"] == "1"
    t2 = p.objects["TypTr2"][tr["T12b"]["typ_id"]]
    assert (t2["itapch"], tr["T12b"]["nntap"], tr["T12b"]["outserv"]) == ("0", "0", "1")

    sym = p.by_name("ElmSym")["G"]
    assert (sym["ip_ctrl"], sym["av_mode"], sym["usetp"]) == ("1", "constv", "1.01")
    assert (sym["Pmin_uc"], sym["Pmax_uc"], sym["pgini"]) == ("10", "100", "60")
    assert float(sym["q_min"]) == pytest.approx(-0.25)
    assert sym["cCategory"] == "Hydro" and sym["for_name"] == "gtopt:Generator:1"
    styp = p.objects["TypSym"][sym["typ_id"]]
    assert (styp["sgn"], styp["ugn"], styp["cosn"]) == ("120", "220", "0.85")
    gst = p.by_name("ElmGenstat")["PV"]
    assert (gst["sgn"], gst["cCategory"], gst["av_mode"]) == (
        "42",
        "Photovoltaic",
        "constq",
    )
    assert gst["q_min"] == "" and gst["ip_ctrl"] == "0"
    lod = p.by_name("ElmLod")["D"]
    assert (lod["mode_inp"], lod["plini"], lod["qlini"]) == ("PQ", "70", "10")
    shnt = p.by_name("ElmShnt")
    assert (shnt["HV_shunt"]["shtype"], shnt["HV_shunt"]["qcapn"]) == ("2", "10")
    assert (shnt["LV_shunt"]["shtype"], shnt["LV_shunt"]["qrean"]) == ("1", "5")
    assert p.by_name("ElmCoup")["tie"]["on_off"] == "1"


def test_versions():
    for version in ("5.0", "6.0", "7.0"):
        p = parse(to_dgs(_net(), version).to_text())
        assert p.version == version
        first = p.header["ElmTerm"][0]
        assert first == ("ID(a:40)" if version == "5.0" else "FID(a:40)")


def test_columns_are_unique():
    for cls, cols in COLUMNS.items():
        names = [c.name for c in cols]
        assert len(names) == len(set(names)), cls
