# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typical REGC_A / REEC_B sets, real ElmDsl parameters first, report."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.dyn_schema import MODELS
from pf2gtopt import controllers as ctl
from pf2gtopt import ibr_typical as it
from pf2gtopt.dgs_reader import parse_dgs_text
from pf2gtopt.dynamics import (
    IBR_DSL_FORMAT,
    build_dynamics,
    ibr_model_key,
    ibr_parameters,
)
from pf2gtopt.gtopt_writer import WriterOptions, build_planning
from pf2gtopt.network import extract_network
from pf2gtopt.tests.dgs_builder import STAT_COLS, DgsBuilder
from pf2gtopt.tests.test_controllers import GENS, REECB, REGCA, _dyn, _library


def _lib() -> dict:
    return ctl.load_library(json.dumps(_library()))


def _rec(dyn: dict, array: str, gen: int) -> dict:
    return next(r for r in dyn[array] if r["generator"] == gen)


def _prov(dyn: dict, array: str, uid: int) -> dict:
    return next(
        p for p in dyn["provenance_array"] if p["array"] == array and p["uid"] == uid
    )


# --------------------------------------------------------------- the set


def test_overlay_values_cited() -> None:
    pv = it.typical_overlay("wecc", "pv")
    assert pv["electrical"]["vdip"] == 0.9
    assert pv["electrical"]["vup"] == 1.1
    assert pv["electrical"]["kqv"] == 2.0
    assert pv["electrical"]["iqh1"] == 1.0 and pv["electrical"]["iql1"] == -1.0
    assert pv["electrical"]["pmin"] == 0.0
    assert pv["converter"]["lvplsw"] == 0  # EPRI Table 4-2 typical
    assert pv["converter"]["zerox"] == 0.4 and pv["converter"]["lvpl1"] == 1.22
    assert pv["converter"]["volim"] == 1.2 and pv["converter"]["khv"] == 0.7
    # battery keeps its library pmin (storage)
    assert "pmin" not in it.typical_overlay("wecc", "bess")["electrical"]
    assert not it.typical_overlay("legacy", "pv")
    with pytest.raises(ValueError, match="unknown IBR typical set"):
        it.typical_overlay("nope", "pv")


def test_set_is_complete_and_disjoint() -> None:
    """Every library REGCA / REECB parameter is either cited or kept
    with its published range; every cited name is a schema parameter."""
    lib = set(REGCA) | set(REECB)
    cited = set(it.WECC_REGCA) | set(it.WECC_REECB)
    assert lib == cited | set(it.KEPT_FROM_LIBRARY)
    assert not cited & set(it.KEPT_FROM_LIBRARY)
    assert set(it.WECC_REGCA) <= set(MODELS["regca"].params)
    assert set(it.WECC_REECB) <= set(MODELS["reecb"].params)
    assert all(src for _, src in [*it.WECC_REGCA.values(), *it.WECC_REECB.values()])


def test_reference_text() -> None:
    assert it.typical_reference("legacy", "lib ref") == "typical: lib ref"
    ref = it.typical_reference("wecc", "lib ref")
    assert "EPRI 3002027129" in ref and "Table 4-4" in ref and "p. 61" in ref
    assert "kqp" in ref and "lib ref" in ref


# ---------------------------------------------------- controllers.complete


def test_default_is_cited_set() -> None:
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True)
    reec = _rec(dyn, "reecb_array", 3)
    assert (reec["vdip"], reec["vup"], reec["kqv"]) == (0.9, 1.1, 2.0)
    assert reec["tpord"] == 0.02 and reec["dpmax"] == 999.0
    # no published point value: library kept
    assert reec["kqi"] == REECB["kqi"] and reec["imax"] == REECB["imax"]
    assert reec["pqflag"] == 0
    conv = _rec(dyn, "regca_array", 3)
    assert conv["zerox"] == 0.4 and conv["lvpnt1"] == 0.8 and conv["mbase"] == 50.0
    assert _rec(dyn, "reecb_array", 4)["pmin"] == -1.0  # BESS
    prov = _prov(dyn, "reecb_array", reec["uid"])
    assert "EPRI 3002027129" in prov["fallback_source"]
    assert "vdip" in prov["fallback_params"]
    by = {r.uid: r for r in rows}
    assert by[3].converter == "typical"
    assert "typical set wecc" in by[3].notes[-1]


