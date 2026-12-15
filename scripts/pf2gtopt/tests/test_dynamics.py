# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Dynamic side-car: machines, standard DSL mapping, unmapped report."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.dyn_schema import SchemaError
from pf2gtopt.dgs_reader import DgsFile, parse_dgs_text
from pf2gtopt.dynamics import (
    STANDARD_MODELS,
    build_dynamics,
    dsl_parameters,
    MachineData,
    apply_machine_data,
    controller_params,
    machine_params,
    read_machine_data,
    map_parameters,
    model_key,
    name_list,
    suspect_ra,
    unmodeled_share,
    UnmodeledShare,
)
from pf2gtopt.gtopt_writer import WriterOptions, build_planning
from pf2gtopt.network import extract_network
from pf2gtopt.tests.dgs_builder import BLK_COLS, DSL_COLS, DgsBuilder, synthetic_case


def _side(dgs: DgsFile, **kw: Any) -> Any:
    net = extract_network(dgs)
    _, maps = build_planning(net, WriterOptions())
    return build_dynamics(dgs, net, maps, **kw)


def test_machines(synthetic_dgs: DgsFile) -> None:
    dyn = _side(
        synthetic_dgs,
        planning_file="p.json",
        network_file="p.net.json",
        source_file="s.dgs",
    )
    side = dyn.sidecar
    assert side["version"] == 2
    assert side["source"] == {
        "format": "PowerFactory DGS",
        "version": "7.0",
        "file": "s.dgs",
    }
    assert side["planning"] == "p.json" and side["network"] == "p.net.json"
    assert side["options"] == {"unmodeled_generator": "constant_power"}
    assert "sync_machine_array" not in side and "exciter_array" not in side
    # G3 (no H) and G4 (no TypSym) are left out, reported
    assert dyn.machines == 2 and dyn.machines_skipped == 2
    g1 = side["genrou_array"][0]
    assert g1["name"] == "G1" and g1["generator"] == 1
    assert g1["mbase"] == 500.0 and g1["h"] == 3.5
    assert g1["td0p"] == pytest.approx(1.0 * 1.8 / 0.3)
    assert g1["td0pp"] == pytest.approx(0.03 * 0.3 / 0.25)
    assert g1["tq0p"] == pytest.approx(0.4 * 1.7 / 0.55)
    assert g1["tq0pp"] == pytest.approx(0.05 * 0.55 / 0.25)
    assert (g1["s10"], g1["s12"]) == (0.1, 0.4)
    assert "xqpp" not in g1 and "model" not in g1
    # schema order: PSS/E CONs first, then the extras
    assert list(g1)[:4] == ["uid", "name", "generator", "td0p"]
    g2 = side["gensal_array"][0]
    assert "xqp" not in g2 and "s10" not in g2
    assert g2["tq0pp"] == pytest.approx(0.06 * 0.6 / 0.2)
    reasons = {u["block"]: u["reason"] for u in dyn.unmapped}
    assert reasons["TypSym (gencls)"] == "incomplete: h not exported"
    assert reasons["ElmSym"] == "no TypSym exported"


def test_controllers(synthetic_dgs: DgsFile) -> None:
    dyn = _side(synthetic_dgs)
    side = dyn.sidecar
    assert dyn.controllers_mapped == {"exciter": 1, "governor": 0, "pss": 1}
    avr = side["sexs_array"][0]
    assert avr["generator"] == 1
    assert avr["ta_tb"] == 0.1 and avr["k"] == 200.0
    prov = {(p["array"], p["uid"]): p for p in side["provenance_array"]}
    assert prov[("sexs_array", 1)]["block"] == "avr_SEXS"
    assert prov[("sexs_array", 1)]["frame"] == "Gen_Frame"
    pss = side["ieeest_array"][0]
    assert pss["ks"] == 10.0
    reasons = {
        (u["block"], u["reason"].split(" (")[0].split(":")[0]) for u in dyn.unmapped
    }
    assert ("my_custom_ctrl", "custom / non-standard DSL model") in reasons
    assert ("avr_SEXS", "out of service") in reasons
    assert ("avr_SEXS", "no converted synchronous machine in its frame") in reasons
    assert ("avr_SEXS", "3 parameter names for 2 values") in reasons
    assert ("avr_SEXS", "no parameters exported") in reasons
    assert ("avr_IEEET1", "missing parameters") in reasons
    gov = next(u for u in dyn.unmapped if u["block"] == "gov_TGOV1")
    assert "limiting parameters" in gov["reason"] and gov["units"] == ["G1"]


