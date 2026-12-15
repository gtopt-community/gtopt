# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the Moradi-Sepahvand T&D replication builder (no downloads).

A tiny synthetic stand-in of the authors' three workbooks (same sheet
names and layouts) is written with openpyxl.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import bench_tsodso as bt
from opendss2gtopt.tests import bench_fixture as bfx


def _data() -> bt.Data:
    return bt.Data(t=bfx.t_sheets(), d=bfx.d_sheets(), hours=list(bfx.HOURS))


@pytest.fixture(name="archive")
def _archive(tmp_path: Path) -> Path:
    return bfx.write_archive(tmp_path / "data")


def test_crf_and_annual() -> None:
    assert bt.crf(40) == pytest.approx(0.05827816, rel=1e-6)
    # annuity x (1+r): investments sit mid-stage, gtopt discounts at the end
    assert bt.annual(1e6, 40) == pytest.approx(bt.crf(40) * 1e6 * 1.05)
    assert bt.growth(1) == pytest.approx(1.05**2)


def test_simulation_three_stages() -> None:
    sim = bt.simulation(bfx.HOURS)
    assert len(sim["block_array"]) == 3 * len(bfx.HOURS)
    assert sum(b["duration"] for b in sim["block_array"]) == pytest.approx(
        3 * 2 * 8760.0
    )
    st = sim["stage_array"]
    assert [s["first_block"] for s in st] == [0, 2, 4]
    assert st[2]["discount_factor"] == pytest.approx(1.05**-6)
    assert all(s["chronological"] for s in st)


def test_builtin_candidate_kvl() -> None:
    pl = bt.planning(_data())
    mo = pl["options"]["model_options"]
    assert mo["candidate_line_kvl_disjunctive"] is True
    assert mo["kirchhoff_mode"] == "node_angle"
    system = pl["system"]
    assert "line_commitment_array" not in system
    assert all(u["name"].startswith("rps") for u in system["user_constraint_array"])
    assert any(ln["name"] == "c4_25_3_2" for ln in system["line_array"])
    wa = bt.planning(_data(), kvl="line-commitment")
    assert "candidate_line_kvl_disjunctive" not in wa["options"]["model_options"]
    (_opt, net), cases = bt.coordinated(_data(), feeder_model="dc")
    assert net.model_options == bt.KVL_OPTIONS
    fmo = cases[0].planning["options"]["model_options"]
    assert fmo["candidate_line_kvl_disjunctive"] is True
    (_opt, net), cases = bt.coordinated(_data(), kvl="line-commitment")
    assert net.model_options is None


def test_transmission_lines_and_disjunction() -> None:
    system = bt.transmission(
        _data(), variant="reduced", coordinated=False, kvl="line-commitment"
    )
    lines = {ln["name"]: ln for ln in system["line_array"]}
    assert "l1_1_3" in lines and "tmax_ab" in lines["l1_1_3"]
    cand = lines["c4_25_3_1"]
    assert "c4_25_3_2" in lines  # two allowable circuits per corridor
    assert cand["capmax"] == cand["expcap"] == 100.0
    assert cand["integer_expmod"] is True
    # new-bus corridor carries the substation cost
    plain = lines["c3_1_3_1"]
    assert cand["annual_capcost"] > plain["annual_capcost"]
    capex = 50e6 + bt.ROW_USD_KM * 50.0 + bt.NEW_BUS_USD
    assert cand["annual_capcost"] * 100.0 == pytest.approx(bt.annual(capex, 40))
    sws = {s["line"]: s for s in system["line_commitment_array"]}
    sw = set(sws)
    # big-M = B x shortest existing-path angle spread (1-3 is a direct line)
    # existing l1 (1-3): x = 1/11, Pmax 100; candidate row 3: x = 1/13
    assert sws["c3_1_3_1"]["kvl_big_m"] == pytest.approx(100.0 * 13.0 / 11.0)
    assert "kvl_big_m" not in sws["c4_25_3_1"]  # new bus: no existing path
    assert sw == {n for n in lines if n.startswith("c")}
    ucs = system["user_constraint_array"]
    links = [u for u in ucs if u["name"].startswith("kvl_link")]
    assert len(links) == len(sw)
    assert "line('c4_25_3_1').capainst" in links[2]["expression"]
    rps = [u for u in ucs if u["name"].startswith("rps")]
    assert len(rps) == bt.STAGES
    assert "for(stage = 3, block = 5)" in rps[2]["expression"]
    gens = {g["name"]: g for g in system["generator_array"]}
    assert gens["g13_s3"]["gcost"] == 50.0
    assert gens["g1_s1"]["pmax"] == pytest.approx(500.0 / 3)
    assert gens["wpp25"]["capmax"] == 300.0
    dems = {d["name"]: d for d in system["demand_array"]}
    assert dems["d3"]["lmax"][0][1] == pytest.approx(100.0 * 1.05**2 * 0.9)
    assert "battery_array" not in system


