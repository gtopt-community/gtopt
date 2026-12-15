"""AC reader (rev 32-35), stability network case and dyr side-car.

``synth7_v33/34/35.raw`` are one original 7-bus case (no real system)
written in the three layouts: slack / PV / PQ buses, ZIP and negative
loads, a fixed and a switched shunt, a CW=2 / CZ=2 transformer with a
3 deg shift and magnetising branch, a 3-winding unit (star), and a
4-7 bus tie (a v34+ system switching device, a branch in v33).  Its
voltages were solved (Newton on this converter's own network case) so
the bus mismatch at the written voltages is below 1e-5 MVA: any
convention error in the conversion (tap side, CZ, CW, shift sign, ZIP,
shunt signs, star) shows up as a mismatch of MW.
"""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from psse2gtopt.ac_planning import to_psse_case
from psse2gtopt.ac_raw import parse_ac_raw, parse_ac_raw_text, tokens, unquote
from psse2gtopt.dyr import (
    build_sidecar,
    main as dyr_main,
    parse_dyr,
    parse_dyr_text,
    units_from_network,
    write_dyr,
)
from psse2gtopt.gtopt_writer import STAR_BUS_OFFSET, build_planning
from psse2gtopt.main import main as cli_main
from psse2gtopt.raw_parser import parse_raw
from psse2gtopt.stab_case import (
    StabCase,
    apply_to_planning,
    build_stab_case,
    mismatch,
    solved_voltages,
)
from psse2gtopt.stab_outputs import repairs_csv

REVS = (33, 34, 35)


@pytest.fixture(name="synth")
def _synth(data_dir: Path):
    def path(rev: int) -> Path:
        return data_dir / f"synth7_v{rev}.raw"

    return path


@pytest.fixture(name="synth_dyr")
def _synth_dyr(data_dir: Path) -> Path:
    return data_dir / "synth7.dyr"


def _planning(raw: Path) -> dict:
    return build_planning(parse_raw(raw), name="synth7")


# -- tokens ------------------------------------------------------------------


def test_tokens_quotes_comments_and_blanks() -> None:
    assert tokens("1,'A, B',  3 / comment, x") == ["1", "'A, B'", "3"]
    assert tokens("1 'A B' 3") == ["1", "'A B'", "3"]
    assert tokens("1,,3") == ["1", "", "3"]
    assert unquote("'  X1 '") == "X1"


# -- AC reader -----------------------------------------------------------------


@pytest.mark.parametrize("rev", REVS)
def test_ac_reader_counts(synth, rev: int) -> None:
    ac = parse_ac_raw(synth(rev))
    assert ac.rev == rev
    assert ac.sbase == pytest.approx(100.0)
    assert len(ac.buses) == 7
    assert len(ac.loads) == 5
    assert len(ac.gens) == 3
    assert len(ac.transformers) == 2
    assert [s.switched for s in ac.shunts] == [False, True]
    assert ac.shunts[1].bl == pytest.approx(20.0)  # BINIT
    gens = {g.bus: g for g in ac.gens}
    assert gens[2].mbase == pytest.approx(200.0)
    assert gens[2].zx == pytest.approx(0.25)
    assert gens[2].pt == pytest.approx(180.0)
    switch = [br for br in ac.branches if br.i == 4]
    assert len(switch) == 1
    assert switch[0].switch is (rev >= 34)
    assert switch[0].x == pytest.approx(2e-4)
    assert ac.branches[0].rate_b == pytest.approx(440.0)
    assert ac.transformers[1].windings[2].rate_c == pytest.approx(72.0)
    assert not ac.unmodeled


@pytest.mark.parametrize("rev", REVS)
def test_solved_case_has_no_mismatch(synth, rev: int) -> None:
    raw = synth(rev)
    ac = parse_ac_raw(raw)
    stab = build_stab_case(ac, _planning(raw), "synth7")
    assert not stab.repairs
    v = solved_voltages(ac, stab)
    worst = max(abs(d) for d in mismatch(stab.case, v).values())
    assert worst < 1e-4  # MVA
    assert set(stab.star_voltage) == {STAR_BUS_OFFSET}
    for array in ("bus_array", "line_array", "generator_array", "demand_array"):
        uids = [e["uid"] for e in stab.case[array]]
        names = [e["name"] for e in stab.case[array]]
        assert len(set(uids)) == len(uids)
        assert len(set(names)) == len(names)
    inj = [g for g in stab.case["generator_array"] if g["name"] == "inj6_2"]
    assert inj[0]["pgen"] == pytest.approx(12.0)
    lines = {ln["name"]: ln for ln in stab.case["line_array"]}
    t34 = lines["t3_4_1"]
    assert t34["shift"] == pytest.approx(3.0)
    assert t34["tap"] == pytest.approx(234.6 / 230.0)
    assert t34["x"] == pytest.approx(0.08)  # CZ=2: 0.12 * 100/150
    assert {f"t2_5_6_1_w{b}" for b in (2, 5, 6)} <= set(lines)