def test_limit_order_opt_in(synthetic_dgs: DgsFile) -> None:
    dyn = _side(synthetic_dgs, limit_order="low-up")
    gov = dyn.sidecar["tgov1_array"][0]
    assert gov == {
        "uid": 1,
        "name": gov["name"],
        "generator": 1,
        "r": 0.05,
        "t1": 0.5,
        "vmax": 1.1,
        "vmin": 0.0,
        "t2": 3.0,
        "t3": 10.0,
        "dt": 0.0,
    }


def test_sexs_ta_converted() -> None:
    out, notes = controller_params(
        "sexs", {"ta": 1.0, "tb": 10.0, "k": 1, "te": 0.1, "emin": 0, "emax": 4}
    )
    assert out["ta_tb"] == 0.1 and "ta" not in out and "Ta/Tb" in notes[0]
    with pytest.raises(SchemaError):
        controller_params(
            "sexs", {"ta": 1.0, "tb": 0.0, "k": 1, "te": 0.1, "emin": 0, "emax": 4}
        )
    same, none = controller_params("tgov1", {"r": 0.05})
    assert same == {"r": 0.05} and not none


def test_machine_data_overlay(synthetic_dgs: DgsFile, tmp_path: Path) -> None:
    csv_path = tmp_path / "md.csv"
    csv_path.write_text(
        "name,model,h,xdp,source\nG3,gencls,4.5,,lit A\nGx,,1,,lit B\n",
        encoding="utf-8",
    )
    data = read_machine_data(csv_path)
    assert data.rows["G3"] == {"model": "gencls", "h": 4.5}
    assert data.sources["Gx"] == "lit B"
    dyn = _side(synthetic_dgs, machine_data=data)
    assert dyn.machines == 3 and dyn.fallback_machines == 1
    g3 = next(m for m in dyn.sidecar["gencls_array"] if m["name"] == "G3")
    assert g3["h"] == 4.5
    prov = next(
        p
        for p in dyn.sidecar["provenance_array"]
        if p["array"] == "gencls_array" and p["uid"] == g3["uid"]
    )
    assert prov["fallback_params"] == ["h"] and prov["fallback_source"] == "lit A"
    # override replaces the DGS value; fill keeps it
    params = {"h": 3.0, "xdp": 0.2, "mbase": 100.0}
    md = MachineData(rows={"U": {"h": 5.0, "xd": 1.0}}, sources={"U": "s"})
    model, out, taken, src = apply_machine_data("gencls", params, md, "U")
    assert out["h"] == 3.0 and not taken and src == "s" and model == "gencls"
    md.mode = "override"
    _, out, taken, _ = apply_machine_data("gencls", params, md, "U")
    assert out["h"] == 5.0 and taken == ["h"]  # xd: not a GENCLS parameter
    assert apply_machine_data("gencls", params, None, "U")[2] == []


def test_machine_data_errors(tmp_path: Path) -> None:
    bad = tmp_path / "bad.csv"
    bad.write_text("unit,h\nG,1\n", encoding="utf-8")
    with pytest.raises(ValueError, match="'name' column"):
        read_machine_data(bad)
    bad.write_text("name,hh\nG,1\n", encoding="utf-8")
    with pytest.raises(ValueError, match="unknown columns"):
        read_machine_data(bad)
    with pytest.raises(ValueError, match="fill or override"):
        read_machine_data(bad, mode="replace")


def test_model_key_and_names() -> None:
    assert model_key("avr_IEEET1S") == "ieeet1"
    assert model_key("pss_PSS2A") == "pss2a"
    assert model_key("pcu_HYGOV") == "hygov"
    assert model_key("gov_IEEEG3") == "ieeeg3"
    assert model_key("pcu_IEEEG3") == "ieeeg3"
    assert model_key("PSS 2") is None
    assert model_key("ESST4B") == "esst4b"
    assert name_list(["Tr, Ka", "", "Ta"]) == ["Tr", "Ka", "Ta"]
    assert set(STANDARD_MODELS) >= {
        "ieeet1",
        "sexs",
        "esst1a",
        "esst4b",
        "tgov1",
        "hygov",
        "ieeeg1",
        "ieeeg3",
        "ieeest",
        "pss1a",
        "pss2a",
    }