def test_coordinated_drops_interface_loads_and_bes_variant() -> None:
    system = bt.transmission(_data(), variant="bes", coordinated=True)
    names = {d["name"] for d in system["demand_array"]}
    assert names == {"d3"}
    (bes,) = system["battery_array"]
    assert bes["name"] == "bes6_t1" and bes["emax"] == 300.0


def test_feeder_case() -> None:
    pl = bt.feeder(_data(), "DS1", price=30.0)
    system = pl["system"]
    assert pl["options"]["model_options"]["network_model"] == "lindistflow"
    buses = system["bus_array"]
    assert buses[0]["name"] == "d1" and "vmin_pu" not in buses[0]
    lines = {ln["name"]: ln for ln in system["line_array"]}
    assert lines["f1"]["resistance"] == pytest.approx(bt.FEEDER_ZBASE / 15.0)
    cand = lines["cn1"]
    capex = bt.FEEDER_USD_KM * 0.05 + bt.NEW_NODE_USD
    assert cand["annual_capcost"] * 5.0 == pytest.approx(bt.annual(capex, 40))
    gens = {g["name"]: g for g in system["generator_array"]}
    assert gens["source"]["pmax"] == bt.SUB_MW
    assert gens["tdg_d3"]["heat_rate_segments"] == [40.0, 45.0, 50.0]
    assert gens["wdg_d34"]["capmax"] == 2.5
    dem = {d["name"]: d for d in system["demand_array"]}
    assert dem["d2_load"]["lmax"][0][0] == pytest.approx(
        0.6 * bt.DS_PEAK_MW * 1.05**2 * 0.6
    )
    assert 0.0 < dem["d2_load"]["power_factor"] < 1.0


def test_coordinated_monolithic_mixed_model() -> None:
    from opendss2gtopt.vad_decomp import (  # pylint: disable=import-outside-toplevel
        build_monolithic,
    )

    (opt, net), cases = bt.coordinated(_data())
    pl = build_monolithic(opt, cases, net)
    mo = pl["options"]["model_options"]
    assert mo["network_model"] == "lindistflow"
    assert mo["ldf_loop_rows"] == "auto"
    assert mo["ldf_voltage_max"] == pytest.approx(bt.FEEDER_KV)
    assert mo["ldf_boundary_q"] == "free"
    assert mo["candidate_line_kvl_disjunctive"] is True
    buses = {b["name"]: b for b in pl["system"]["bus_array"]}
    assert buses["b22"]["network_model"] == "dc"
    assert buses["b22"]["reference_voltage"] == 1.0
    assert "reference_voltage" not in buses["b1"]
    assert buses["DS1_d2"]["network_model"] == "lindistflow"
    links = [
        ln for ln in pl["system"]["line_array"] if ln["name"].endswith("head_link")
    ]
    assert {ln["bus_a"] for ln in links} == {"b22", "b17", "b12", "b11"}
    dc = build_monolithic(opt, bt.coordinated(_data(), feeder_model="dc")[1], net)
    assert "ldf_voltage_max" not in dc["options"]["model_options"]


@pytest.mark.parametrize("model", ["lindistflow", "dc"])
def test_coordinated_split(model: str) -> None:
    (opt, net), cases = bt.coordinated(_data(), feeder_model=model)
    assert [c.tag for c in cases] == list(bt.INTERFACE)
    assert net.bus_of("DS2") == "b17" and net.model == "kirchhoff"
    assert opt.head_pu == 1.0
    for fc in cases:
        mo = fc.planning["options"]["model_options"]
        assert mo["network_model"] == model
        link = next(
            ln for ln in fc.planning["system"]["line_array"] if ln["uid"] == fc.link_uid
        )
        assert link["tmax_ab"] == bt.SUB_MW and link["tmax_ba"] == 0.0
        has_r = any(
            "resistance" in ln
            for ln in fc.planning["system"]["line_array"]
            if ln["uid"] != fc.link_uid
        )
        assert has_r == (model == "lindistflow")


def _fake_output(out: Path, pl: dict[str, Any]) -> None:
    (out / "Line").mkdir(parents=True)
    (out / "Generator").mkdir()
    cand = next(ln for ln in pl["system"]["line_array"] if "expcap" in ln)
    wpp = next(g for g in pl["system"]["generator_array"] if g["name"] == "wpp3")
    (out / "Line" / "capainst_sol_s0_p0.csv").write_text(
        "scenario,stage,uid,value\n"
        f"1,1,{cand['uid']},0\n1,2,{cand['uid']},100\n1,3,{cand['uid']},100\n",
        encoding="utf-8",
    )
    (out / "Generator" / "capainst_sol_s0_p0.csv").write_text(
        f"scenario,stage,uid,value\n1,3,{wpp['uid']},90\n",
        encoding="utf-8",
    )
    (out / "solution.csv").write_text(
        "scene,phase,status,status_name,obj_value\n0,0,0,optimal,5e9\n",
        encoding="utf-8",
    )


