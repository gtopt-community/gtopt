# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operating points of every block, and the pandapower AC loop."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from infotec2gtopt import _oppoint as op
from infotec2gtopt._network import build_network
from infotec2gtopt._writer import (
    mapping_rows,
    match_names,
    to_planning,
    write_all,
    write_mapping,
)
from infotec2gtopt.tests.synthetic import raw_fixture, write_case


@pytest.fixture(name="setup")
def _setup(tmp_path: Path) -> tuple[Path, Path]:
    net = build_network(raw_fixture())
    net_dir = tmp_path / "net"
    write_all(net, net_dir)
    planning = to_planning(net)
    rows = mapping_rows(net)
    match_names(
        rows,
        [b["name"] for b in planning["system"]["bus_array"]],
        ["PLANTA U1", "CENTRO U1"],
    )
    write_mapping(net_dir / "mapping.csv", rows)
    case = write_case(planning, tmp_path / "case")
    return net_dir, case


def test_helpers() -> None:
    assert op.class_value(((345, 1.02), (154, 1.01), (0, 1.0)), 220, 9) == 1.01
    assert op.class_value(((345, 1.02),), 13.8, 0.99) == 0.99
    assert op.q_from_pf(100.0, 1.0) == pytest.approx(0.0)
    assert op.q_from_pf(100.0, 0.8) == pytest.approx(75.0)
    assert op.q_from_pf(100.0, -0.8) == pytest.approx(-75.0)
    m = op.build_mapping(
        [
            {"kind": "unit", "uid": "1", "match_name": "G", "pmax": "30", "share": ""},
            {"kind": "unit", "uid": "2", "match_name": "G", "pmax": "10", "share": ""},
            {"kind": "bus", "uid": "5", "match_name": "B", "share": "3"},
            {"kind": "bus", "uid": "6", "match_name": "B", "share": "1"},
            {"kind": "bus", "uid": "7", "match_name": "", "share": ""},
            {"kind": "other", "uid": "8", "match_name": "Z"},
        ]
    )
    assert m.gen == {"G": [(1, 0.75), (2, 0.25)]}
    assert m.bus == {"B": [(5, 0.75), (6, 0.25)]}


def test_build_every_block(setup: tuple[Path, Path], tmp_path: Path) -> None:
    net_dir, case = setup
    out = tmp_path / "op"
    rep = op.build(
        net_dir,
        case,
        case.parent / "output",
        out,
        op.OpOptions(start_date=date(2009, 11, 14), load_pf=0.95, slack="PLANTA"),
    )
    units = pd.read_parquet(out / "units.parquet")
    inj = pd.read_parquet(out / "injections.parquet")
    blocks = pd.read_parquet(out / "blocks.parquet")
    # 2 scenarios x 4 blocks, nothing collapsed to one point
    assert len(blocks) == 8 and set(blocks.block) == {1, 2, 3, 4}
    assert set(units.unit) == {1, 2}
    assert units.slack[units.unit == 1].all() and rep["slack_unit"] == "PLANTA U1"
    assert units.vset.eq(1.0).all() and units.pv.all()
    assert rep["unmatched_generators"] == {"CANDIDATO": 3.0}
    assert rep["unmatched_demand_buses"] == {"NOWHERE": 1.0}
    assert rep["unplaced_mw_max"] == pytest.approx(1.0)
    # CENTRO 66 load: 60 + 10 b, Q at pf 0.95
    c66 = inj[(inj.bus == 3) & (inj.scenario == 1)].sort_values("block")
    assert c66.p_load.tolist() == [70.0, 80.0, 90.0, 100.0]
    assert np.allclose(c66.q_load, c66.p_load * np.tan(np.arccos(0.95)))
    sur220 = inj[inj.bus == 4]
    assert sur220.p_unmatched.eq(3.0).all()  # CANDIDATO placed at its bus
    # balance per block: gen + unmatched - load = gtopt losses + unplaced
    # (the 1 MW of the unmapped NOWHERE load is reported, not placed)
    tot = inj.groupby(["scenario", "block"]).p.sum()
    assert np.allclose(tot.to_numpy(), 2.0)
    assert blocks.dc_loss.eq(2.0).all()
    # stage 1 starts 2009-11-14: the 3-winding transformer (15-11-2009) is open
    st = json.loads((out / "stages.json").read_text(encoding="utf-8"))
    assert st["files"] == {"1": "network_stage_1.json", "2": "network_stage_2.json"}
    assert st["dates"]["2"] == "2009-11-16"
    s1 = json.loads((out / "network_stage_1.json").read_text(encoding="utf-8"))
    off = [ln["name"] for ln in s1["system"]["line_array"] if ln.get("active") == 0]
    assert off and all("SUR 220/66/13.2" in n for n in off)
    assert rep["stages"]["distinct"] == 2
    assert rep["candidates_built"] == {"2": ["Generator:CANDIDATO"]}