def test_map_parameters_lookup() -> None:
    spec = STANDARD_MODELS["ieeet1"]
    params = {
        "TR": 0.0,
        "Ka": 50.0,
        "Ta": 0.1,
        "Vrmax": 1,
        "Vrmin": -1,
        "Ke": 1,
        "Te": 0.5,
        "Kf": 0.05,
        "Tf": 1,
        "E1": 3,
        "SE1": 0.1,
        "E2": 4,
        "SE2": 0.3,
    }
    mapped, missing = map_parameters(spec, params)
    assert not missing and mapped is not None
    assert mapped["tr"] == 0.0 and mapped["se2"] == 0.3  # case-insensitive TR
    ambiguous = dict(params, tr=1.0)  # 'TR' and 'tr': ambiguous, not guessed
    mapped, missing = map_parameters(spec, ambiguous)
    assert mapped is None and missing == ["tr"]
    hy = STANDARD_MODELS["hygov"]
    hy_params = {"R": 0.05, "r": 0.3}
    mapped, missing = map_parameters(hy, hy_params)
    assert mapped is None and "tr" in missing and "r_perm" not in missing


#: PSS/E IEEEG3 typical data in CON order (TG TP Uo Uc PMAX PMIN sigma
#: delta TR TW a11 a13 a21 a23): the ideal turbine of the IEEE 1973 report
_IEEEG3_VALUES = [
    0.05,
    0.04,
    0.1,
    -0.1,
    1.0,
    0.0,
    0.05,
    0.3,
    5.0,
    1.0,
    0.5,
    1.0,
    1.5,
    1.0,
]
_IEEEG3_KEYS = "tg tp uo uc pmax pmin sigma delta tr tw a11 a13 a21 a23".split()


def test_ieeeg3_parameters_lookup() -> None:
    spec = STANDARD_MODELS["ieeeg3"]
    assert spec.kind == "governor"
    assert list(spec.required) == _IEEEG3_KEYS
    pf_names = "Tg Tp Uo Uc Pmax Pmin Sigma Delta Tr Tw a11 a13 a21 a23".split()
    mapped, missing = map_parameters(spec, dict(zip(pf_names, _IEEEG3_VALUES)))
    assert not missing and mapped == dict(zip(_IEEEG3_KEYS, _IEEEG3_VALUES))
    # the PSLF / PowerWorld droop names
    pw_names = [*pf_names[:6], "Rperm", "Rtemp", *pf_names[8:]]
    mapped, missing = map_parameters(spec, dict(zip(pw_names, _IEEEG3_VALUES)))
    assert not missing and mapped is not None and mapped["delta"] == 0.3
    # nothing guessed: without the turbine coefficients it is not mapped
    mapped, missing = map_parameters(spec, dict(zip(pf_names[:10], _IEEEG3_VALUES)))
    assert mapped is None and missing == ["a11", "a13", "a21", "a23"]
    out, notes = controller_params("ieeeg3", dict(zip(_IEEEG3_KEYS, _IEEEG3_VALUES)))
    assert out == dict(zip(_IEEEG3_KEYS, _IEEEG3_VALUES)) and not notes


def _ieeeg3_dgs(names: str | None) -> DgsFile:
    """The synthetic case plus a gov_IEEEG3 in the frame of G1."""
    b = synthetic_case()
    b.add("BlkDef", BLK_COLS, [2007, "gov_IEEEG3", None, 0, None, 0, None, 0, None])
    padded: list[object] = [*_IEEEG3_VALUES, *([None] * (20 - len(_IEEEG3_VALUES)))]
    b.add(
        "ElmDsl",
        DSL_COLS,
        [2210, "HGOV G1", 2101, 2007, 0, len(_IEEEG3_VALUES), *padded]
        + ([1, names] if names else [0, None]),
    )
    return parse_dgs_text(b.render())