def test_summarize(tmp_path: Path) -> None:
    pl = bt.planning(_data())
    _fake_output(tmp_path, pl)
    res = bt.summarize(pl, tmp_path, 5e9)
    cand = next(ln for ln in pl["system"]["line_array"] if "expcap" in ln)
    assert res["plan"]["stage2"] == [cand["name"]]
    assert res["plan"]["stage3"] == ["wpp3:90.0MW"]
    inv = res["investment_musd"]
    exp_line = cand["annual_capcost"] * 100.0 * 2 * (1.05**-4 + 1.05**-6) / 1e6
    assert inv["line"] == pytest.approx(exp_line)
    assert res["ttoc_musd"] == pytest.approx(5000.0 - res["ttic_musd"])


def test_fetch_uses_existing_files(archive: Path) -> None:
    assert bt.fetch(archive) == archive


def test_fetch_without_unpacker(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    (tmp_path / "InputTSODSO.rar").write_bytes(b"Rar!")
    monkeypatch.setattr(bt.shutil, "which", lambda _tool: None)
    with pytest.raises(RuntimeError, match="unpack"):
        bt.fetch(tmp_path)


def test_fetch_incomplete_archive(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    (tmp_path / "InputTSODSO.rar").write_bytes(b"Rar!")
    monkeypatch.setattr(bt.shutil, "which", lambda tool: f"/bin/{tool}")
    calls: list[list[str]] = []
    monkeypatch.setattr(bt.subprocess, "run", lambda cmd, **_kw: calls.append(cmd))
    with pytest.raises(RuntimeError, match="lacks"):
        bt.fetch(tmp_path)
    assert calls and calls[0][0] == "/bin/unrar"


def test_fetch_downloads(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    class _Resp:
        def __enter__(self) -> object:
            return self

        def __exit__(self, *_a: object) -> None:
            return None

        def read(self) -> bytes:
            return b"Rar!"

    monkeypatch.setattr(bt.urllib.request, "urlopen", lambda *_a, **_k: _Resp())
    monkeypatch.setattr(bt.shutil, "which", lambda tool: f"/bin/{tool}")

    def _unpack(cmd: list[str], **_kw: object) -> None:
        for f in bt.FILES:
            (tmp_path / f).write_bytes(b"x")
        assert cmd[0] == "/bin/unrar"

    monkeypatch.setattr(bt.subprocess, "run", _unpack)
    assert bt.fetch(tmp_path) == tmp_path
    assert (tmp_path / "InputTSODSO.rar").read_bytes() == b"Rar!"


def test_main_writes_and_summarizes(
    archive: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "out"
    assert bt.main(["-o", str(out), "--data", str(archive), "--variant", "bes"]) == 0
    pl = json.loads((out / "tsodso_bes.json").read_text(encoding="utf-8"))
    assert pl["system"]["battery_array"]
    assert "wrote" in capsys.readouterr().out
    sol = tmp_path / "sol"
    _fake_output(sol, bt.planning(bt.Data.load(archive)))
    assert (
        bt.main(["-o", str(out), "--data", str(archive), "--summarize", str(sol)]) == 0
    )
    res = json.loads(capsys.readouterr().out)
    assert res["objective_musd"] == pytest.approx(5000.0)


def test_main_coordinated_write_only(archive: Path, tmp_path: Path) -> None:
    out = tmp_path / "co"
    assert bt.main(["-o", str(out), "--data", str(archive), "--coordinated"]) == 0
    assert (out / "upstream.json").is_file()
    assert sorted(p.name for p in out.glob("feeder_*.json")) == [
        f"feeder_{t}.json" for t in sorted(bt.INTERFACE)
    ]
    up = json.loads((out / "upstream.json").read_text(encoding="utf-8"))
    assert up["options"]["model_options"]["candidate_line_kvl_disjunctive"] is True
    assert "line_commitment_array" not in up["system"]


def test_main_coordinated_runs_study(
    archive: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    from opendss2gtopt import vad_decomp_run  # pylint: disable=import-outside-toplevel

    seen: dict[str, Any] = {}

    def _study(cases: Any, _opt: Any, runner: Any, **kw: Any) -> list[Any]:
        seen.update(kw, n=len(cases), solver=runner.solver)
        return []

    monkeypatch.setattr(vad_decomp_run, "run_study", _study)
    out = tmp_path / "co"
    argv = ["-o", str(out), "--data", str(archive), "--coordinated", "--lp"]
    argv += ["--gtopt", "/bin/true", "--solver", "cplex", "--methods", "monolithic"]
    assert bt.main(argv) == 0
    assert seen["n"] == 4 and seen["solver"] == "cplex"
    assert seen["mip"] is False and seen["methods"] == ["monolithic"]
    assert json.loads((out / "results.json").read_text(encoding="utf-8")) == []


def test_coordinated_signed_head() -> None:
    (opt, _net), cases = bt.coordinated(_data(), signed_head=True)
    assert opt.signed_head
    for fc in cases:
        link = next(
            ln for ln in fc.planning["system"]["line_array"] if ln["uid"] == fc.link_uid
        )
        assert link["tmax_ab"] == link["tmax_ba"] == bt.SUB_MW
        assert fc.export_uid is not None
