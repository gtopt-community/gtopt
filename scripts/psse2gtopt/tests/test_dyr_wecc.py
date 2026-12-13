"""PSS/E dyr: WECC renewables (REGCA1, REECA1, REECB1, REPCA1) and GGOV1.

Hand-written records on the synthetic ``synth7_v35.raw`` (no real
system).  Bus 5 is radial (its only line is the 3-winding unit's
winding, its only injection the unit), bus 2 is not (lines to 1 and 3,
the 3-winding unit).  Parameter values are the generic WECC / PSS/E
example magnitudes, in PSS/E ICON / CON order.

``GTOPT_STAB_BIN=<gtopt-stability build>/standalone/gtopt_stab`` adds
the end-to-end check: the converted case passes ``--check`` (load flow
and initialisation) and runs a bus fault.
"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path

import pytest

from gtopt_shared.dyn_schema import MODELS, SchemaError
from psse2gtopt.ac_raw import parse_ac_raw
from psse2gtopt.dyr import (
    DyrResult,
    build_sidecar,
    parse_dyr_text,
    units_from_network,
    write_dyr,
)
from psse2gtopt.gtopt_writer import build_planning
from psse2gtopt.main import main as cli_main
from psse2gtopt.raw_parser import parse_raw
from psse2gtopt.stab_case import StabCase, build_stab_case


@pytest.fixture(name="case")
def _case(data_dir: Path):
    raw = data_dir / "synth7_v35.raw"
    ac = parse_ac_raw(raw)
    stab = build_stab_case(ac, build_planning(parse_raw(raw), name="s"), "s")
    return ac, stab


def _regca(bus: int) -> str:
    return (
        f"{bus} 'REGCA1' 1 1 0.02 10.0 0.9 0.4 1.22 1.2 0.9 0.5 -1.3\n"
        "   0.02 0.0 100.0 -100.0 0.7 /\n"
    )


def _reeca(bus: int, icons: str = "0 0 1 0 0 0", thld: str = "0.0 0.0") -> str:
    # ICONs: remote bus, PFFLAG, VFLAG, QFLAG, PFLAG, PQFLAG; 45 CONs
    return (
        f"{bus} 'REECA1' 1 {icons}\n"
        f"  -99.0 99.0 0.02 0.0 0.0  0.0 1.1 -1.0 0.0 0.0 {thld} 0.05\n"
        "   0.44 -0.44 1.1 0.9 0.0  0.01 10.0 60.0 0.0 0.02 99.0 -99.0\n"
        "   1.0 0.0 1.6 0.02\n"
        "  -1.0 1.6 2.0 1.6 0.0 0.0 0.0 0.0\n"  # VDL1: 2 points, zero padded
        "  -1.0 1.6 2.0 1.6 0.0 0.0 0.0 0.0 /\n"  # VDL2
    )


def _reecb(bus: int) -> str:
    return (
        f"{bus} 'REECB1' 1 0 0 0 0 1\n"
        "  -99.0 99.0 0.02 -0.01 0.01 1.0 1.1 -1.1 0.0 0.05 0.44 -0.44\n"
        "   1.05 0.9 0.0 0.01 10.0 60.0 0.02 99.0 -99.0 1.2 0.0 1.11 0.02 /\n"
    )


def _repca(bus: int, icons: str = "0 0 0 '0 ' 0 0 1") -> str:
    # ICONs: regulated bus, branch from, to, ckt, VCFLAG, REFFLAG, FFLAG
    return (
        f"{bus} 'REPCA1' 1 {icons}\n"
        "   0.02 18.0 5.0 0.0 0.05 0.0 0.0 0.0 0.02 0.1 -0.1 -1.0 1.0\n"
        "   0.43 -0.43 1.0 0.05 0.25 -1.0 1.0 99.0 -99.0 1.0 0.0 0.1\n"
        "   0.0 0.0 /\n"
    )


def _genrou(bus: int) -> str:
    return (
        f"{bus} 'GENROU' 1 7.0 0.03 0.75 0.05 5.0 0.0 1.8 1.7 0.3 0.55\n"
        "   0.25 0.2 0.1 0.4 /\n"
    )


_GGOV1_33 = (
    "1 'GGOV1' 1 1 1 0.04 1.0 0.05 -0.05 10.0 2.0 0.0 1.0 1.0 0.15\n"
    "  0.1289 1.3041 0.2 0.5 0.0 {teng} 3.0 1.0 1.0 1.0 {dm} 0.1 -0.1 0.0\n"
    "  0.01 10.0 0.1 390.24 0.0 4.0 5.0 {rup} -99.0{delt} /\n"
)


def _ggov1(teng=0.0, dm=0.0, rup=99.0, delt="", rselect=1) -> str:
    text = _GGOV1_33.format(teng=teng, dm=dm, rup=rup, delt=delt)
    return text.replace("'GGOV1' 1 1", f"'GGOV1' 1 {rselect}", 1)


def _build(case, text: str, *, network: bool = True) -> DyrResult:
    ac, stab = case
    return build_sidecar(
        parse_dyr_text(text),
        ac,
        stab.units,
        network_case=stab.case if network else None,
    )


def _reasons(res: DyrResult) -> dict[str, str]:
    return {u["block"]: u["reason"] for u in res.unmapped}


def _line_uid(stab: StabCase, name: str) -> int:
    return next(ln["uid"] for ln in stab.case["line_array"] if ln["name"] == name)


def _round_trip(case, res: DyrResult) -> str:
    _, stab = case
    text = write_dyr(res.sidecar, units_from_network(stab.case), stab.case)
    again = _build(case, text)
    for key, value in res.sidecar.items():
        # provenance notes of the first read (VDL padding) go with the
        # canonical write
        if key.endswith("_array") and key not in ("unmapped_array", "provenance_array"):
            assert again.sidecar.get(key) == value, key
    # a fixed point after the first canonical write
    assert write_dyr(again.sidecar, units_from_network(stab.case), stab.case) == text
    return text


# -- schema ------------------------------------------------------------------


def test_schema_dyr_layout() -> None:
    assert len(MODELS["reeca"].dyr_names) == 6 + 45
    assert len(MODELS["reecb"].dyr_names) == 5 + 25
    assert len(MODELS["repca"].dyr_names) == 7 + 27
    assert len(MODELS["ggov1"].dyr_names) == 2 + 34
    assert MODELS["ggov1"].dyr_tail == 1
    assert MODELS["reeca"].dyr_icons is not None
    assert MODELS["reeca"].dyr_icons[0] == "ireg"
    assert MODELS["repca"].kind == "plant"
    assert MODELS["reeca"].kind == MODELS["reecb"].kind == "electrical"
    assert {"line", "busr", "line_end", "reec", "vref"} <= set(MODELS["repca"].extra)
    # a dyr-only ICON is never a record member
    assert "ireg" not in MODELS["reeca"].params
    assert "brckt" not in MODELS["repca"].params


# -- REGCA1 + REECA1 + REPCA1 ------------------------------------------------


def test_wecc_plant_on_a_radial_bus(case) -> None:
    _, stab = case
    res = _build(case, _repca(5) + _reeca(5) + _regca(5))  # any file order
    assert res.mapped == {"converter": 1, "electrical": 1, "plant": 1}
    assert not res.unmapped
    side = res.sidecar
    gen = side["regca_array"][0]["generator"]
    reec = side["reeca_array"][0]
    assert reec["generator"] == gen
    assert (reec["pfflag"], reec["vflag"], reec["qflag"]) == (0, 1, 0)
    assert (reec["pflag"], reec["pqflag"]) == (0, 0)
    assert isinstance(reec["vflag"], int)
    assert "ireg" not in reec
    assert reec["vdip"] == pytest.approx(-99.0)
    assert reec["iqh1"] == pytest.approx(1.1)
    assert reec["kvi"] == pytest.approx(60.0)
    assert reec["imax"] == pytest.approx(1.6)
    assert reec["tpord"] == pytest.approx(0.02)
    assert "mbase" not in reec  # the converter's
    # VDL1: (-1, 1.6), (2, 1.6), zero padding moved past the end, flat
    assert [reec[f"vq{k}"] for k in range(1, 5)] == [-1.0, 2.0, 3.0, 4.0]
    assert [reec[f"iq{k}"] for k in range(1, 5)] == [1.6] * 4
    assert [reec[f"vp{k}"] for k in range(1, 5)] == [-1.0, 2.0, 3.0, 4.0]
    plant = side["repca_array"][0]
    assert plant["generator"] == gen
    assert plant["reec"] == [reec["uid"]]
    assert plant["line"] == _line_uid(stab, "t2_5_6_1_w5")
    assert plant["line_end"] == 5
    assert "busr" not in plant
    assert plant["vref"] == 0.0
    assert (plant["vcflag"], plant["refflag"], plant["fflag"]) == (0, 0, 1)
    assert plant["kp"] == pytest.approx(18.0)
    assert plant["dbd1"] == pytest.approx(-1.0)
    assert plant["dup"] == pytest.approx(0.0)
    notes = {
        p["array"]: p.get("notes", [])
        for p in side["provenance_array"]
        if p["array"] in ("reeca_array", "repca_array")
    }
    assert any(n.startswith("exact: VDL1") for n in notes["reeca_array"])
    assert any("radial" in n for n in notes["repca_array"])
    assert not res.warnings  # exact rewrites are notes, not warnings
    text = _round_trip(case, res)
    assert "'REPCA1'" in text and "0 0 '0'" in text  # no branch again


def test_repca1_measured_branch_and_regulated_bus(case) -> None:
    _, stab = case
    text = _regca(2) + _reeca(2) + _repca(2, "1 3 2 '2 ' 1 1 0")
    res = _build(case, text)
    assert not res.unmapped
    plant = res.sidecar["repca_array"][0]
    # branch 2-3 ckt 2, given from 3: measured at bus 3
    assert plant["line"] == _line_uid(stab, "l2_3_2")
    assert plant["line_end"] == 3
    assert plant["busr"] == 1
    assert (plant["vcflag"], plant["refflag"], plant["fflag"]) == (1, 1, 0)
    back = _round_trip(case, res)
    assert "'REPCA1' '1' 1 3 2 '2'" in back
    # a 2-winding transformer is a branch too, a 3-winding one is not
    res_t = _build(case, _regca(2) + _reeca(2) + _repca(2, "0 4 3 '1' 0 0 1"))
    assert res_t.sidecar["repca_array"][0]["line"] == _line_uid(stab, "t3_4_1")
    assert res_t.sidecar["repca_array"][0]["line_end"] == 4
    _round_trip(case, res_t)
    res_3 = _build(case, _regca(2) + _reeca(2) + _repca(2, "0 2 5 '1' 0 0 1"))
    assert "not in the network" in _reasons(res_3)["REPCA1"]
    res_l = _build(case, _regca(2) + _reeca(2) + _repca(2, "0 2 1 '1' 0 0 1"))
    assert res_l.sidecar["repca_array"][0]["line"] == _line_uid(stab, "l1_2_1")
    assert res_l.sidecar["repca_array"][0]["line_end"] == 2


def test_repca1_without_branch_needs_a_radial_bus(case) -> None:
    res = _build(case, _regca(2) + _reeca(2) + _repca(2))
    assert res.mapped == {"converter": 1, "electrical": 1}
    assert "not radial" in _reasons(res)["REPCA1"]


def test_repca1_refusals(case) -> None:
    base = _regca(2) + _reeca(2)
    cases = {
        "0 2 3 '9' 0 0 1": "measured branch not in the network case",
        "0 2 0 '1' 0 0 1": "measured branch not in the network case",
        "77 2 3 '1' 0 0 1": "regulated bus not in the network case",
        "0 2 3 '1' 2 0 1": "vcflag = 2 is not 0 | 1",
    }
    for icons, reason in cases.items():
        res = _build(case, base + _repca(2, icons))
        assert reason in _reasons(res)["REPCA1"], icons
    res = _build(case, base + _repca(2, "0 2 3 '1' 0 0 1"), network=False)
    assert "no network case" in _reasons(res)["REPCA1"]


def test_orphans_are_listed(case) -> None:
    res = _build(case, _reeca(5) + _repca(5))
    reasons = _reasons(res)
    assert "no REGCA1" in reasons["REECA1"]
    assert "no REECA1 / REECB1" in reasons["REPCA1"]
    assert not res.mapped
    # a governor on a converter, a governor without a machine
    res = _build(case, _regca(5) + "5 'TGOV1' 1 0.05 0.49 1.0 0.0 2.1 7.0 0.0 /\n")
    assert "is a REGCA1" in _reasons(res)["TGOV1"]
    res = _build(case, _ggov1())
    assert "no machine model" in _reasons(res)["GGOV1"]
    # a PSS drives the exciter: none mapped on the unit
    pss = "1 'IEEEST' 1 1 0 0.0 0.0 0.0 0.0 0.0 0.0 0.15 0.05 0.15 0.05\n"
    pss += "  10.0 10.0 20.0 0.1 -0.1 0.0 0.0 /\n"
    res = _build(case, _genrou(1) + pss)
    assert "no exciter mapped" in _reasons(res)["IEEEST"]
    sexs = "1 'SEXS' 1 0.1 10.0 100.0 0.05 0.0 4.0 /\n"
    res = _build(case, pss + sexs + _genrou(1))  # file order does not matter
    assert res.mapped == {"machine": 1, "exciter": 1, "pss": 1}
    # one electrical control per converter
    res = _build(case, _regca(5) + _reeca(5) + _reecb(5))
    assert "second electrical control" in _reasons(res)["REECB1"]
    assert res.mapped == {"converter": 1, "electrical": 1}


def test_reeca1_flags_and_warnings(case) -> None:
    res = _build(case, _regca(5) + _reeca(5, "2 1 1 1 1 1", thld="0.1 0.0"))
    assert not res.unmapped
    reec = res.sidecar["reeca_array"][0]
    assert reec["pflag"] == 0  # PFLAG 1: no drive train
    assert reec["pqflag"] == 1
    assert reec["thld"] == pytest.approx(0.1)  # kept, gtopt-stability warns too
    text = "\n".join(res.warnings)
    assert "ireg 2" in text
    assert "pflag 1" in text
    assert "thld = 0.1" in text
    assert all(w.startswith("REECA1 5 '1': ") for w in res.warnings)
    # the remote bus = the unit's bus is local control: no warning
    res = _build(case, _regca(5) + _reeca(5, "5 0 1 0 0 0"))
    assert not res.warnings or all("VDL" in w for w in res.warnings)
    res = _build(case, _regca(5) + _reeca(5, "0 0 1 0 0 3"))
    assert "pqflag = 3 is not 0 | 1" in _reasons(res)["REECA1"]


def test_reeca1_vdl_tables(case) -> None:
    def with_vdl1(points: str) -> str:
        text = _reeca(5)
        old = "  -1.0 1.6 2.0 1.6 0.0 0.0 0.0 0.0\n"
        return text.replace(old, f"  {points}\n", 1)

    full = with_vdl1("0.1 0.5 0.5 1.0 0.9 1.2 1.2 1.6")
    res = _build(case, _regca(5) + full)
    reec = res.sidecar["reeca_array"][0]
    assert [reec[f"vq{k}"] for k in range(1, 5)] == [0.1, 0.5, 0.9, 1.2]
    assert [reec[f"iq{k}"] for k in range(1, 5)] == [0.5, 1.0, 1.2, 1.6]
    assert not any("VDL1" in w for w in res.warnings)
    three = with_vdl1("0.1 0.5 0.5 1.0 0.9 1.2 0.0 0.0")
    reec = _build(case, _regca(5) + three).sidecar["reeca_array"][0]
    assert (reec["vq4"], reec["iq4"]) == (1.9, 1.2)
    bad = with_vdl1("0.1 0.5 0.9 1.0 0.5 1.2 0.0 0.0")
    assert (
        "VDL1 voltages not increasing"
        in _reasons(_build(case, _regca(5) + bad))["REECA1"]
    )
    one = with_vdl1("0.0 0.0 0.0 0.0 0.0 0.0 0.0 0.0")
    assert "fewer than 2 points" in _reasons(_build(case, _regca(5) + one))["REECA1"]


def test_reecb1_drives_the_converter(case) -> None:
    res = _build(case, _regca(5) + _reecb(5) + _repca(5))
    assert res.mapped == {"converter": 1, "electrical": 1, "plant": 1}
    reec = res.sidecar["reecb_array"][0]
    assert reec["pqflag"] == 1
    assert reec["kqv"] == pytest.approx(1.0)
    assert reec["tpord"] == pytest.approx(0.02)
    assert res.sidecar["repca_array"][0]["reec"] == [reec["uid"]]
    _round_trip(case, res)


# -- GGOV1 -------------------------------------------------------------------


def test_ggov1_33_and_34_cons(case) -> None:
    res = _build(case, _genrou(1) + _ggov1())
    assert res.mapped == {"machine": 1, "governor": 1}
    gov = res.sidecar["ggov1_array"][0]
    assert (gov["rselect"], gov["flag"]) == (1, 1)
    assert gov["r"] == pytest.approx(0.04)
    assert gov["kturb"] == pytest.approx(1.3041)
    assert gov["trate"] == pytest.approx(390.24)
    assert gov["rdown"] == pytest.approx(-99.0)
    assert "delt" not in gov
    assert any("DELT absent" in w for w in res.warnings)
    text = _round_trip(case, res)
    assert "'GGOV1'" in text
    res34 = _build(case, _genrou(1) + _ggov1(delt=" 0.005"))
    assert res34.sidecar["ggov1_array"][0]["delt"] == pytest.approx(0.005)
    assert not res34.warnings
    _round_trip(case, res34)


# -- IEEEG3 ------------------------------------------------------------------

#: PSS/E IEEEG3 record: TG TP Uo Uc PMAX PMIN sigma delta TR TW a11 a13
#: a21 a23 (typical servo and droops, the IEEE 1973 ideal turbine)
_IEEEG3 = (
    "1 'IEEEG3' 1 0.05 0.04 0.1 -0.1 1.0 0.0 0.05 0.3 5.0 1.0\n   0.5 1.0 1.5 1.0 /\n"
)


def test_ieeeg3_record(case) -> None:
    res = _build(case, _genrou(1) + _IEEEG3)
    assert res.mapped == {"machine": 1, "governor": 1}
    assert not res.unmapped and not res.warnings
    gov = res.sidecar["ieeeg3_array"][0]
    assert gov["generator"] == 1
    assert list(gov)[3:] == list(MODELS["ieeeg3"].cons)
    assert (gov["uo"], gov["uc"]) == (pytest.approx(0.1), pytest.approx(-0.1))
    assert (gov["sigma"], gov["delta"]) == (pytest.approx(0.05), pytest.approx(0.3))
    assert gov["a21"] == pytest.approx(1.5)
    text = _round_trip(case, res)
    assert "'IEEEG3'" in text
    # a short record (13 CONs) is refused, never padded
    short = _IEEEG3.replace(" 1.0 /", " /")
    res13 = _build(case, _genrou(1) + short)
    assert not res13.sidecar.get("ieeeg3_array")
    assert "IEEEG3" in _reasons(res13)
    # without a machine model it is an orphan
    orphan = _build(case, _IEEEG3)
    assert not orphan.sidecar.get("ieeeg3_array")
    assert "IEEEG3" in _reasons(orphan)


def test_ggov1_refusals_and_warnings(case) -> None:
    def reason(**kw) -> str:
        return _reasons(_build(case, _genrou(1) + _ggov1(**kw))).get("GGOV1", "")

    assert "teng > 0" in reason(teng=0.1)
    assert "dm < 0" in reason(dm=-0.1)
    assert "rselect = 3" in reason(rselect=3)
    res = _build(case, _genrou(1) + _ggov1(rup=0.5))
    assert any("rup = 0.5 not modelled" in w for w in res.warnings)
    short = _ggov1().replace(" -99.0 /", " /")
    assert (
        "34 values, GGOV1 has 35 to 36"
        in _reasons(_build(case, _genrou(1) + short))["GGOV1"]
    )


def test_write_dyr_repca1_needs_a_branch(case) -> None:
    _, stab = case
    res = _build(case, _regca(5) + _reeca(5) + _repca(5))
    side = res.sidecar
    side["repca_array"][0]["line_end"] = 9000001  # the star end: no branch
    with pytest.raises(SchemaError, match="is no PSS/E branch"):
        write_dyr(side, units_from_network(stab.case), stab.case)


# -- CLI and gtopt-stability -------------------------------------------------


# TGOV1, not GGOV1: gtopt-stability does not start GGOV1 in equilibrium
# with the load limiter's integrator wound up (low load, kiload > 0)
_IBR_DYR = _genrou(1) + "1 'TGOV1' 1 0.05 0.49 1.0 0.0 2.1 7.0 0.0 /\n"
_IBR_DYR += "2 'GENCLS' 1 4.0 0.0 /\n" + _regca(5)
_IBR_DYR += _reeca(5) + _repca(5)


def test_cli_wecc_case(data_dir: Path, tmp_path: Path) -> None:
    dyr = tmp_path / "ibr.dyr"
    dyr.write_text(_IBR_DYR, encoding="utf-8")
    out = tmp_path / "ibr"
    cli_main([str(data_dir / "synth7_v35.raw"), "-o", str(out), "--dyr", str(dyr)])
    side = json.loads((out / "ibr.dyn.json").read_text(encoding="utf-8"))
    for array in ("genrou_array", "tgov1_array", "regca_array", "reeca_array"):
        assert len(side[array]) == 1, array
    assert side["repca_array"][0]["line_end"] == 5
    assert "unmapped_array" not in side
    stab_bin = os.environ.get("GTOPT_STAB_BIN", "")
    if not stab_bin:
        pytest.skip("GTOPT_STAB_BIN not set: gtopt-stability run skipped")
    events = tmp_path / "fault.dyn.json"
    events.write_text(
        json.dumps(
            {
                "event_array": [
                    {
                        "uid": 1,
                        "name": "f",
                        "time": 0.5,
                        "type": "bus_fault",
                        "bus": 3,
                        "r": 0.0,
                        "x": 0.05,
                    },
                    {
                        "uid": 2,
                        "name": "c",
                        "time": 0.6,
                        "type": "clear_fault",
                        "bus": 3,
                    },
                ]
            }
        ),
        encoding="utf-8",
    )
    base = [
        stab_bin,
        "--case",
        str(out / "ibr.net.json"),
        "--dyn",
        str(out / "ibr.dyn.json"),
    ]
    check = subprocess.run(
        [*base, "--check"], capture_output=True, text=True, check=False
    )
    assert check.returncode == 0, check.stdout[-4000:] + check.stderr[-4000:]
    run = subprocess.run(
        [
            *base,
            "--dyn",
            str(events),
            "--t-end",
            "3",
            "--out",
            str(tmp_path / "traj.csv"),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 0, run.stderr[-4000:]
    assert (tmp_path / "traj.csv").stat().st_size > 0


def test_static_load_models_have_no_dyr_record() -> None:
    """zip_load / exp_load (pf2gtopt --load-models) are not PSS/E dyr
    models: the writer skips them, the reader never maps a dyr name to
    them."""
    side = {
        "zip_load_array": [{"uid": 1, "name": "d", "demand": 9, "pz": 1.0}],
        "exp_load_array": [{"uid": 1, "name": "d", "demand": 9, "np": 1.3, "nq": 3}],
    }
    assert write_dyr(side, {}).strip() == ""
    assert MODELS["zip_load"].ref == MODELS["exp_load"].ref == "demand"
    from psse2gtopt import dyr  # noqa: PLC0415

    by_psse = getattr(dyr, "_BY_PSSE")  # noqa: B009
    assert "zip_load" not in by_psse and "exp_load" not in by_psse