def test_ieeeg3_dsl_to_sidecar() -> None:
    names = "Tg,Tp,Uo,Uc,Pmax,Pmin,sigma,delta,Tr,Tw,a11,a13,a21,a23"
    dyn = _side(_ieeeg3_dgs(names))
    assert dyn.controllers_mapped["governor"] == 1
    rec = dyn.sidecar["ieeeg3_array"][0]
    assert rec["generator"] == 1 and rec["name"] == "HGOV G1"
    assert list(rec)[3:] == _IEEEG3_KEYS  # PSS/E CON order
    assert [rec[k] for k in _IEEEG3_KEYS] == pytest.approx(_IEEEG3_VALUES)
    prov = {(p["array"], p["uid"]): p for p in dyn.sidecar["provenance_array"]}
    assert prov[("ieeeg3_array", 1)]["block"] == "gov_IEEEG3"
    # values without names (and a BlkDef without sParams): listed, never
    # mapped by position
    bare = _side(_ieeeg3_dgs(None))
    assert not bare.sidecar.get("ieeeg3_array")
    gov = next(u for u in bare.unmapped if u["block"] == "gov_IEEEG3")
    assert gov["reason"] == "0 parameter names for 14 values"


def test_dsl_parameters_paths() -> None:
    b = DgsBuilder()
    b.add(
        "BlkDef",
        ["ID(a:40)", "loc_name(a:40)", "sParams:SIZEROW(i)", "sParams:0(a:80)"],
        [1, "gov_TGOV1", 1, "R,T1"],
    )
    b.add(
        "ElmDsl",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "typ_id(p)",
            "params:SIZEROW(i)",
            "params:0(r)",
            "params:1(r)",
        ],
        [2, "a", 1, 2, 0.05, "x"],
        [3, "b", 99, 1, 1.0, None],
    )
    dgs = parse_dgs_text(b.render())
    params, source = dsl_parameters(dgs, dgs.objects("ElmDsl")[0])
    assert params == {"R": 0.05} and source == "BlkDef sParams"  # 'x' not a number
    params, source = dsl_parameters(dgs, dgs.objects("ElmDsl")[1])
    assert not params and source == "block definition not exported"


def test_machine_params_without_tag() -> None:
    b = DgsBuilder()
    b.add(
        "TypSym",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "sgn(r)",
            "h(r)",
            "xd(r)",
            "xds(r)",
            "tds(r)",
            "xq(r)",
            "xdss(r)",
            "xqss(r)",
        ],
        [1, "t", 100, 4.0, 1.0, 0.0, 1.0, 0.5, 0.2, 0.2],
        [2, "s", 100, 4.0, 1.0, 0.3, 1.0, 0.5, 0.2, 0.25],
    )
    typs = parse_dgs_text(b.render()).objects("TypSym")
    model, params, notes = machine_params(typs[0], 0)
    assert model == "gencls" and params["h"] == 4.0 and params["mbase"] == 100.0
    assert "xdp" not in params and not notes
    model, params, notes = machine_params(typs[1], 1)
    assert model == "gensal" and "x''q = 0.25" in notes[0]


def test_frame_machine_resolution() -> None:
    b = DgsBuilder()
    b.add("ElmTerm", ["ID(a:40)", "loc_name(a:40)", "uknom(r)"], [1, "A", 13.8])
    b.add(
        "TypSym",
        ["ID(a:40)", "loc_name(a:40)", "sgn(r)", "xd(r)", "xds(r)", "tag(r)"],
        [2, "t", 100, 1.0, 0.3, 6.0],
    )
    b.add(
        "ElmSym",
        ["ID(a:40)", "loc_name(a:40)", "typ_id(p)", "ip_ctrl(i)"],
        [3, "Ga", 2, 1],
        [4, "Gb", 2, 0],
    )
    b.connect(3, 0, 1).connect(4, 0, 1)
    b.add(
        "ElmComp",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "typ_id(p)",
            "pelm:SIZEROW(i)",
            "pelm:0(p)",
            "pelm:1(p)",
        ],
        [5, "two machines", None, 2, 3, 4],
    )
    cols = [
        "ID(a:40)",
        "loc_name(a:40)",
        "fold_id(p)",
        "typ_id(p)",
        "pelm:SIZEROW(i)",
        "pelm:0(p)",
        "params:SIZEROW(i)",
        "params:0(r)",
        "parameterNames:SIZEROW(i)",
        "parameterNames:0(a:80)",
    ]
    b.add("BlkDef", ["ID(a:40)", "loc_name(a:40)"], [6, "avr_SEXS"])
    b.add(
        "ElmDsl",
        cols,
        [7, "direct", None, 6, 1, 4, 1, 0.1, 1, "Ta_Tb"],
        [8, "ambiguous", 5, 6, 0, None, 1, 0.1, 1, "Ta_Tb"],
    )
    dgs = parse_dgs_text(b.render())
    dyn = _side(dgs)
    reasons = {
        u["block"] + "/" + str(u["count"]): u["reason"]
        for u in dyn.unmapped
        if not u["block"].startswith("TypSym")
    }
    assert reasons and all(
        r.startswith("missing parameters") or "no converted" in r
        for r in reasons.values()
    )
    units = sorted(
        n for u in dyn.unmapped if u["block"] == "avr_SEXS" for n in u["units"]
    )
    assert units == ["Gb", "two machines"]