def test_legacy_option_keeps_library() -> None:
    dyn = _dyn()
    ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True, ibr_typical="legacy")
    reec = _rec(dyn, "reecb_array", 3)
    assert (reec["vdip"], reec["vup"], reec["kqv"]) == (-99.0, 99.0, 0.0)
    assert _rec(dyn, "regca_array", 3)["zerox"] == 0.5
    prov = _prov(dyn, "reecb_array", reec["uid"])
    assert prov["fallback_source"] == "typical: ibr ref"


def test_unknown_set_rejected() -> None:
    with pytest.raises(ValueError, match="unknown IBR typical set"):
        ctl.complete(_dyn(), GENS, _lib(), "l", None, ibr=True, ibr_typical="x")


def _entry(gen: int, model: str, params: dict[str, Any]) -> dict[str, Any]:
    return {
        "generator": gen,
        "unit": "U",
        "model": model,
        "block": model.upper(),
        "frame": "F",
        "dsl": f"dsl {model}",
        "names": "parameterNames",
        "params": params,
        "ignored": [],
    }


def _ibr_doc(*entries: dict[str, Any]) -> str:
    return json.dumps({"format": IBR_DSL_FORMAT, "ibr_dsl_array": list(entries)})


def test_real_dsl_parameters_win() -> None:
    dsl = ctl.load_ibr_dsl(
        _ibr_doc(
            _entry(3, "reecb", {"vdip": 0.85, "kqv": 3.0, "pqflag": 1.0}),
            _entry(3, "regca", {"accel": 0.5}),
        )
    )
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True, ibr_dsl=dsl)
    reec = _rec(dyn, "reecb_array", 3)
    assert reec["vdip"] == 0.85 and reec["kqv"] == 3.0
    assert reec["pqflag"] == 1 and isinstance(reec["pqflag"], int)
    assert reec["vup"] == 1.1  # missing in the DSL: cited typical
    conv = _rec(dyn, "regca_array", 3)
    assert conv["accel"] == 0.5  # not in the library: taken from the DSL
    prov = _prov(dyn, "reecb_array", reec["uid"])
    assert "vdip" not in prov["fallback_params"] and "vup" in prov["fallback_params"]
    assert prov["notes"] == ["ElmDsl dsl reecb (REECB): kqv, pqflag, vdip from the DGS"]
    by = {r.uid: r for r in rows}
    assert by[3].converter == "dsl+typical"
    assert "4 from the DGS ElmDsl" in by[3].notes[-1]
    assert by[4].converter == "typical"  # BESS: no DSL
    assert ctl._bucket("dsl+typical") == "source+typical"  # pylint: disable=protected-access
    assert ctl._bucket("dsl") == "source"  # pylint: disable=protected-access


def test_complete_dsl_set_is_source() -> None:
    dsl = ctl.load_ibr_dsl(
        _ibr_doc(
            _entry(3, "reecb", {**REECB, "vdip": 0.8}),
            _entry(3, "regca", dict(REGCA)),
        )
    )
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True, ibr_dsl=dsl)
    assert {r.uid: r for r in rows}[3].converter == "dsl"
    assert _rec(dyn, "reecb_array", 3)["vdip"] == 0.8
    prov = _prov(dyn, "reecb_array", _rec(dyn, "reecb_array", 3)["uid"])
    assert prov["fallback_params"] == []


def test_charging_unit_with_dsl_loses_its_converter() -> None:
    dsl = ctl.load_ibr_dsl(_ibr_doc(_entry(4, "reecb", {"vdip": 0.85})))
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True, ibr_dsl=dsl)
    net = {"generator_array": [{"uid": 4, "pgen": -5.0}]}
    assert ctl.drop_charging_converters(dyn, rows, net) == ["BESS D"]
    assert {r.uid: r for r in rows}[4].converter == "none"