def test_mismatch_detects_a_wrong_conversion(synth) -> None:
    raw = synth(35)
    ac = parse_ac_raw(raw)
    stab = build_stab_case(ac, _planning(raw), "synth7")
    for ln in stab.case["line_array"]:
        if ln["name"] == "t3_4_1":
            ln["shift"] = -ln["shift"]
    worst = max(abs(d) for d in mismatch(stab.case, solved_voltages(ac, stab)).values())
    assert worst > 1.0


def test_planning_is_the_same_for_every_revision(synth) -> None:
    def system(rev: int) -> str:
        sys_ = _planning(synth(rev))["system"]
        for ln in sys_["line_array"]:
            ln["name"] = ln["name"].replace("_sw", "_")
            ln["reactance"] = round(ln["reactance"], 12)
        return json.dumps(sys_, sort_keys=True)

    assert system(33) == system(34) == system(35)
    case = to_psse_case(parse_ac_raw(synth(34)))
    assert case.case.rev == 34
    assert [g.pmax for g in case.gens] == pytest.approx([360.0, 180.0, 108.0])


def test_unmodeled_sections_are_reported(synth) -> None:
    text = synth(35).read_text(encoding="latin-1")
    text = text.replace(
        "0 / END OF TWO-TERMINAL DC DATA",
        "'DC1',1,5.0,100.0,400.0,0,0,0,'I',0,20,1.0\n"
        "1,1,15,5,0,10,230,1,1,1.1,0.9,0.006,0,0,0,'1',0,0\n"
        "3,1,15,5,0,10,230,1,1,1.1,0.9,0.006,0,0,0,'1',0,0\n"
        "0 / END OF TWO-TERMINAL DC DATA",
    )
    ac = parse_ac_raw_text(text)
    assert ac.unmodeled == {"two-terminal dc": 3}
    stab = build_stab_case(ac, {"system": {}}, "x")
    kinds = {r["kind"] for r in stab.repairs}
    assert "not_modeled" in kinds
    assert "not_in_planning" in kinds


def test_parallel_circuits_with_one_id_keep_their_uids(synth) -> None:
    """ACTIVSg2000 gives parallel circuits the same id ('BL'): one name."""
    text = synth(35).read_text(encoding="latin-1")
    text = text.replace(
        "     2,     3,'2 ',", "     2,     3,'1 ',", 1
    )  # the two 2-3 lines, both circuit 1
    ac = parse_ac_raw_text(text)
    planning = build_planning(to_psse_case(ac), name="x")
    stab = build_stab_case(ac, planning, "x")
    lines = stab.case["line_array"]
    assert len({ln["uid"] for ln in lines}) == len(lines)
    plan_uids = {ln["uid"] for ln in planning["system"]["line_array"]}
    assert {ln["uid"] for ln in lines} <= plan_uids
    assert sum(ln["name"] == "l2_3_1" for ln in lines) == 2
    assert not any(r["kind"] == "not_in_planning" for r in stab.repairs)


def test_repairs_island_and_floor(synth) -> None:
    raw = synth(34)
    text = raw.read_text(encoding="latin-1").replace("BKR 4-7", "BKR OPEN")
    # open the 4-7 tie: bus 7 (load only) becomes its own island
    lines = text.splitlines()
    k = next(i for i, ln in enumerate(lines) if "BKR OPEN" in ln)
    lines[k] = lines[k].replace(",1,1,1,2,", ",0,1,1,2,")
    ac = parse_ac_raw_text("\n".join(lines) + "\n")
    planning = build_planning(to_psse_case(ac), name="x")
    stab = build_stab_case(ac, planning, "x")
    out = {(r["element"], r["kind"]) for r in stab.repairs}
    assert ("bus", "outside_island") in out
    assert ("demand", "outside_island") in out
    assert 7 not in {b["uid"] for b in stab.case["bus_array"]}
    every = build_stab_case(ac, planning, "x", island="all")
    assert 7 in {b["uid"] for b in every.case["bus_array"]}
    floored = build_stab_case(parse_ac_raw(raw), _planning(raw), "x", z_min=1e-3)
    rep = [r for r in floored.repairs if r["kind"] == "z_floor"]
    assert [r["name"] for r in rep] == ["l4_7_sw1"]
    csv_text = repairs_csv(floored.repairs)
    assert csv_text.splitlines()[0] == "element,uid,name,kind,detail"
    assert "l4_7_sw1" in csv_text


