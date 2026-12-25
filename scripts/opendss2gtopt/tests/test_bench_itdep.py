# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the 36-node integrated T&D validation builder (no downloads).

The synthetic workbook is ``itdep_fixture.write_workbook``.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import bench_itdep as bi
from opendss2gtopt.tests.itdep_fixture import CONDS, SEASONS
from opendss2gtopt.tests.itdep_fixture import write_workbook as _write


@pytest.fixture(name="data")
def _data(tmp_path: Path) -> bi.Data:
    return bi.parse(_write(tmp_path / "w.xlsx"))


def test_parse_column_groups(data: bi.Data) -> None:
    assert data.demand_t == [(2, 50.0, 11000.0)]  # zero-peak node dropped
    assert data.demand_d[1] == (32, 1.0, 11000.0, 0.8)
    assert data.gen_d == [(32, 2.0, 60.0)]
    assert data.wind_t == [(1, 100.0, 120000.0)]
    assert data.repl_d == [(3, 31, 5.0, 0.12, 0.09)]
    assert data.alt_d == [(3, 31, 10.0, 0.06, 0.045, 7000.0)]
    assert data.new_d == [(32, 33, 5.0, 0.08, 0.06, 5000.0)]
    assert len(data.cand_t) == 2
    assert data.growth == [1.1, 0.9]
    assert data.hours[(2, 3)] == 300.0
    assert data.load_f[(1, 2)] == [0.5, 0.6, pytest.approx(0.6)]
    assert bi.transmission_nodes(data) == [1, 2, 3]
    assert bi.interfaces(data) == {1: 1, 2: 2, 3: 3, 31: 3, 32: 3, 33: 3}


def test_parse_rejects_mismatched_conditions(data: bi.Data, tmp_path: Path) -> None:
    openpyxl = pytest.importorskip("openpyxl")
    path = _write(tmp_path / "bad.xlsx")
    wb = openpyxl.load_workbook(path)
    wb["STU_Number of hours"].append([9, 9, 10.0])
    wb.save(path)
    with pytest.raises(RuntimeError, match="different conditions"):
        bi.parse(path)
    assert data.hours  # the good one still parses


def test_conditions_reduce_keeps_season_hours(data: bi.Data) -> None:
    full = bi.conditions(data)
    assert len(full) == SEASONS * CONDS
    red = bi.conditions(data, per_season=1)
    assert [(b, k) for b, k, _ in red] == [(1, 3), (2, 3)]  # longest
    for b in (1, 2):
        assert sum(h for s, _, h in red if s == b) == pytest.approx(600.0)


def test_build_mixed_model_and_units(data: bi.Data) -> None:
    case = bi.build(data)
    mo = case["options"]["model_options"]
    assert mo["network_model"] == "lindistflow"
    assert bi.KV_D < mo["ldf_voltage_max"] < bi.KV_T
    assert mo["mva_polygon_sides"] == 4  # |P|, |Q| <= S boxes
    assert mo["ldf_boundary_q"] == "free"
    assert mo["ldf_radiality"] is True
    assert mo["candidate_line_kvl_disjunctive"] is True
    sysd = case["system"]
    lines = {ln["name"]: ln for ln in sysd["line_array"]}
    # p.u. on 100 MVA: x_Ω = x_pu V²/100
    assert lines["t1_2"]["reactance"] == pytest.approx(0.4 * 100.0)
    assert lines["d31_32"]["resistance"] == pytest.approx(0.1)
    assert lines["d31_32"]["voltage"] == bi.KV_D
    alt = lines["d3_31_r"]
    assert alt["replaces"] == "d3_31"
    assert alt["integer_expmod"] is True
    assert alt["annual_capcost"] * alt["expcap"] == pytest.approx(7000.0)
    assert {"t1_3_c1", "t1_3_c2"} <= set(lines)  # two circuits, own names
    buses = {b["name"]: b for b in sysd["bus_array"]}
    assert buses["n33"]["vmin_pu"] == 0.95 and buses["n1"]["reference_theta"] == 0
    assert "vmin_pu" not in buses["n3"]


