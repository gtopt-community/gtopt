# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Meaning of the RAW / dyr fields, against hand calculations.

``pom_v33.raw``, ``pom_v30.raw`` and ``pom.dyr`` were written by hand
from the published record layouts, not exported by a converter, and are
not solved cases: every field that is easy to misread has a value that
makes a wrong reading visible.  The expected numbers below are worked
out from the field definitions of

* PowerFlowData.jl (``src/types.jl``, quoting the PSS/E manual): IP / IQ
  in MW / Mvar at 1 p.u., YQ negative for an inductive load, GI..BJ in
  p.u., J negative = metered end, CW / CZ / CM, NOMV1 used only for the
  magnetising data of CM = 2;
* MATPOWER ``psse_parse.m`` / ``psse_convert_xfmr.m`` (BSD-3): the rev 30
  / 31 layouts, STAT = 4 / 2 / 3 takes winding 1 / 2 / 3 out.
"""

from __future__ import annotations

import math
from pathlib import Path
from typing import Any

import pytest

from psse2gtopt.ac_raw import parse_ac_raw, parse_ac_raw_text
from psse2gtopt.dyr import build_sidecar, parse_dyr
from psse2gtopt.gtopt_writer import STAR_BUS_OFFSET, build_planning
from psse2gtopt.raw_parser import parse_raw
from psse2gtopt.stab_case import StabCase, build_stab_case


def _convert(raw: Path) -> StabCase:
    planning = build_planning(parse_raw(raw), name="pom")
    return build_stab_case(parse_ac_raw(raw), planning, "pom")


def _by(case: dict[str, Any], array: str, key: str = "name") -> dict[Any, Any]:
    return {e[key]: e for e in case[array]}


@pytest.fixture(name="v33")
def _v33(data_dir: Path) -> StabCase:
    return _convert(data_dir / "pom_v33.raw")


@pytest.fixture(name="sidecar")
def _sidecar(data_dir: Path, v33: StabCase) -> dict[str, Any]:
    return build_sidecar(
        parse_dyr(data_dir / "pom.dyr"),
        parse_ac_raw(data_dir / "pom_v33.raw"),
        v33.units,
        network_case=v33.case,
    ).sidecar


# -- loads and shunts ---------------------------------------------------------


def test_zip_loads(v33: StabCase) -> None:
    demands = _by(v33.case, "demand_array")
    # VM = 1: P = 50 + 10, Q = 20 - (-8); no kV or sqrt(3) anywhere
    assert demands["d2_1"]["p"] == pytest.approx(60.0)
    assert demands["d2_1"]["q"] == pytest.approx(28.0)
    # VM = 0.9: 10 + 20*0.9 + 100*0.81, 5 + 10*0.9 - 30*0.81
    assert demands["d3_1"]["p"] == pytest.approx(109.0)
    assert demands["d3_1"]["q"] == pytest.approx(-10.3)
    assert "d4_1" not in demands  # STATUS 0


def test_bus_shunts(v33: StabCase) -> None:
    buses = _by(v33.case, "bus_array", "uid")
    # line ends GJ, BJ = 0.02, 0.06 p.u. of l1_2_1; l2_3_1 is out of service
    assert buses[2]["g_shunt"] == pytest.approx(2.0)
    assert buses[2]["b_shunt"] == pytest.approx(6.0)
    # the fixed shunt in service; bus 4: the switched shunt with STAT 1
    assert buses[3]["g_shunt"] == pytest.approx(2.0)
    assert buses[3]["b_shunt"] == pytest.approx(30.0)
    assert buses[4]["b_shunt"] == pytest.approx(40.0)


def test_magnetising_admittance(v33: StabCase) -> None:
    bus = _by(v33.case, "bus_array", "uid")[1]
    # CM = 2: 50 kW and 0.01 p.u. on 250 MVA, both at NOMV1 = 110 kV on a
    # 115 kV bus, so the admittance p.u. grows by (115/110)^2
    kv2 = (115.0 / 110.0) ** 2
    g2 = 0.05 * kv2
    b2 = -math.sqrt((0.01 * 250.0 * kv2) ** 2 - g2**2)
    # + line end GI, BI = 0.01, 0.05 p.u. + CM = 1: 0.001 - j0.004 p.u.
    assert bus["g_shunt"] == pytest.approx(1.0 + 0.1 + g2)
    assert bus["b_shunt"] == pytest.approx(5.0 - 0.4 + b2)


# -- branches and transformers ------------------------------------------------


def test_negative_j_is_the_metered_end(v33: StabCase, data_dir: Path) -> None:
    line = _by(v33.case, "line_array")["l1_2_2"]
    assert (line["bus_a"], line["bus_b"]) == (1, 2)
    assert line["x"] == pytest.approx(0.2)
    # the same branch in the planning (classic reader)
    planning = build_planning(parse_raw(data_dir / "pom_v33.raw"), name="pom")
    assert _by(planning["system"], "line_array")["l1_2_2"]["uid"] == line["uid"]


def test_two_winding_codes(v33: StabCase) -> None:
    lines = _by(v33.case, "line_array")
    # CW 1 (NOMV plays no role), CZ 1 = system base (SBASE1-2 plays none):
    # tap 1.05/0.9, z * WINDV2^2
    t1 = lines["t1_3_1"]
    assert t1["tap"] == pytest.approx(1.05 / 0.9)
    assert t1["shift"] == pytest.approx(30.0)
    assert t1["x"] == pytest.approx(0.1 * 0.81)
    # CW 2: WINDV in kV; CZ 2: p.u. on SBASE1-2 = 250 MVA
    t2 = lines["t1_4_2"]
    assert t2["tap"] == pytest.approx(120.75 / 115.0)
    assert t2["r"] == pytest.approx(0.01 * 100.0 / 250.0)
    assert t2["x"] == pytest.approx(0.1 * 100.0 / 250.0)
    # CW 3: WINDV p.u. of NOMV; CZ 3: 600 kW load loss, |Z| 0.1 on 200 MVA
    t3 = lines["t1_4_3"]
    w1, w2 = 110.0 / 115.0, 240.0 / 230.0
    r = 600e3 / 200e6
    assert t3["tap"] == pytest.approx(w1 / w2)
    assert t3["r"] == pytest.approx(r * 0.5 * w2**2)
    assert t3["x"] == pytest.approx(math.sqrt(0.01 - r**2) * 0.5 * w2**2)
    assert "t1_4_4" not in lines  # STAT 0


def test_planning_cz3_reactance(data_dir: Path) -> None:
    planning = build_planning(parse_raw(data_dir / "pom_v33.raw"), name="pom")
    line = _by(planning["system"], "line_array")["t1_4_3"]
    r = 600e3 / 200e6
    assert line["reactance"] == pytest.approx(math.sqrt(0.01 - r**2) * 100 / 200)


def test_three_windings(v33: StabCase, data_dir: Path) -> None:
    lines = _by(v33.case, "line_array")
    x = [lines[f"t1_4_5_1_w{b}"]["x"] for b in (1, 4, 5)]
    assert x == pytest.approx([0.03, 0.07, 0.13])
    shifts = [lines[f"t1_4_5_1_w{b}"].get("shift", 0.0) for b in (1, 4, 5)]
    assert shifts == pytest.approx([0.0, -30.0, 30.0])
    # STAT 3: only winding 3 is out, in the planning too
    planning = build_planning(parse_raw(data_dir / "pom_v33.raw"), name="pom")
    for names in (lines, _by(planning["system"], "line_array")):
        assert {"t1_4_5_2_w1", "t1_4_5_2_w4"} <= set(names)
        assert "t1_4_5_2_w5" not in names


@pytest.mark.parametrize(("stat", "out"), [(4, 1), (2, 4), (3, 5)])
def test_winding_out_codes(tmp_path: Path, data_dir: Path, stat: int, out: int) -> None:
    text = (data_dir / "pom_v33.raw").read_text(encoding="latin-1")
    raw = tmp_path / "w.raw"
    raw.write_text(
        text.replace(
            "1,4,5,'2',1,1,1,0.0,0.0,2,'WINDING 3 OUT',3",
            f"1,4,5,'2',1,1,1,0.5,0.0,2,'ONE OUT',{stat}",
        ),
        encoding="latin-1",
    )
    stab = _convert(raw)
    ends = {
        ln["bus_a"]
        for ln in stab.case["line_array"]
        if ln["bus_b"] == STAR_BUS_OFFSET + 1
    }
    assert ends == {1, 4, 5} - {out}
    # the magnetising branch hangs on winding 1's terminals
    g1 = _by(stab.case, "bus_array", "uid")[1]["g_shunt"]
    assert (g1 > 50.0) is (out != 1)


# -- generators and dyr -------------------------------------------------------


def test_step_up_transformer_is_reported(v33: StabCase) -> None:
    found = [r for r in v33.repairs if r["kind"] == "not_modeled"]
    assert [r["name"] for r in found] == ["g2_H1"]
    assert "RT 0.01, XT 0.12" in found[0]["detail"]


def test_records_follow_the_machine_id(v33: StabCase, sidecar: dict[str, Any]) -> None:
    uid = {unit: k for k, unit in v33.units.items()}
    rou = {r["generator"]: r for r in sidecar["genrou_array"]}
    assert set(rou) == {uid[1, "1"], uid[2, "1"], uid[2, "2"]}
    assert rou[uid[2, "1"]]["h"] == pytest.approx(4.1)
    assert rou[uid[2, "1"]]["mbase"] == pytest.approx(100.0)
    assert rou[uid[2, "2"]]["h"] == pytest.approx(4.2)
    assert rou[uid[2, "2"]]["mbase"] == pytest.approx(200.0)


def test_genroe_is_mapped(v33: StabCase, sidecar: dict[str, Any]) -> None:
    uid = {unit: k for k, unit in v33.units.items()}
    (roe,) = sidecar["genroe_array"]
    assert roe["generator"] == uid[2, "H1"]
    assert (roe["h"], roe["mbase"], roe["ra"]) == pytest.approx((4.3, 50.0, 0.003))
    assert "unmapped_array" not in sidecar or not sidecar["unmapped_array"]


def test_controllers(v33: StabCase, sidecar: dict[str, Any]) -> None:
    uid = {unit: k for k, unit in v33.units.items()}
    (gov,) = sidecar["tgov1_array"]
    assert gov["generator"] == uid[2, "1"]
    want = {
        "r": 0.05,
        "t1": 0.5,
        "vmax": 1.0,
        "vmin": 0.1,
        "t2": 2,
        "t3": 6,
        "dt": 0.02,
    }
    assert {k: gov[k] for k in want} == pytest.approx(want)
    (sexs,) = sidecar["sexs_array"]
    assert sexs["generator"] == uid[2, "2"]
    want = {"ta_tb": 0.1, "tb": 10, "k": 100, "te": 0.05, "emin": -5, "emax": 6}
    assert {k: sexs[k] for k in want} == pytest.approx(want)
    (avr,) = sidecar["ieeet1_array"]
    assert avr["generator"] == uid[2, "H1"]
    # SWITCH is the tenth value of the record, after TF
    want = {"tr": 0.01, "ka": 50, "ta": 0.06, "vrmax": 1, "vrmin": -1, "ke": 0.5}
    want |= {"te": 0.7, "kf": 0.08, "tf": 0.9, "switch": 0}
    want |= {"e1": 3, "se1": 0.11, "e2": 4, "se2": 0.22}
    assert {k: avr[k] for k in want} == pytest.approx(want)
    (pss,) = sidecar["pss2a_array"]
    want = {"ics1": 1, "ics2": 3, "m": 5, "n": 1, "tw1": 2, "ks1": 10, "vstmin": -0.11}
    assert {k: pss[k] for k in want} == pytest.approx(want)


# -- revisions 30 and 31 ------------------------------------------------------


def test_rev30(data_dir: Path) -> None:
    raw = data_dir / "pom_v30.raw"
    ac = parse_ac_raw(raw)
    assert [(b.vm, b.va) for b in ac.buses] == [(1.02, 5.0), (1.01, -3.0)]
    stab = _convert(raw)
    bus = _by(stab.case, "bus_array", "uid")[2]
    # GL, BL = 2, 30 of the bus record + BINIT = 30 (not B1 = 20)
    assert bus["g_shunt"] == pytest.approx(2.0)
    assert bus["b_shunt"] == pytest.approx(60.0)
    assert {ln["name"] for ln in stab.case["line_array"]} == {"l1_2_1", "t1_2_2"}
    assert [g["pgen"] for g in stab.case["generator_array"]] == [10.0, 20.0]
    (load,) = stab.case["demand_array"]
    assert (load["p"], load["q"]) == pytest.approx((60.0, 28.0))


def test_rev31_switched_shunt_has_no_stat(tmp_path: Path, data_dir: Path) -> None:
    # rev 31: the rev 33 sections, switched shunts without ADJM, STAT
    text = (data_dir / "pom_v33.raw").read_text(encoding="latin-1")
    text = text.replace("100.0, 33,", "100.0, 31,", 1)
    text = text.replace("4,1,0,1,1.05", "4,1,1.05").replace(
        "4,1,0,0,1.05,0.95,0,100.0,'',60.0,3,20.0\n", ""
    )
    raw = tmp_path / "v31.raw"
    raw.write_text(text, encoding="latin-1")
    stab = _convert(raw)
    assert _by(stab.case, "bus_array", "uid")[4]["b_shunt"] == pytest.approx(40.0)
    # without the quoted RMIDNT the positions are the revision's
    ac = parse_ac_raw_text(text.replace("100.0,'',40.0", "100.0,,40.0"))
    assert [s.bl for s in ac.shunts if s.switched] == [40.0]


def test_older_revision_is_refused(tmp_path: Path, data_dir: Path) -> None:
    raw = tmp_path / "v29.raw"
    text = (data_dir / "pom_v30.raw").read_text(encoding="latin-1")
    raw.write_text(text.replace("100.0, 30,", "100.0, 29,", 1), encoding="latin-1")
    with pytest.raises(ValueError, match="revision 29 is older"):
        parse_raw(raw)