def test_repairs_reach_the_planning(synth) -> None:
    raw = synth(34)
    lines = raw.read_text(encoding="latin-1").splitlines()
    k = next(i for i, ln in enumerate(lines) if "BKR 4-7" in ln)
    lines[k] = lines[k].replace(",1,1,1,2,", ",0,1,1,2,")
    ac = parse_ac_raw_text("\n".join(lines) + "\n")
    planning = build_planning(to_psse_case(ac), name="x")
    # a second reference in the island: demoted in both outputs
    other = next(b for b in ac.buses if b.ide == 2)
    other.ide = 3
    other.base_kv = 1e-3
    for b in planning["system"]["bus_array"]:
        if b["uid"] == other.number:
            b["reference_theta"] = 0.0
    stab = build_stab_case(ac, planning, "x")
    counts = apply_to_planning(planning, stab)
    sys_ = planning["system"]
    assert 7 not in {b["uid"] for b in sys_["bus_array"]}
    assert all(d["bus"] != 7 for d in sys_["demand_array"])
    assert counts["bus outside_island"] >= 1
    assert counts["bus reference_demoted"] == 1
    refs = [b for b in sys_["bus_array"] if "reference_theta" in b]
    slack = [b["uid"] for b in stab.case["bus_array"] if b.get("type") == "slack"]
    assert [b["uid"] for b in refs] == slack
    # every swing bus is already a planning reference, so
    # the slack needs no "reference = the stability case's slack" note
    assert counts["bus reference_set"] == 0
    # same buses in both outputs
    assert {b["uid"] for b in sys_["bus_array"]} == {
        b["uid"] for b in stab.case["bus_array"]
    }
    floored = parse_ac_raw(raw)
    plan2 = _planning(raw)
    st2 = build_stab_case(floored, plan2, "x", z_min=1e-3)
    assert apply_to_planning(plan2, st2)["line z_floor"] == 1
    ln = next(x for x in plan2["system"]["line_array"] if x["name"] == "l4_7_sw1")
    assert (ln["resistance"], ln["reactance"]) == (0.0, 1e-3)
    assert ln["description"].startswith("repair z_floor: |z|")
    # a planning element hanging on a dropped bus goes too
    plan3 = {
        "system": {
            "bus_array": [{"uid": 1, "name": "a"}],
            "line_array": [{"uid": 9, "name": "l", "bus_a": 1, "bus_b": 2}],
        }
    }
    st3 = StabCase(
        case={"bus_array": [{"uid": 1, "name": "a", "type": "slack"}]},
    )
    st3.repair("bus", 2, "b", "outside_island")
    st3.repair("line", 77, "ghost", "z_floor", "x")
    assert apply_to_planning(plan3, st3)["line outside_island"] == 1
    assert not plan3["system"]["line_array"]
    assert any(r["uid"] == 9 for r in st3.repairs)


def test_island_option_and_slack_are_checked(synth) -> None:
    ac = parse_ac_raw(synth(33))
    with pytest.raises(ValueError, match="island"):
        build_stab_case(ac, {}, "x", island="largest")
    for bus in ac.buses:
        if bus.ide == 3:
            bus.ide = 2
    with pytest.raises(ValueError, match="slack"):
        build_stab_case(ac, {}, "x")


def test_rev34_planning_through_parse_raw(synth) -> None:
    case = parse_raw(synth(35))
    assert case.case.rev == 35
    assert len(case.branches) == 5
    assert case.case.title1.startswith("SYNTHETIC")


# -- dyr ---------------------------------------------------------------------


def _stab(synth):
    raw = synth(35)
    ac = parse_ac_raw(raw)
    return ac, build_stab_case(ac, _planning(raw), "synth7")