def test_load_ibr_dsl_rejects_bad_input() -> None:
    with pytest.raises(ValueError, match="format"):
        ctl.load_ibr_dsl(json.dumps({"format": "x"}))
    with pytest.raises(ValueError, match="unknown model"):
        ctl.load_ibr_dsl(_ibr_doc(_entry(3, "reeca", {})))
    assert not ctl.ibr_real(None)


# ------------------------------------------------------------------ report


def test_report_lists_typical_units() -> None:
    dsl = ctl.load_ibr_dsl(_ibr_doc(_entry(3, "reecb", {"vdip": 0.85})))
    gens = [*GENS, {"uid": 7, "name": "WF G", "type": "wind", "capacity": 30.0}]
    dyn = _dyn()
    rows = ctl.complete(dyn, gens, _lib(), "lib.json", None, ibr=True, ibr_dsl=dsl)
    assert ctl.ibr_origin_counts(rows) == {"dsl+typical": 1, "typical": 2}
    md = ctl.coverage_md(rows, "wecc")
    assert "## Inverter-based units: converter parameters" in md
    assert "Typical set: `wecc`" in md
    assert "### Units on typical converter parameters (3)" in md
    assert "| 3 | PFV C | solar | 0.0 | dsl+typical |" in md
    assert "| 7 | WF G | wind | 0.0 | typical |" in md
    assert "| typical | 2 |" in md
    # without the option, and without IBR units, no section
    assert "Inverter-based units" not in ctl.coverage_md(rows)
    assert ctl.ibr_typical_md([r for r in rows if r.gtype == "thermal"], "wecc") == ""


def _cli_files(tmp_path: Path) -> list[str]:
    (tmp_path / "x.dyn.json").write_text(json.dumps(_dyn()), encoding="utf-8")
    (tmp_path / "x.json").write_text(
        json.dumps({"system": {"generator_array": GENS}}), encoding="utf-8"
    )
    (tmp_path / "lib.json").write_text(json.dumps(_library()), encoding="utf-8")
    return [
        "--dyn", str(tmp_path / "x.dyn.json"), "--planning", str(tmp_path / "x.json"),
        "--library", str(tmp_path / "lib.json"), "--ibr",
        "-o", str(tmp_path / "out.dyn.json"), "--coverage", str(tmp_path / "cov"),
    ]  # fmt: skip


def _out(tmp_path: Path) -> dict:
    return json.loads((tmp_path / "out.dyn.json").read_text(encoding="utf-8"))