def test_build_blocks_and_profiles(data: bi.Data) -> None:
    case = bi.build(data)
    blocks = case["simulation"]["block_array"]
    assert len(blocks) == 2 * SEASONS * CONDS  # growth scenarios x conditions
    assert sum(b["duration"] for b in blocks) == pytest.approx(2 * 600.0)
    dem = {d["name"]: d for d in case["system"]["demand_array"]}
    # block 1: growth 1.1, season 1 condition 1, node 2 factor 0.6
    assert dem["d2"]["lmax"][0][0] == pytest.approx(50.0 * 1.1 * 0.6)
    # distribution node follows its interface node 3 (0.4 + 0.1 k)
    assert dem["d31"]["lmax"][0][0] == pytest.approx(2.0 * 1.1 * 0.5)
    assert dem["d31"]["power_factor"] == 0.9 and dem["d2"]["fcost"] == 11000.0
    one = bi.build(data, growth_scenarios=(2,), per_season=1)
    assert len(one["simulation"]["block_array"]) == SEASONS
    assert sum(b["duration"] for b in one["simulation"]["block_array"]) == (
        pytest.approx(1200.0)
    )


def test_build_dg_and_budget(data: bi.Data) -> None:
    no_dg = bi.build(data)
    names = {g["name"] for g in no_dg["system"]["generator_array"]}
    assert names == {"g1", "w1"}
    uc = no_dg["system"]["user_constraint_array"][0]
    assert uc["name"] == "budget"
    assert "line('d3_31_r').capainst" in uc["expression"]
    assert "120000 * generator('w1').capainst" in uc["expression"]
    assert uc["expression"].endswith("<= 25000000.000000, for(stage = 1, block = 1)")
    dg = bi.build(data, dg=True, budget=None, radiality=False)
    gens = {g["name"]: g for g in dg["system"]["generator_array"]}
    assert gens["g32"]["qmin"] == -2.0 and "qmin" not in gens["g1"]
    assert gens["w32"]["capmax"] == 5.0
    assert "user_constraint_array" not in dg["system"]
    assert dg["options"]["model_options"]["ldf_radiality"] is False
    assert "qmin" not in gens["w32"]  # unity power factor by default
    box = bi.build(data, dg=True, dg_q="box")
    bgens = {g["name"]: g for g in box["system"]["generator_array"]}
    assert (bgens["w32"]["qmin"], bgens["w32"]["qmax"]) == (-5.0, 5.0)
    assert "qmin" not in bgens["w1"]  # transmission: DC, no Q
    prof = {p["generator"]: p for p in dg["system"]["generator_profile_array"]}
    assert prof["w32"]["profile"][0][0][0] == pytest.approx(0.3)  # node 3


def _fake_output(case: dict[str, Any], out: Path) -> None:
    """Outputs of a plan: line t1_3_c1 and the replacement built, 10 MW
    wind, everything served by g1 at 1 MW, 0.5 MW shed at d31."""
    sysd = case["system"]
    nb = len(case["simulation"]["block_array"])
    uid = {
        e["name"]: e["uid"]
        for k in ("line_array", "generator_array", "demand_array")
        for e in sysd[k]
    }

    def write(cls: str, stem: str, vals: dict[str, float], per_block: bool) -> None:
        # long format, as gtopt writes it: block 0 for stage values
        (out / cls).mkdir(parents=True, exist_ok=True)
        text = '"scenario","stage","block","uid","value"\n'
        blocks = range(1, nb + 1) if per_block else (0,)
        for b in blocks:
            for n, v in vals.items():
                text += f"0,1,{b},{uid[n]},{v}\n"
        (out / cls / f"{stem}_s0_p0.csv").write_text(text)

    write("Line", "capainst_sol", {"t1_3_c1": 40.0, "d3_31_r": 10.0}, False)
    write("Generator", "capainst_sol", {"w1": 10.0}, False)
    write("Generator", "generation_sol", {"g1": 1.0, "w1": 0.0}, True)
    write("Demand", "fail_sol", {"d31": 0.5}, True)


def test_summarize(data: bi.Data, tmp_path: Path) -> None:
    case = bi.build(data)
    _fake_output(case, tmp_path)
    summ = bi.summarize(case, tmp_path)
    hours = 2 * 600.0
    tab = summ["table"]
    assert tab["network_investment"] == pytest.approx((0.5, 0.007))
    assert tab["generation_investment"] == pytest.approx((1.2, 0.0))
    assert tab["production"] == pytest.approx((60.0 * hours / 1e6, 0.0))
    assert tab["load_shedding"] == pytest.approx((0.0, 0.5 * 11000 * hours / 1e6))
    assert summ["total"] == pytest.approx(
        sum(sum(v) for k, v in tab.items() if k != "total")
    )
    assert summ["built"] == ["w1=10.0MVA", "t1_3_c1", "d3_31_r"]