def test_dyr_records(synth_dyr: Path) -> None:
    recs = parse_dyr(synth_dyr)
    assert [r.model for r in recs][:3] == ["GENROU", "IEEET1", "TGOV1"]
    assert recs[6].ident == "1"  # quoted id
    assert len(recs) == 11
    assert parse_dyr_text("junk /\n 1 'GENCLS' 1 3 0")[0].model == "GENCLS"


def test_dyr_trailing_comma_before_the_slash() -> None:
    """``..., 0.000, /USRWHT`` (ACTIVSg2000): no extra empty value."""
    rec = parse_dyr_text("1048 , 'TGOV1', 1 , 0.05, 0.5, 9.0, -9.0, 4.0, 6.0, 0.0, /X")
    assert rec[0].model == "TGOV1"
    assert rec[0].data == ["0.05", "0.5", "9.0", "-9.0", "4.0", "6.0", "0.0"]


def test_dyr_sidecar_and_unmapped(synth, synth_dyr: Path) -> None:
    ac, stab = _stab(synth)
    res = build_sidecar(parse_dyr(synth_dyr), ac, stab.units)
    assert res.mapped == {"machine": 3, "exciter": 2, "governor": 2, "pss": 1}
    reasons = {u["block"]: u["reason"] for u in res.unmapped}
    assert set(reasons) == {"GAST", "GENCLS", "SEXS"}
    assert "schema" in reasons["GAST"]
    assert "not in the network case" in reasons["GENCLS"]
    assert "bad record" in reasons["SEXS"]
    side = res.sidecar
    gencls = side["gencls_array"][0]
    assert gencls["xdp"] == pytest.approx(0.25)  # ZX of the RAW
    assert gencls["mbase"] == pytest.approx(200.0)
    assert side["ieeest_array"][0]["ics"] == 1
    assert isinstance(side["ieeest_array"][0]["ics"], int)
    assert len(side["provenance_array"]) == 8


_REGCA1 = (
    "2 'REGCA1' 1 1 0.02 10.0 0.9 0.4 1.22 1.2 0.8 0.4 -1.3\n"
    "   0.02 0.7 99.0 -99.0 0.7 /\n"
)


def test_dyr_regca1_is_a_converter(synth) -> None:
    ac, stab = _stab(synth)
    res = build_sidecar(parse_dyr_text(_REGCA1), ac, stab.units)
    assert res.mapped == {"converter": 1}
    assert not res.unmapped
    rec = res.sidecar["regca_array"][0]
    assert rec["lvplsw"] == 1
    assert isinstance(rec["lvplsw"], int)
    assert rec["tg"] == pytest.approx(0.02)
    assert rec["iolim"] == pytest.approx(-1.3)
    assert rec["accel"] == pytest.approx(0.7)
    assert rec["mbase"] == pytest.approx(200.0)  # MBASE of the RAW
    assert "ra" not in rec
    units = units_from_network(stab.case)
    text = write_dyr(res.sidecar, units)
    assert "'REGCA1'" in text
    again = build_sidecar(parse_dyr_text(text), ac, stab.units).sidecar
    assert again["regca_array"] == res.sidecar["regca_array"]


_CSVGN1 = "2 'CSVGN1' 1 20.0 0.0 1.0 0.154833 1.0 0.005167 0.0 1.0 0.0 60.0 /\n"


def test_dyr_csvgn1_is_a_facts_device(synth) -> None:
    ac, stab = _stab(synth)
    res = build_sidecar(parse_dyr_text(_CSVGN1), ac, stab.units)
    assert res.mapped == {"facts": 1}
    assert not res.unmapped
    rec = res.sidecar["csvgn1_array"][0]
    assert rec["k"] == pytest.approx(20.0)
    assert rec["t3"] == pytest.approx(0.154833)
    assert rec["cbase"] == pytest.approx(60.0)
    assert rec["mbase"] == pytest.approx(200.0)  # MBASE of the RAW
    units = units_from_network(stab.case)
    text = write_dyr(res.sidecar, units)
    assert "'CSVGN1'" in text
    again = build_sidecar(parse_dyr_text(text), ac, stab.units).sidecar
    assert again["csvgn1_array"] == res.sidecar["csvgn1_array"]