def test_cli_default_auto_dsl_and_legacy(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    args = _cli_files(tmp_path)
    # default: cited set, no ibr_dsl file next to the side-car
    assert ctl.main(args) == 0
    assert _rec(_out(tmp_path), "reecb_array", 3)["vdip"] == 0.9
    summary = json.loads(capsys.readouterr().out)
    assert summary["ibr_typical"] == "wecc"
    assert summary["ibr_converter_origin"] == {"typical": 2}
    md = (tmp_path / "cov.md").read_text(encoding="utf-8")
    assert "Units on typical converter parameters (2)" in md
    # x.ibr_dsl.json next to x.dyn.json is picked up
    (tmp_path / "x.ibr_dsl.json").write_text(
        _ibr_doc(_entry(3, "reecb", {"vdip": 0.7})), encoding="utf-8"
    )
    assert ctl.main(args) == 0
    assert _rec(_out(tmp_path), "reecb_array", 3)["vdip"] == 0.7
    assert json.loads(capsys.readouterr().out)["ibr_converter_origin"] == {
        "dsl+typical": 1,
        "typical": 1,
    }
    # legacy set + an explicit file
    (tmp_path / "other.json").write_text(
        _ibr_doc(_entry(4, "reecb", {"vdip": 0.6})), encoding="utf-8"
    )
    extra = ["--ibr-typical", "legacy", "--ibr-dsl", str(tmp_path / "other.json")]
    assert ctl.main([*args, *extra]) == 0
    out = _out(tmp_path)
    assert _rec(out, "reecb_array", 3)["vdip"] == -99.0
    assert _rec(out, "reecb_array", 4)["vdip"] == 0.6
    assert json.loads(capsys.readouterr().out)["ibr_typical"] == "legacy"


# --------------------------------------------------- DGS ElmDsl extraction


def test_ibr_model_key_and_parameters() -> None:
    for name in ("REEC_B", "reecb1", "REECBU1", "WECC REEC_B v2"):
        assert ibr_model_key(name) == "reecb"
    for name in ("REGC_A", "REGCA1", "regcau1"):
        assert ibr_model_key(name) == "regca"
    assert ibr_model_key("REEC_A") is None and ibr_model_key("avr_SEXS") is None
    got, ignored = ibr_parameters(
        "reecb", {"Vdip": 0.9, "Iqhl": 1.0, "iql1": -1.0, "Foo": 3.0, "mbase": 9.0}
    )
    assert got == {"vdip": 0.9, "iqh1": 1.0, "iql1": -1.0}
    assert ignored == ["Foo", "mbase"]
    got, _ = ibr_parameters(
        "regca", {"Vtmax": 1.2, "Qmin": -1.3, "Khv": 0.7, "Accel": 0.6}
    )
    assert got == {"volim": 1.2, "iolim": -1.3, "khv": 0.7, "accel": 0.6}


_DSL_COLS = [
    "ID(a:40)",
    "loc_name(a:40)",
    "fold_id(p)",
    "typ_id(p)",
    "outserv(i)",
    "pelm:SIZEROW(i)",
    "pelm:0(p)",
    "params:SIZEROW(i)",
    "params:0(r)",
    "params:1(r)",
    "params:2(r)",
    "parameterNames:SIZEROW(i)",
    "parameterNames:0(a:255)",
]


def _ibr_case() -> DgsBuilder:
    b = DgsBuilder()
    b.add("ElmTerm", ["ID(a:40)", "loc_name(a:40)", "uknom(r)"], [1, "A", 13.8])
    b.add(
        "TypSym",
        ["ID(a:40)", "loc_name(a:40)", "sgn(r)", "xd(r)", "xds(r)", "tag(r)"],
        [2, "t", 100, 1.0, 0.3, 6.0],
    )
    b.add(
        "ElmSym",
        ["ID(a:40)", "loc_name(a:40)", "typ_id(p)", "ip_ctrl(i)", "pgini(r)"],
        [3, "G", 2, 1, 50],
    )
    b.add(
        "ElmGenstat",
        STAT_COLS,
        [4, "PV1", None, 30, 1.0, 1, 20, 0, "constq", 1.0, None, None, "Fotovoltaica"],
        [5, "PV2", None, 30, 1.0, 1, 10, 0, "constq", 1.0, None, None, "Fotovoltaica"],
    )
    for elem in (3, 4, 5):
        b.connect(elem, 0, 1)
    b.add(
        "ElmComp",
        ["ID(a:40)", "loc_name(a:40)", "typ_id(p)", "pelm:SIZEROW(i)", "pelm:0(p)"],
        [6, "PV1 frame", None, 1, 4],
    )
    b.add(
        "BlkDef",
        ["ID(a:40)", "loc_name(a:40)"],
        [7, "REEC_B"],
        [8, "REGC_A"],
    )
    b.add(
        "ElmDsl",
        _DSL_COLS,
        # PV1 (via its frame): REEC_B partial + REGC_A
        [10, "PV1 reec", 6, 7, 0, 0, None, 3, 0.85, 1.12, 2.5, 3, "Vdip,Vup,Kqv"],
        [11, "PV1 regc", 6, 8, 0, 0, None, 1, 0.4, None, None, 1, "Zerox"],
        # second REEC_B of PV1: reported, first kept
        [12, "PV1 reec2", 6, 7, 0, 0, None, 1, 0.7, None, None, 1, "Vdip"],
        # PV2 direct slot, no known names
        [13, "PV2 reec", None, 7, 0, 1, 5, 1, 1.0, None, None, 1, "Foo"],
        # no parameters exported
        [14, "PV2 regc", None, 8, 0, 1, 5, 0, None, None, None, 0, None],
        # drives the synchronous machine: not a converter
        [15, "G reec", None, 7, 0, 1, 3, 1, 0.9, None, None, 1, "Vdip"],
        # out of service: ignored like any DSL
        [16, "PV2 off", None, 7, 1, 1, 5, 1, 0.9, None, None, 1, "Vdip"],
    )
    return b


def test_build_dynamics_collects_converter_dsl() -> None:
    dgs = parse_dgs_text(_ibr_case().render())
    net = extract_network(dgs)
    _, maps = build_planning(net, WriterOptions())
    dyn = build_dynamics(dgs, net, maps)
    by = {(e["unit"], e["model"]): e for e in dyn.ibr_dsl}
    assert set(by) == {("PV1", "reecb"), ("PV1", "regca")}
    reec = by[("PV1", "reecb")]
    assert reec["params"] == {"vdip": 0.85, "vup": 1.12, "kqv": 2.5}
    assert reec["block"] == "REEC_B" and reec["frame"] == ""
    assert reec["dsl"] == "PV1 reec" and reec["names"] == "parameterNames"
    assert by[("PV1", "regca")]["params"] == {"zerox": 0.4}
    assert "regca_array" not in dyn.sidecar and "reecb_array" not in dyn.sidecar
    reasons = {(u["block"], u["reason"]): u["units"] for u in dyn.unmapped}
    assert reasons[("REEC_B", "second REECB DSL of the unit (first one used)")] == [
        "PV1"
    ]
    assert reasons[("REEC_B", "no REECB parameter name matched")] == ["PV2"]
    assert reasons[("REGC_A", "no parameters exported (ElmDsl params missing)")] == [
        "PV2"
    ]
    assert reasons[("REEC_B", "no converted static generator in its frame")] == ["G"]
    assert not any("PV2 off" in str(u) for u in dyn.unmapped)
    # the controllers step reads the same entries
    doc = json.dumps({"format": IBR_DSL_FORMAT, "ibr_dsl_array": dyn.ibr_dsl})
    loaded = ctl.load_ibr_dsl(doc)
    assert set(loaded[reec["generator"]]) == {"reecb", "regca"}


def test_convert_writes_ibr_dsl_file(tmp_path: Path) -> None:
    from pf2gtopt.pf2gtopt import convert_pf_case  # noqa: PLC0415

    src = tmp_path / "ibr.dgs"
    src.write_text(_ibr_case().render(), encoding="utf-8")
    paths = convert_pf_case(
        {"input": src, "output_dir": tmp_path / "out", "no_diagram": True}
    )
    doc = json.loads(paths["ibr_dsl"].read_text(encoding="utf-8"))
    assert paths["ibr_dsl"].name == "ibr.ibr_dsl.json"
    assert doc["format"] == IBR_DSL_FORMAT and doc["source_file"] == "ibr.dgs"
    assert {e["model"] for e in doc["ibr_dsl_array"]} == {"reecb", "regca"}


def test_library_type_without_converter_device() -> None:
    lib = _library()
    for t in lib["plant_type_array"]:
        if t["name"] == "sen_typ_ibr_pv":
            t["devices"] = [d for d in t["devices"] if d["role"] != "converter"]
    dyn = _dyn()
    rows = ctl.complete(
        dyn, GENS, ctl.load_library(json.dumps(lib)), "l", None, ibr=True
    )
    assert {r.uid: r for r in rows}[3].converter == "none"
    assert _rec(dyn, "reecb_array", 3)["vdip"] == 0.9