def test_fetch_checks_digest(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    path = _write(tmp_path / bi.DATA_FILE)
    with pytest.raises(RuntimeError, match="SHA-256"):
        bi.fetch(tmp_path)
    monkeypatch.setattr(
        bi, "DATA_SHA256", hashlib.sha256(path.read_bytes()).hexdigest()
    )
    assert bi.fetch(tmp_path) == path


def test_fetch_downloads_or_refuses_offline(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    src = _write(tmp_path / "src.xlsx")
    monkeypatch.setattr(bi, "DATA_SHA256", hashlib.sha256(src.read_bytes()).hexdigest())
    monkeypatch.setenv("GTOPT_OFFLINE", "1")
    with pytest.raises(RuntimeError, match="GTOPT_OFFLINE"):
        bi.fetch(tmp_path / "cache")
    monkeypatch.delenv("GTOPT_OFFLINE")

    def fake(url: str, dest: Path, timeout: float) -> Path:
        assert url == bi.DATA_URL and timeout > 0
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(src.read_bytes())
        return dest

    monkeypatch.setattr(bi, "download_to", fake)
    assert bi.fetch(tmp_path / "cache").is_file()


def test_main_writes_and_summarizes(
    data: bi.Data,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    monkeypatch.setattr(bi, "fetch", lambda _d=None: tmp_path / "w.xlsx")
    out = tmp_path / "case"
    assert (
        bi.main(
            [
                "-o",
                str(out),
                "--conditions",
                "2",
                "--growth-scenarios",
                "1",
                "--no-budget",
            ]
        )
        == 0
    )
    case = json.loads((out / "itdep36.json").read_text())
    assert len(case["simulation"]["block_array"]) == SEASONS * 2
    assert "user_constraint_array" not in case["system"]
    assert "4 blocks, 4 candidate lines" in capsys.readouterr().out
    _fake_output(case, tmp_path / "out")
    assert bi.main(["-o", str(out), "--summarize", str(tmp_path / "out")]) == 0
    text = capsys.readouterr().out
    assert "vs paper 103.258" in text and "t1_3_c1" in text
    assert bi.main(["-o", str(out), "--dg", "--no-radiality", "--name", "x"]) == 0
    wb = _write(tmp_path / "own.xlsx")
    assert bi.main(["-o", str(out), "--data-file", str(wb), "--name", "own"]) == 0
    assert (out / "own.json").is_file()
    assert json.loads((out / "x.json").read_text())["system"]["generator_array"]
    assert data.prob == [0.5, 0.5]


def test_case_variant(data: bi.Data) -> None:
    assert bi.case_variant(bi.build(data)) == "no_dg"
    assert bi.case_variant(bi.build(data, dg=True)) == "dg"


def test_parse_dataport_layout_matches_zenodo(data: bi.Data, tmp_path: Path) -> None:
    dp = bi.parse(_write(tmp_path / "dp.xlsx", layout="dataport"))
    assert dp.wind_t == data.wind_t
    assert dp.wind_d == data.wind_d
    assert dp.fixed_d == data.fixed_d
    assert dp.repl_d == data.repl_d
    assert dp.new_d == data.new_d
    # the parallel second circuit is the doubled replacement alternative
    ((a, b, cap, r, x, ic),) = dp.alt_d
    assert (a, b, ic) == (3, 31, 7000.0)
    assert cap == pytest.approx(10.0)
    assert r == pytest.approx(0.06)
    assert x == pytest.approx(0.045)
    assert dp.line_t == data.line_t
    assert dp.cand_t == data.cand_t


def test_build_unique_unit_names(data: bi.Data) -> None:
    data.wind_t.append((1, 50.0, 100000.0))
    data.gen_t.append((1, 10.0, 70.0))
    data.line_t.append(data.line_t[0])
    case = bi.build(data, budget=None)
    lnames = [ln["name"] for ln in case["system"]["line_array"]]
    assert len(lnames) == len(set(lnames))
    names = [g["name"] for g in case["system"]["generator_array"]]
    assert len(names) == len(set(names))
    assert {"g1", "g1_2", "w1", "w1_2"} <= set(names)


def test_summary_without_paper_reference(
    capsys: pytest.CaptureFixture[str],
) -> None:
    summ = {
        "table": {"total": (1.0, 2.0)},
        "total": 3.0,
        "built": ["x"],
    }
    bi._print_summary(summ, None)  # pylint: disable=protected-access
    out = capsys.readouterr().out
    assert "total 3.000" in out
    assert "paper" not in out