def test_build_filters_and_defaults(setup: tuple[Path, Path], tmp_path: Path) -> None:
    net_dir, case = setup
    out = tmp_path / "op"
    rep = op.build(
        net_dir,
        case,
        case.parent / "output",
        out,
        op.OpOptions(blocks=[2], load_pf_by_class=((0, 1.0),)),
    )
    inj = pd.read_parquet(out / "injections.parquet")
    assert set(inj.block) == {2} and inj.q_load.eq(0).all()
    assert rep["stages"]["distinct"] == 1  # no start date: all in service
    assert rep["slack_unit"] == "PLANTA U1"  # largest committed
    assert op.stage_dates(op.GtoptCase.load(case), None) == {1: None, 2: None}


def test_build_without_dispatch(setup: tuple[Path, Path], tmp_path: Path) -> None:
    net_dir, case = setup
    res = tmp_path / "empty"
    (res / "Generator").mkdir(parents=True)
    (res / "Generator" / "generation_sol.csv").write_text(
        "scenario,stage,block,uid,value\n1,1,1,1,0.0\n"
    )
    (res / "Demand").mkdir()
    (res / "Demand" / "load_sol.csv").write_text("scenario,stage,block,uid,value\n")
    rep = op.build(net_dir, case, res, tmp_path / "op", op.OpOptions(slack="nobody"))
    assert rep["rows"] == {"units": 0, "injections": 0}
    assert rep["slack_unit"] is None


