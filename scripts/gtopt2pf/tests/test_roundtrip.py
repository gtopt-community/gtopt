# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Round trip: gtopt case -> DGS -> independent DGS parse -> gtopt data.

Every branch read back from the DGS text (topology from ``StaCubic``,
impedance from ``TypLne`` / ``TypTr2``) must give the gtopt per-unit
impedance, tap and rating of the source case; every generator / load
its limits and set-point.  When the ``pf2gtopt`` importer is importable
(its branch merged), the same file also goes through it.
"""

import cmath
import math
from pathlib import Path

import pytest

from gtopt_shared.case_reader import GtoptCase

from gtopt2pf.dgs import to_dgs
from gtopt2pf.network import ExportOptions, build_network
from gtopt2pf.tests.dgs_parse import Parsed, parse

CASES = Path(__file__).resolve().parents[3] / "cases"
BASE = 100.0


def _export(case: GtoptCase, opts: ExportOptions | None = None) -> Parsed:
    net = build_network(case, opts)
    return parse(to_dgs(net).to_text())


def _gtopt_branches(case: GtoptCase) -> dict[str, dict]:
    buses = {b["uid"]: b["name"] for b in case.elements("bus_array")}
    out = {}
    for line in case.elements("line_array"):
        v = line.get("voltage")
        scale = BASE / (v * v) if v else 1.0

        def name(ref):
            return buses.get(ref, ref)

        out[line["name"]] = {
            "a": name(line["bus_a"]),
            "b": name(line["bus_b"]),
            "x": line["reactance"] * scale,
            "r": line.get("resistance", 0.0) * scale,
            "tap": line.get("tap_ratio", 1.0),
            "rate": max(line.get("tmax_ab", 0), line.get("tmax_ba", 0)) or None,
        }
    return out


def _dgs_branches(p: Parsed) -> dict[str, dict]:
    """Per-unit branches rebuilt from the DGS objects."""
    term = dict(p.objects["ElmTerm"])
    ends = p.ends()
    out = {}
    for oid, lne in p.objects.get("ElmLne", {}).items():
        typ = p.objects["TypLne"][lne["typ_id"]]
        a, b = (term[ends[oid][s]] for s in (0, 1))
        kv = float(a["uknom"])
        dline = float(lne["dline"])
        zb = kv * kv / BASE
        sline = typ["sline"]
        out[lne["loc_name"]] = {
            "a": a["loc_name"],
            "b": b["loc_name"],
            "x": float(typ["xline"]) * dline / zb,
            "r": float(typ["rline"]) * dline / zb,
            "tap": 1.0,
            "rate": math.sqrt(3) * kv * float(sline) if sline else None,
        }
    for oid, tr in p.objects.get("ElmTr2", {}).items():
        typ = p.objects["TypTr2"][tr["typ_id"]]
        hv, lv = (term[ends[oid][s]] for s in (0, 1))
        sn = float(typ["strn"])
        ur = float(typ["pcutr"]) / (10.0 * sn)
        uk = float(typ["uktr"])
        x = math.sqrt(uk * uk - ur * ur) / 100.0 * BASE / sn
        steps = int(tr["nntap"]) - int(typ["nntap0"])
        factor = 1 + steps * float(typ["dutap"]) / 100 * cmath.exp(
            1j * math.radians(float(typ["phitr"]))
        )
        assert typ["tap_side"] == "0"
        out[tr["loc_name"]] = {
            "a": hv["loc_name"],
            "b": lv["loc_name"],
            "x": x,
            "r": ur / 100.0 * BASE / sn,
            "tap": abs(factor),
            "shift": math.degrees(cmath.phase(factor)),
            "rate": sn,
        }
    return out


def _compare(case: GtoptCase, p: Parsed) -> int:
    src = _gtopt_branches(case)
    got = _dgs_branches(p)
    assert set(got) == set(src)
    for name, g in got.items():
        s = dict(src[name])
        if (g["a"], g["b"]) != (s["a"], s["b"]):
            # Transformer written HV-first: from / to swapped, 1/t, Z·t².
            assert (g["a"], g["b"]) == (s["b"], s["a"]), name
            t = s["tap"]
            s.update(x=s["x"] * t * t, r=s["r"] * t * t, tap=1.0 / t)
        assert g["x"] == pytest.approx(s["x"], rel=1e-9), name
        assert g["r"] == pytest.approx(s["r"], rel=1e-9, abs=1e-12), name
        assert g["tap"] == pytest.approx(s["tap"], rel=1e-9), name
        if s["rate"] is not None:
            assert g["rate"] == pytest.approx(s["rate"], rel=1e-9), name
    return len(got)


def test_roundtrip_ieee14():
    case = GtoptCase.load(CASES / "ieee_14b" / "ieee_14b.json")
    p = _export(case, ExportOptions(default_kv=138.0))
    assert _compare(case, p) == 20
    # IEEE 14 line 1-2: X = 0.05917 p.u. -> 11.268 ohm at 138 kV.
    typ = p.objects["TypLne"][p.by_name("ElmLne")["l1_2"]["typ_id"]]
    assert float(typ["xline"]) == pytest.approx(11.2683348)
    gens = p.by_name("ElmSym")
    assert {n: float(g["Pmax_uc"]) for n, g in gens.items()} == {
        "g1": 260.0,
        "g2": 130.0,
        "g3": 130.0,
        "g6": 100.0,
        "g8": 80.0,
    }
    loads = p.by_name("ElmLod")
    assert sum(float(ld["plini"]) for ld in loads.values()) == pytest.approx(
        sum(
            case.field("Demand", d, "lmax")[0, 0] for d in case.elements("demand_array")
        )
    )


def test_roundtrip_ieee24_transformers_with_taps():
    """RTS-24: 5 transformers with taps, impedances in the V = 10 trick."""
    case = GtoptCase.load(CASES / "ieee_24b_rts" / "ieee_24b_rts.json")
    p = _export(case)
    assert _compare(case, p) == 38
    assert len(p.objects["ElmTr2"]) >= 5


def test_roundtrip_ldf_tiny_physical_units():
    """Ohm / kV data, a 12.47/4.16 kV transformer, a battery, shunts."""
    case = GtoptCase.load(CASES / "ldf_tiny" / "ldf_tiny.json")
    p = _export(case)
    assert _compare(case, p) == 9
    sub = p.by_name("ElmTr2")["sub"]
    typ = p.objects["TypTr2"][sub["typ_id"]]
    assert (typ["utrn_h"], typ["utrn_l"]) == ("12.47", "4.16")
    bess = p.by_name("ElmGenstat")["bess"]
    assert bess["cCategory"] == "Storage"
    assert (float(bess["Pmin_uc"]), float(bess["Pmax_uc"])) == (-0.3, 0.3)
    shunts = p.objects.get("ElmShnt", {})
    n_shunt = sum(1 for b in case.elements("bus_array") if b.get("shunt_q"))
    assert len(shunts) == n_shunt


def test_roundtrip_dc_link(tmp_path):
    planning = {
        "options": {},
        "simulation": {"block_array": [{"uid": 1, "duration": 1}]},
        "system": {
            "name": "hvdc",
            "bus_array": [
                {"uid": 1, "name": "A", "voltage": 500, "reference_theta": 0},
                {"uid": 2, "name": "B", "voltage": 500},
            ],
            "line_array": [
                {"uid": 1, "name": "dc", "bus_a": 1, "bus_b": 2, "tmax_ab": 1000},
            ],
            "generator_array": [{"uid": 1, "name": "g", "bus": 1, "pmax": 2000}],
            "demand_array": [{"uid": 1, "name": "d", "bus": 2, "lmax": 800}],
        },
    }
    p = _export(GtoptCase(planning, tmp_path))
    dc = p.by_name("ElmGenstat")
    assert set(dc) == {"dc_dc_a", "dc_dc_b"}
    assert {g["cCategory"] for g in dc.values()} == {"HVDC"}
    assert "ElmLne" not in p.objects


def test_roundtrip_through_pf2gtopt(tmp_path):
    """The pf2gtopt importer reads the file back (skipped until merged)."""
    reader = pytest.importorskip("pf2gtopt.dgs_reader")
    network = pytest.importorskip("pf2gtopt.network")
    case = GtoptCase.load(CASES / "ieee_24b_rts" / "ieee_24b_rts.json")
    path = to_dgs(build_network(case)).save(tmp_path / "rts.dgs")
    net = network.extract_network(reader.read_dgs(path), network.ConvertOptions())
    src = _gtopt_branches(case)
    assert len(net.branches) == len(src)
    assert not net.skipped
    for br in net.branches:
        s = src[br.name]
        ends = (net.buses[br.bus_a].name, net.buses[br.bus_b].name)
        x, tap = s["x"], s["tap"]
        if ends != (s["a"], s["b"]):
            assert ends == (s["b"], s["a"])
            x, tap = x * tap * tap, 1.0 / tap
        assert br.x_ohm * BASE / br.kv**2 == pytest.approx(x, rel=1e-9)
        assert br.tap_ratio == pytest.approx(tap, rel=1e-9)
        if s["rate"] is not None:
            assert br.rate_mva == pytest.approx(s["rate"], rel=1e-9)
    assert len(net.units) == len(case.elements("generator_array"))
    assert sum(u.reference for u in net.units) == 1