def test_restrict_to_generators(synthetic_dgs: DgsFile) -> None:
    from pf2gtopt.dynamics import restrict_to_generators  # noqa: PLC0415

    dyn = _side(synthetic_dgs)
    side = dyn.sidecar
    before = dyn.machines
    assert restrict_to_generators(dyn, {1, 2, 3, 4}) == 0
    gen2 = {r["generator"] for r in side["gensal_array"]}
    n = restrict_to_generators(dyn, {1})
    assert n >= 1 and "gensal_array" not in side
    assert dyn.machines == before - len(gen2)
    entry = next(u for u in side["unmapped_array"] if u["block"] == "GENSAL")
    assert entry["reason"] == "outside the simulated synchronous island"
    assert side["unmapped_array"] is dyn.unmapped
    assert all(p["array"] != "gensal_array" for p in side["provenance_array"])
    assert restrict_to_generators(dyn, set()) >= 1
    assert "genrou_array" not in side and dyn.controllers_mapped["exciter"] == 0


def test_suspect_ra() -> None:
    assert suspect_ra(0.003, 0.25, 100.0, 13.8) is None
    assert suspect_ra(None, 0.25, 100.0, 13.8) is None
    assert suspect_ra(0.0, 0.25, 100.0, 13.8) is None
    # CEN HP PMG MC3: 0.411 at 6.3 kV, 2.6 MVA reads as ohms
    note, ra = suspect_ra(0.411, 0.208, 2.6, 6.3) or ("", None)
    assert ra == pytest.approx(0.411 / (6.3**2 / 2.6), rel=1e-3)
    assert note == (
        "ra = 0.411 p.u. > 0.05 and >= xdpp = 0.208: looks like ohms "
        "(0.02692 p.u. at 6.3 kV, 2.6 MVA)"
    )
    # no rated voltage: flagged, no proposal
    assert suspect_ra(0.411, 0.5, 2.6, None) == (
        "ra = 0.411 p.u. > 0.05: implausible, unit unknown",
        None,
    )
    # small but not below X''d
    note, ra = suspect_ra(0.04, 0.03, 100.0, None) or ("", 1.0)
    assert ra is None and ">= xdpp = 0.03" in note
    # the ohm reading itself implausible: no proposal
    assert suspect_ra(0.3, 0.5, 100.0, 1.0) == (
        "ra = 0.3 p.u. > 0.05: implausible, unit unknown",
        None,
    )


@pytest.mark.parametrize("fix", [False, True])
def test_suspect_ra_flagged_in_build(synthetic_dgs: DgsFile, fix: bool) -> None:
    typ = next(t for t in synthetic_dgs.objects("TypSym") if t.oid == "901")
    typ.attrs["rstr"] = "0.3"
    typ.attrs["ugn"] = "100"  # Zbase = 100^2 / 250 = 40 ohm -> 0.0075 p.u.
    dyn = _side(synthetic_dgs, fix_suspect_units=fix)
    g1 = dyn.sidecar["genrou_array"][0]
    assert g1["ra"] == pytest.approx(0.0075 if fix else 0.3)
    assert len(dyn.suspect_units) == 1
    row = dyn.suspect_units[0]
    assert row["kind"] == "suspect_unit" and row["name"] == "G1"
    assert row["element"] == "generator" and row["uid"] == g1["generator"]
    assert "looks like ohms" in row["detail"]
    assert ("converted" in row["detail"]) == fix
    assert ("value kept" in row["detail"]) == (not fix)
    prov = [
        p
        for p in dyn.sidecar["provenance_array"]
        if p["array"] == "genrou_array" and p["uid"] == g1["uid"]
    ]
    assert prov and row["detail"] in prov[0]["notes"]