def test_dyr_gencls_h0_is_psse_infinite_inertia(synth) -> None:
    """PSS/E GENCLS H = 0: an EMF of infinite inertia behind ZSORCE."""
    ac, stab = _stab(synth)
    res = build_sidecar(parse_dyr_text("2 'GENCLS' 1 0.0 0.0 /\n"), ac, stab.units)
    rec = res.sidecar["gencls_array"][0]
    assert rec["h"] == 0.0
    assert rec["infinite_inertia"] is True
    assert "xdp" in rec  # ZSORCE kept
    res2 = build_sidecar(parse_dyr_text("2 'GENCLS' 1 4.0 0.0 /\n"), ac, stab.units)
    assert "infinite_inertia" not in res2.sidecar["gencls_array"][0]
    # the dyr does not carry it: writing back gives the same H = 0 record
    units = units_from_network(stab.case)
    again = build_sidecar(
        parse_dyr_text(write_dyr(res.sidecar, units)), ac, stab.units
    ).sidecar
    assert again["gencls_array"] == res.sidecar["gencls_array"]


def test_dyr_round_trip_is_exact(synth, synth_dyr: Path) -> None:
    ac, stab = _stab(synth)
    units = units_from_network(stab.case)
    assert units == stab.units
    first = build_sidecar(parse_dyr(synth_dyr), ac, stab.units).sidecar
    text = write_dyr(first, units)
    again = build_sidecar(parse_dyr_text(text), ac, stab.units).sidecar
    assert write_dyr(again, units) == text
    for key, value in first.items():
        if key == "provenance_array":  # written in model-array order
            order = sorted(value, key=lambda p: (p["array"], p["uid"]))
            assert sorted(again[key], key=lambda p: (p["array"], p["uid"])) == order
        elif key.endswith("_array") and key != "unmapped_array":
            assert again.get(key) == value


def test_write_dyr_needs_every_parameter(synth, synth_dyr: Path) -> None:
    ac, stab = _stab(synth)
    side = build_sidecar(parse_dyr(synth_dyr), ac, stab.units).sidecar
    del side["tgov1_array"][0]["dt"]
    with pytest.raises(ValueError, match="every ICON and CON"):
        write_dyr(side, stab.units)
    assert write_dyr({}, stab.units) == ""


def test_cli_writes_network_sidecar_and_dyr(
    synth, synth_dyr: Path, tmp_path: Path
) -> None:
    out = tmp_path / "case"
    cli_main([str(synth(35)), "-o", str(out), "--dyr", str(synth_dyr)])
    net = json.loads((out / "case.net.json").read_text(encoding="utf-8"))
    side = json.loads((out / "case.dyn.json").read_text(encoding="utf-8"))
    assert side["network"] == "case.net.json"
    assert side["planning"] == "case.json"
    assert len(net["bus_array"]) == 8
    assert not (out / "case.stab_repairs.csv").exists()
    dyr_out = tmp_path / "back.dyr"
    assert (
        dyr_main(
            [str(out / "case.dyn.json"), str(out / "case.net.json"), "-o", str(dyr_out)]
        )
        == 0
    )
    assert "'GENROU' '1'" in dyr_out.read_text(encoding="utf-8")


def test_cli_stab_repairs_csv(synth, tmp_path: Path) -> None:
    out = tmp_path / "case"
    cli_main([str(synth(34)), "-o", str(out), "--stab", "--stab-z-min", "1e-3"])
    assert (out / "case.net.json").exists()
    assert not (out / "case.dyn.json").exists()
    assert "z_floor" in (out / "case.stab_repairs.csv").read_text(encoding="utf-8")
    plan = json.loads((out / "case.json").read_text(encoding="utf-8"))
    assert any(
        "repair z_floor" in (ln.get("description") or "")
        for ln in plan["system"]["line_array"]
    )


def test_cli_declares_impedance_units(synth, tmp_path: Path) -> None:
    out = tmp_path / "case"
    cli_main([str(synth(33)), "-o", str(out), "--declare-impedance-units"])
    plan = json.loads((out / "case.json").read_text(encoding="utf-8"))
    assert plan["options"]["model_options"]["line_impedance_units"] == "pu"
    out2 = tmp_path / "case2"
    cli_main([str(synth(33)), "-o", str(out2)])
    plan2 = json.loads((out2 / "case2.json").read_text(encoding="utf-8"))
    assert "line_impedance_units" not in plan2["options"]["model_options"]