def test_build_without_solution_streams_is_an_error(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    """A wrong results dir used to give an all-zero dispatch (#887)."""
    net_dir, case = setup
    res = tmp_path / "wrong"
    res.mkdir()
    with pytest.raises(FileNotFoundError, match=r"Generator/generation_sol"):
        op.build(net_dir, case, res, tmp_path / "op", op.OpOptions())
    (res / "Generator").mkdir()
    (res / "Generator" / "generation_sol.csv").write_text(
        "scenario,stage,block,uid,value\n"
    )
    with pytest.raises(FileNotFoundError, match=r"Demand/load_sol"):
        op.build(net_dir, case, res, tmp_path / "op", op.OpOptions())


def test_acflow_every_block(setup: tuple[Path, Path], tmp_path: Path) -> None:
    pytest.importorskip("pandapower")
    from infotec2gtopt import _acflow as ac  # noqa: PLC0415

    net_dir, case = setup
    out = tmp_path / "op"
    op.build(net_dir, case, case.parent / "output", out, op.OpOptions())
    summ = ac.run(out, net_dir, ac.AcOptions(export_dir=tmp_path / "pp"))
    res = pd.read_parquet(out / "ac_blocks.parquet")
    assert summ["blocks"] == 8 and summ["converged"] == 8
    assert res.iterations.gt(0).all()
    assert (res.vmin > 0.9).all() and (res.vmax < 1.1).all()
    # the AC-vs-DC loss gap is shared by the committed units
    red = pd.read_parquet(out / "ac_redispatch.parquet")
    assert set(red.unit) == {1, 2}
    assert np.allclose(res.redistributed_mw, res.ac_loss - res.dc_loss, atol=1e-3)
    assert len(list((tmp_path / "pp").glob("pp_s*_b*.json"))) == 8
    assert summ["worst_vmin"] and "time_per_block_s" in summ
    summ2 = ac.run(
        out,
        net_dir,
        ac.AcOptions(
            slack_weights="pmax", enforce_q_lims=False, blocks=[1], tap_mode="oltc"
        ),
    )
    assert summ2["blocks"] == 2 and summ2["converged"] == 2
    red2 = pd.read_parquet(out / "ac_redispatch.parquet")
    assert set(red2.unit) == {1, 2}
    assert ac.summarize(pd.DataFrame())["blocks"] == 0
    ac.run(out, net_dir, ac.AcOptions(virtual_svc=2, svc_mode="band", blocks=[1]))
    res3 = pd.read_parquet(out / "ac_blocks.parquet")
    assert {"band_svc_inj_mvar", "band_svc_abs_mvar", "band_svc_units"} <= set(res3)
    svc = pd.read_parquet(out / "ac_virtual_svc.parquet")
    assert "kind" in svc and set(svc.kind) <= {"band"}
    assert (out / "ac_low_buses.parquet").exists()
    names = pd.read_parquet(out / "ac_low_buses.parquet")
    del names
    ac.run(
        out,
        net_dir,
        ac.AcOptions(
            svc_mode="targets",
            svc_targets=(("NORTE 220", 1.0),),
            open_lines=("nonexistent line",),
            blocks=[1],
        ),
    )
    svc2 = pd.read_parquet(out / "ac_virtual_svc.parquet")
    assert set(svc2.kind) <= {"target"}


def test_acflow_nonconvergence(setup: tuple[Path, Path], tmp_path: Path) -> None:
    pytest.importorskip("pandapower")
    from infotec2gtopt import _acflow as ac  # noqa: PLC0415

    net_dir, case = setup
    out = tmp_path / "op"
    op.build(net_dir, case, case.parent / "output", out, op.OpOptions())
    inj = pd.read_parquet(out / "injections.parquet")
    inj.loc[inj.bus == 3, "p_load"] = 1e5  # impossible load
    inj.to_parquet(out / "injections.parquet", index=False)
    summ = ac.run(out, net_dir, ac.AcOptions(max_iteration=5))
    assert summ["not_converged"] == 8 and summ["converged"] == 0
    assert len(summ["not_converged_blocks"]) == 8


def test_pandapower_from_plain_gtopt_json() -> None:
    pytest.importorskip("pandapower")
    from infotec2gtopt._acflow import to_pandapower  # noqa: PLC0415

    planning = to_planning(build_network(raw_fixture()))
    planning["system"]["line_array"][0]["active"] = 0
    planning["system"]["generator_array"][0].pop("qmin")
    pn = to_pandapower(planning)  # no sidecar: shunt_q as fixed shunts
    assert len(pn.net.shunt) >= 3 and pn.ext_grid is not None
    assert not pn.net.line.in_service.iloc[0]
    pn = to_pandapower(
        {"system": {"bus_array": [], "line_array": [], "generator_array": []}}
    )
    assert pn.ext_grid is None


def test_internal_bus_injections_follow_their_units(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    net_dir, case = setup
    c = json.loads(case.read_text(encoding="utf-8"))
    c["system"]["bus_array"].append({"uid": 98, "name": "CentroX066"})
    for g in c["system"]["generator_array"]:
        if g["uid"] == 2:
            g["bus"] = 98  # a case bus with no Infotécnica name
    c["system"]["demand_array"][2]["bus"] = "CentroX066"
    case.write_text(json.dumps(c), encoding="utf-8")
    out = tmp_path / "op"
    rep = op.build(net_dir, case, case.parent / "output", out, op.OpOptions())
    assert rep["relocated_buses"] == {"CentroX066": [3]}
    assert not rep["dc_coupled_buses"]
    assert not rep["unmatched_demand_buses"] and rep["unplaced_mw_max"] == 0.0
    inj = pd.read_parquet(out / "injections.parquet")
    c66 = inj[(inj.bus == 3) & (inj.scenario == 1)].sort_values("block")
    assert c66.p_load.tolist() == [71.0, 81.0, 91.0, 101.0]


def test_plp_configuration_variants_by_plant_key(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    net_dir, case = setup
    c = json.loads(case.read_text(encoding="utf-8"))
    for g in c["system"]["generator_array"]:
        if g["uid"] == 2:
            g["name"] = "CENTRO U1-TG+TV_GNL_C"  # a PLP fuel variant
    case.write_text(json.dumps(c), encoding="utf-8")
    out = tmp_path / "op"
    rep = op.build(net_dir, case, case.parent / "output", out, op.OpOptions())
    assert rep["matched_by_plant_key"] == 1
    assert "CENTRO U1-TG+TV_GNL_C" not in rep["unmatched_generators"]
    assert set(pd.read_parquet(out / "units.parquet").unit) == {1, 2}


def test_dc_coupled_internal_bus_is_dropped(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    net_dir, case = setup
    c = json.loads(case.read_text(encoding="utf-8"))
    c["system"]["demand_array"][2]["bus"] = "SEALED"
    c["system"]["bus_array"].append({"uid": 97, "name": "SEALED"})
    for g in c["system"]["generator_array"]:
        if g["uid"] == 99:
            g["bus"] = 97  # PV charging a DC-coupled battery
    case.write_text(json.dumps(c), encoding="utf-8")
    load = case.parent / "output" / "Demand" / "load_sol.csv"
    text = load.read_text(encoding="utf-8")
    load.write_text(text.replace(",3,1.0\n", ",3,3.0\n"), encoding="utf-8")
    rep = op.build(
        net_dir, case, case.parent / "output", tmp_path / "op", op.OpOptions()
    )
    assert rep["dc_coupled_buses"] == {"SEALED": 3.0}  # PV charging 3 MW
    assert "CANDIDATO" not in rep["unmatched_generators"]
    assert not rep["unmatched_demand_buses"]


def test_implausible_matches_are_rejected() -> None:
    units = {
        1: {"pmax": 10.0, "type": "solar"},
        2: {"pmax": 400.0, "type": "thermal"},
        3: {"pmax": 50.0},
    }
    big = np.array([[300.0]])
    assert op._implausible_match({}, big, [(1, 1.0)], units) == "pmax"
    assert (
        op._implausible_match({"type": "thermal"}, np.array([[5.0]]), [(1, 1.0)], units)
        == "technology"
    )
    assert op._implausible_match({"type": "thermal"}, big, [(2, 1.0)], units) is None
    assert (
        op._implausible_match({"type": "wind"}, np.array([[5.0]]), [(3, 1.0)], units)
        is None
    )
    assert op._implausible_match({}, big, [], units) is None
    slack = op._slack(
        {1: {"pmax": 900.0, "type": "wind", "name": "W"},
         2: {"pmax": 100.0, "type": "hydro", "name": "H"}},
        None,
        {1: np.ones(1), 2: np.ones(1)},
    )  # fmt: skip
    assert slack == 2


def test_rejected_match_is_placed_at_its_bus(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    net_dir, case = setup
    c = json.loads(case.read_text(encoding="utf-8"))
    for g in c["system"]["generator_array"]:
        if g["uid"] == 2:
            g["type"] = "solar"  # CENTRO U1 is hydro
    case.write_text(json.dumps(c), encoding="utf-8")
    rep = op.build(
        net_dir, case, case.parent / "output", tmp_path / "op", op.OpOptions()
    )
    assert rep["matches_rejected"] == {"technology": 1}
    assert rep["unmatched_generators"]["CENTRO U1"] == 40.0


def test_case_bus_voltage_from_name() -> None:
    assert op._kv_of_name("Polpaico220") == 220.0
    assert op._kv_of_name("Ohiggins220_BP1") == 220.0
    assert op._kv_of_name("Arica066") == 66.0
    assert op._kv_of_name("BAT_X_int_bus") is None
    assert op._kv_of_name("220") is None


def test_fuzzy_bus_and_main_island() -> None:
    buses = [
        (1, "TAP OESTE 220", 220.0),
        (2, "TAP OFF OESTE 220", 220.0),
        (3, "OESTE 66", 66.0),
        (4, "LOS ALMENDROS 110", 110.0),
        (5, "CENTRAL ALMENDROS 110", 110.0),
        (6, "ALMENDROS 220/110 *", 220.0),
    ]
    assert op.fuzzy_bus("TO_Oeste220", buses, 0.9) == ([(1, 0.5), (2, 0.5)], 1.0)
    assert op.fuzzy_bus("Almendros110", buses, 0.9) == ([(5, 1.0)], 1.0)
    assert op.fuzzy_bus("Almendros110", buses[3:4], 0.9) == ([(4, 1.0)], 0.92)
    assert op.fuzzy_bus("Norte220", buses, 0.9) == ([], 0.0)
    assert op.fuzzy_bus("NOWHERE", buses, 0.9) == ([], 0.0)
    planning = {
        "system": {
            "bus_array": [{"uid": i} for i in (1, 2, 3)],
            "line_array": [{"bus_a": 1, "bus_b": 2}],
        }
    }
    assert op.main_island(planning) == {1, 2}
    assert op.main_island({"system": {"bus_array": [], "line_array": []}}) == set()


def test_unmapped_buses_placed(setup: tuple[Path, Path], tmp_path: Path) -> None:
    """A PLP-style name (fuzzy), a bus behind a case line, a dropped bus."""
    net_dir, case = setup
    data = json.loads(case.read_text(encoding="utf-8"))
    sys_ = data["system"]
    sys_["bus_array"] += [
        {"uid": 101, "name": "TO_Sur220"},
        {"uid": 102, "name": "Aux13"},
        {"uid": 103, "name": "Ficticia220"},
    ]
    sys_["demand_array"] += [
        {"uid": 11, "name": "d_fuzzy", "bus": "TO_Sur220"},
        {"uid": 12, "name": "d_aux", "bus": 102},
        {"uid": 13, "name": "d_drop", "bus": "Ficticia220"},
    ]
    sys_["line_array"].append(
        {"uid": 999, "name": "aux", "bus_a": "Aux13", "bus_b": "CENTRO 66"}
    )
    case.write_text(json.dumps(data), encoding="utf-8")
    load = case.parent / "output" / "Demand" / "load_sol.csv"
    extra = [
        f"{s},{1 if b <= 2 else 2},{b},{uid},{v}"
        for s in (1, 2)
        for b in (1, 2, 3, 4)
        for uid, v in ((11, 5.0), (12, 7.0), (13, 9.0))
    ]
    load.write_text(load.read_text() + "\n".join(extra) + "\n")
    out = tmp_path / "op"
    rep = op.build(
        net_dir,
        case,
        case.parent / "output",
        out,
        op.OpOptions(drop_buses=frozenset({"Ficticia220"})),
    )
    assert rep["fuzzy_buses"] == {"TO_Sur220": {"score": 1.0, "buses": ["SUR 220"]}}
    assert rep["via_line_buses"] == {"Aux13": "CENTRO 66"}
    assert "Ficticia220" not in rep["unmatched_demand_buses"]
    inj = pd.read_parquet(out / "injections.parquet")
    s1b1 = inj[(inj.scenario == 1) & (inj.block == 1)].set_index("bus")
    assert s1b1.p_load[4] == pytest.approx(5.0)  # SUR 220
    assert s1b1.p_load[3] == pytest.approx(70.0 + 7.0)  # CENTRO 66
    off = op.build(
        net_dir,
        case,
        case.parent / "output",
        tmp_path / "op2",
        op.OpOptions(fuzzy_min_score=0.0),
    )
    assert not off["fuzzy_buses"] and "TO_Sur220" in off["unmatched_demand_buses"]


def test_open_weak_loops() -> None:
    """A tiny transformer in parallel with a big one is opened; a tiny
    radial one is not (its side would be cut off)."""
    pp = pytest.importorskip("pandapower")
    from infotec2gtopt._acflow import open_weak_loops  # noqa: PLC0415

    net = pp.create_empty_network()
    a = pp.create_bus(net, 110.0)
    b = pp.create_bus(net, 23.0)
    c = pp.create_bus(net, 23.0)
    pp.create_ext_grid(net, a)
    kw = {"vn_hv_kv": 110.0, "vn_lv_kv": 23.0, "vkr_percent": 0.01, "pfe_kw": 0.0,
          "i0_percent": 0.0}  # fmt: skip
    pp.create_transformer_from_parameters(
        net, a, b, sn_mva=100.0, vk_percent=10.0, name="BIG", **kw
    )
    pp.create_transformer_from_parameters(
        net, a, b, sn_mva=1.0, vk_percent=0.1, name="TINY LOOP", **kw
    )
    pp.create_transformer_from_parameters(
        net, a, c, sn_mva=1.0, vk_percent=10.0, name="TINY RADIAL", **kw
    )
    pp.create_load(net, b, p_mw=50.0)
    pp.create_load(net, c, p_mw=10.0)
    assert open_weak_loops(net, 200.0) == ["TINY LOOP"]
    assert net.trafo.in_service.tolist() == [True, False, True]
    assert not open_weak_loops(net, 1e9)


def test_acflow_without_loop_opening(setup: tuple[Path, Path], tmp_path: Path) -> None:
    pytest.importorskip("pandapower")
    from infotec2gtopt import _acflow as ac  # noqa: PLC0415

    net_dir, case = setup
    out = tmp_path / "op"
    op.build(net_dir, case, case.parent / "output", out, op.OpOptions())
    inj = pd.read_parquet(out / "injections.parquet")
    inj.loc[inj.bus == 3, "p_load"] = 1e5
    inj.to_parquet(out / "injections.parquet", index=False)
    summ = ac.run(out, net_dir, ac.AcOptions(max_iteration=3, open_weak_loops=0.0))
    assert summ["converged"] == 0 and summ["blocks_with_opened_loops"] == 0


def test_oltc_taps_reach_pandapower() -> None:
    pytest.importorskip("pandapower")
    from infotec2gtopt._acflow import AcOptions, to_pandapower  # noqa: PLC0415
    from infotec2gtopt._writer import extras  # noqa: PLC0415

    net = build_network(raw_fixture())
    pn = to_pandapower(to_planning(net), extras(net), opts=AcOptions(tap_mode="oltc"))
    tapped = pn.net.trafo[pn.net.trafo.tap_pos.notna()]
    assert len(tapped) >= 1
    assert (tapped.tap_changer_type == "Ratio").all()  # else pandapower ignores it
    assert (tapped.tap_step_percent > 0).all()


def test_relocate_radial() -> None:
    """A 2 MW load behind a 0.05 MVA transformer and a 30 MW unit behind
    a 5 MVA one move to the HV side; a well-rated radial bus stays."""
    sys_ = {
        "bus_array": [{"uid": i, "name": f"B{i}"} for i in (1, 2, 3, 4, 5)],
        "line_array": [
            {"bus_a": 1, "bus_b": 2, "tmax_ab": 500},
            {"bus_a": 2, "bus_b": 3, "tmax_ab": 0.05},
            {"bus_a": 2, "bus_b": 4, "tmax_ab": 5},
            {"bus_a": 1, "bus_b": 5, "tmax_ab": 100},
            {"bus_a": 1, "bus_b": 9, "tmax_ab": 1, "active": 0},
        ],
    }
    units = {7: {"bus": 4}, 8: {"bus": 5}}
    unit_p = {7: np.array([[30.0]]), 8: np.array([[50.0]])}
    load = {3: np.array([[2.0]]), 2: np.array([[1.0]])}
    moved = op._relocate_radial(sys_, units, unit_p, (load,), 1.5)
    assert moved == {"B3": "B2", "B4": "B2"}
    assert units == {7: {"bus": 2}, 8: {"bus": 5}}
    assert load[2][0, 0] == pytest.approx(3.0) and 3 not in load


def test_voltage_control_clusters() -> None:
    pytest.importorskip("pandapower")
    from infotec2gtopt._acflow import to_pandapower  # noqa: PLC0415

    planning = {
        "system": {
            "bus_array": [{"uid": i, "voltage": 220.0} for i in (1, 2, 3)],
            "line_array": [
                {"uid": 1, "bus_a": 1, "bus_b": 2, "resistance": 0.01,
                 "reactance": 0.04},
                {"uid": 2, "bus_a": 2, "bus_b": 3, "resistance": 5.0,
                 "reactance": 40.0},
            ],
            "generator_array": [],
        }
    }  # fmt: skip
    pn = to_pandapower(planning)
    c = pn.vcluster
    assert c[pn.bus[1]] == c[pn.bus[2]] != c[pn.bus[3]]


def test_ac_fields_for_the_case(setup: tuple[Path, Path], tmp_path: Path) -> None:
    net_dir, case = setup
    data = json.loads(case.read_text(encoding="utf-8"))
    for d in data["system"]["demand_array"]:
        d["lmax"] = 100.0
    case.write_text(json.dumps(data), encoding="utf-8")
    out = tmp_path / "op"
    rep = op.build(
        net_dir,
        case,
        case.parent / "output",
        out,
        op.OpOptions(
            ac_fields=True, load_pf=0.8, vset_by_class=((200, 1.03), (0, 1.0))
        ),
    )
    assert rep["ac_fields"] == {"generators": 2, "demands": 2}
    f = json.loads((out / "ac_fields" / "fields.json").read_text(encoding="utf-8"))
    assert set(f["demand_qload"]) == {"1", "2"}  # NOWHERE is not placed
    assert set(f["generator_vset"].values()) == {1.0}  # units at 13.8 / 66 kV
    q = pd.read_parquet(out / "ac_fields" / "Demand" / "qload.parquet")
    assert list(q.columns) == ["stage", "block", "uid", "value"]
    assert len(q) == 8 and np.allclose(q.value, 75.0)  # 100 MW at pf 0.8
    vs = op.vset_by_cluster(
        {
            "system": {
                "bus_array": [
                    {"uid": 1, "voltage": 220.0},
                    {"uid": 2, "voltage": 220.0},
                    {"uid": 3, "voltage": 66.0},
                ],
                "line_array": [
                    {"bus_a": 1, "bus_b": 2, "resistance": 0.0, "reactance": 0.01},
                    {"bus_a": 2, "bus_b": 3, "type": "transformer"},
                    {"bus_a": 1, "bus_b": 3, "active": 0},
                ],
            }
        },
        op.OpOptions(vset_by_class=((200, 1.03), (0, 1.0))),
    )
    assert vs == {1: 1.03, 2: 1.03, 3: 1.0}


def test_relocate_off_station_service_bus() -> None:
    """A 100 MW plant on a bus fed by two 0.4 MVA transformers moves to
    the bus behind them."""
    sys_ = {
        "bus_array": [{"uid": i, "name": f"B{i}"} for i in (1, 2, 3)],
        "line_array": [
            {"bus_a": 1, "bus_b": 2, "tmax_ab": 0.4},
            {"bus_a": 1, "bus_b": 2, "tmax_ab": 0.4},
            {"bus_a": 1, "bus_b": 3, "tmax_ab": 500.0},
        ],
    }
    units = {1: {"bus": 2}}
    moved = op._relocate_radial(sys_, units, {1: np.array([[100.0]])}, (), 1.5)
    assert moved == {"B2": "B1"} and units[1]["bus"] == 1


def test_relocate_no_ping_pong() -> None:
    """Two buses tied only to each other: one move, never back."""
    sys_ = {
        "bus_array": [{"uid": i, "name": f"B{i}"} for i in (1, 2)],
        "line_array": [{"bus_a": 1, "bus_b": 2, "tmax_ab": 0.4}],
    }
    units = {1: {"bus": 2}}
    moved = op._relocate_radial(sys_, units, {1: np.array([[100.0]])}, (), 1.5)
    assert moved == {"B2": "B1"} and units[1]["bus"] == 1


def test_bridges_skip_parallel_circuits() -> None:
    adj: dict[int, list[tuple[int, int]]] = {
        1: [(2, 0), (2, 1)],
        2: [(1, 0), (1, 1), (3, 2)],
        3: [(2, 2)],
    }
    got = op._bridges([1, 2, 3], adj)
    assert got == [(2, 3, 2, [3])]


def test_relocate_pocket_behind_a_small_bridge() -> None:
    """Plant (bus 4) behind two unit transformers (4-3) and a 75 kVA
    bridge (3-2) to the grid (2-1): it moves to bus 2; a well-rated
    pocket (bus 5) stays."""
    sys_ = {
        "bus_array": [{"uid": i, "name": f"B{i}"} for i in range(1, 6)],
        "line_array": [
            {"bus_a": 1, "bus_b": 2, "tmax_ab": 500.0, "name": "L12"},
            {"bus_a": 2, "bus_b": 3, "tmax_ab": 0.075, "name": "SSAA"},
            {"bus_a": 3, "bus_b": 4, "tmax_ab": 2.0, "name": "G1"},
            {"bus_a": 3, "bus_b": 4, "tmax_ab": 2.0, "name": "G2"},
            {"bus_a": 1, "bus_b": 5, "tmax_ab": 50.0, "name": "L15"},
        ],
    }
    units = {1: {"bus": 4}, 2: {"bus": 5}}
    unit_p = {1: np.array([[3.0]]), 2: np.array([[20.0]])}
    load: dict[int, np.ndarray] = {3: np.array([[0.5]])}
    moved = op._relocate_pockets(sys_, units, unit_p, load, {}, 1.5)
    assert [(m["bridge"], m["from"], m["to"], m["buses"]) for m in moved] == [
        ("SSAA", "B3", "B2", 2)
    ]
    assert moved[0]["gen_mw_max"] == 3.0 and moved[0]["load_mw_max"] == 0.5
    assert moved[0]["net_mw_peak"] == 2.5
    assert units[1]["bus"] == 2 and units[2]["bus"] == 5
    assert set(load) == {2}


def test_relocate_pockets_option(setup: tuple[Path, Path], tmp_path: Path) -> None:
    """Pocket relocation reports a row list; switched off it is absent."""
    net_dir, case = setup
    on = op.build(net_dir, case, case.parent / "output", tmp_path / "a", op.OpOptions())
    off = op.build(
        net_dir,
        case,
        case.parent / "output",
        tmp_path / "b",
        op.OpOptions(relocate_pockets=False),
    )
    assert isinstance(on["relocated_pockets"], list)
    assert "relocated_pockets" not in off
    none = op.build(
        net_dir,
        case,
        case.parent / "output",
        tmp_path / "c",
        op.OpOptions(radial_factor=0.0),
    )
    assert "relocated_radial" not in none and "relocated_pockets" not in none


def test_islanded_unit_goes_to_its_case_bus(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    """A matched unit on a bus outside the main island never reaches the AC
    flow: its energy is placed at its case bus in the main island."""
    net_dir, case = setup
    net = json.loads((net_dir / "network.json").read_text(encoding="utf-8"))
    sys_ = net["system"]
    bus_of = {int(b["uid"]): b["name"] for b in sys_["bus_array"]}
    planta = {u for u, n in bus_of.items() if n.startswith("PLANTA")}
    assert planta
    sys_["line_array"] = [
        ln
        for ln in sys_["line_array"]
        if int(ln["bus_a"]) not in planta and int(ln["bus_b"]) not in planta
    ]  # PLANTA becomes an island
    (net_dir / "network.json").write_text(json.dumps(net), encoding="utf-8")
    out = tmp_path / "op"
    rep = op.build(net_dir, case, case.parent / "output", out, op.OpOptions())
    assert "PLANTA U1" in rep["islanded_matches"]
    # only the fixture's NOWHERE demand (1 MW) stays unplaced
    assert rep["unmatched_demand_buses"] == {"NOWHERE": 1.0}
    assert rep["unplaced_mw_max"] == 1.0
    assert rep["via_line_buses"]["PLANTA 13.8"] == "NORTE 220"  # two hops
    units = pd.read_parquet(out / "units.parquet")
    assert not set(units.bus) & planta
    inj = pd.read_parquet(out / "injections.parquet")
    assert not set(inj.bus) & planta


def test_demand_split_by_measured_withdrawals(
    setup: tuple[Path, Path], tmp_path: Path
) -> None:
    """A case bus's demand is spread over the measured buses nearest to its
    mapped bus, by the measured MW of each block; blocks without a
    measurement keep the mapped placement."""
    net_dir, case = setup
    w = tmp_path / "weights.csv"
    pd.DataFrame(
        {
            "bus": ["CENTRO 66", "CENTRO 220", "CENTRO 66", "CENTRO 220"]
            + ["SUR 13.2", "NO SUCH BUS"],
            "block": [1, 1, 2, 2, 1, 1],
            "mw": [1.0, 3.0, -2.0, -2.0, 5.0, 9.0],  # sign ignored
        }
    ).to_csv(w, index=False)
    out = tmp_path / "op"
    rep = op.build(
        net_dir,
        case,
        case.parent / "output",
        out,
        op.OpOptions(demand_weights=w),
    )
    split = rep["demand_split"]
    assert split["CENTRO 66"] == {
        "buses": 2,
        "blocks_measured": 2,
        "max_distance_pu": split["CENTRO 66"]["max_distance_pu"],
    }
    assert split["CENTRO 66"]["max_distance_pu"] > 0
    assert split["SUR 66"]["buses"] == 1 and split["SUR 66"]["blocks_measured"] == 1
    inj = pd.read_parquet(out / "injections.parquet")
    s1 = inj[inj.scenario == 1].pivot_table(
        index="block", columns="bus", values="p_load", aggfunc="sum"
    )
    # CENTRO 66 demand 70, 80, 90, 100 MW: 1:3 then 1:1, then all at 66 kV
    assert s1.loc[1, 3] == pytest.approx(17.5) and s1.loc[1, 2] == pytest.approx(52.5)
    assert s1.loc[2, 3] == pytest.approx(40.0) and s1.loc[2, 2] == pytest.approx(40.0)
    assert s1.loc[3, 3] == pytest.approx(90.0) and s1.loc[3, 2] == pytest.approx(0.0)
    # SUR 66 demand 35 MW: block 1 measured at SUR 13.2 only
    assert s1.loc[1, 10] == pytest.approx(35.0) and s1.loc[1, 8] == pytest.approx(0.0)
    assert s1.loc[2, 8] == pytest.approx(35.0)
    # totals unchanged
    base = op.build(net_dir, case, case.parent / "output", tmp_path / "op0")
    assert base["unplaced_mw_max"] == rep["unplaced_mw_max"]
    inj0 = pd.read_parquet(tmp_path / "op0" / "injections.parquet")
    assert inj0.p_load.sum() == pytest.approx(inj.p_load.sum())


def test_demand_split_helpers() -> None:
    """Branch |x| in p.u., and buses off the main island or never measured
    stay out of the split."""
    assert op._branch_pu({"voltage": 100.0, "reactance": -10.0}) == pytest.approx(0.1)
    assert op._branch_pu({"reactance": 0.2}) == pytest.approx(0.2)
    system = {
        "line_array": [
            {"bus_a": 1, "bus_b": 2, "voltage": 100.0, "reactance": 1.0},
            {"bus_a": 2, "bus_b": 3, "voltage": 100.0, "reactance": 1.0},
            {"bus_a": 3, "bus_b": 9, "voltage": 100.0, "reactance": 1.0},
        ]
    }
    rep: dict[str, object] = {}
    out = op.demand_split(
        system,
        {1, 2, 3},
        {"A": [1], "B": [3]},
        {2: np.array([1.0, 0.0]), 9: np.array([1.0, 1.0]), 3: np.zeros(2)},
        rep,
    )
    # bus 2 is as near to A as to B: the first anchor (sorted) wins
    assert list(out) == ["A"] and out["A"][0] == [2]
    assert out["A"][1].tolist() == [[1.0], [0.0]]
    assert rep["demand_split"] == {
        "A": {"buses": 1, "blocks_measured": 1, "max_distance_pu": 0.01}
    }