def test_unmodeled_share() -> None:
    case = {
        "bus_array": [{"uid": 1, "type": "slack"}, {"uid": 2}, {"uid": 3}],
        "generator_array": [
            {"uid": 1, "bus": 1, "pgen": 50.0},  # slack: infinite bus
            {"uid": 2, "bus": 2, "pgen": 30.0},  # machine
            {"uid": 3, "bus": 3, "pgen": 20.0},  # unmodeled
            {"uid": 4, "bus": 3, "pgen": -5.0},  # absorbing: no MW counted
        ],
    }
    side = {"genrou_array": [{"uid": 1, "generator": 2}]}
    u = unmodeled_share(case, side, "constant_power")
    assert (u.count, u.mw, u.total_mw) == (2, 20.0, 100.0)
    assert u.share == pytest.approx(0.2) and u.warning() == ""
    case["generator_array"][2]["pgen"] = 40.0
    u = unmodeled_share(case, side, "constant_power")
    assert u.share == pytest.approx(40.0 / 120.0)
    assert "constant_current" in u.warning()
    assert unmodeled_share(case, side, "constant_current").warning() == ""
    assert UnmodeledShare().share == 0.0


def test_planning_carries_machine_hs(synthetic_path: Path, tmp_path: Path) -> None:
    """The emitted planning stamps inertia_constant/rated_power on the
    generators — the same H/S the side-car machine records carry (the
    unit's source of truth on the planning side)."""
    from pf2gtopt.pf2gtopt import convert_pf_case  # noqa: PLC0415

    out = tmp_path / "out"
    paths = convert_pf_case(
        {"input": synthetic_path, "output_dir": out, "no_diagram": True}
    )
    planning = json.loads(paths["planning"].read_text(encoding="utf-8"))
    gens = {g["name"]: g for g in planning["system"]["generator_array"]}
    # G1 (genrou, tag 7 -> H 3.5, sgn 250 x ngnum 2 -> 500 MVA) and G2
    # (gensal, tag 6 -> H 3.0, sgn 100 -> 100 MVA) got the stamp; G3 (no
    # H exported) and G4 (no TypSym) did not
    assert gens["G1"]["inertia_constant"] == pytest.approx(3.5)
    assert gens["G1"]["rated_power"] == pytest.approx(500.0)
    assert gens["G2"]["inertia_constant"] == pytest.approx(3.0)
    assert gens["G2"]["rated_power"] == pytest.approx(100.0)
    assert "inertia_constant" not in gens["G3"]
    assert "inertia_constant" not in gens["G4"]
    # the side car agrees (same effective values)
    side = json.loads(paths["dynamics"].read_text(encoding="utf-8"))
    g1 = side["genrou_array"][0]
    assert gens["G1"]["inertia_constant"] == pytest.approx(g1["h"])
    assert gens["G1"]["rated_power"] == pytest.approx(g1["mbase"])


def test_planning_machine_hs_uses_machine_data(
    synthetic_path: Path, tmp_path: Path
) -> None:
    """A machine-data overlay (Infotécnica H fill) also lands on the
    planning generators."""
    from pf2gtopt.pf2gtopt import convert_pf_case  # noqa: PLC0415

    out = tmp_path / "out"
    h_csv = tmp_path / "h.csv"
    h_csv.write_text("name,h,source\nG3,4.2,typical: test\n", encoding="utf-8")
    paths = convert_pf_case(
        {
            "input": synthetic_path,
            "output_dir": out,
            "no_diagram": True,
            "machine_data": h_csv,
        }
    )
    planning = json.loads(paths["planning"].read_text(encoding="utf-8"))
    gens = {g["name"]: g for g in planning["system"]["generator_array"]}
    # G3's H came from the machine data; its S from the TypSym (sgn 50)
    assert gens["G3"]["inertia_constant"] == pytest.approx(4.2)
    assert gens["G3"]["rated_power"] == pytest.approx(50.0)
