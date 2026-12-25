# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The tools as plain Python (fake gtopt, bundled small cases)."""

from __future__ import annotations

import json
import os
import shutil
import stat
import sys
from pathlib import Path

import pytest

from gtopt_mcp import _tools
from gtopt_mcp._policy import PolicyError
from gtopt_mcp._tools import _locate, repo_docs_dir, repo_examples_dir

from .conftest import CASES, copy_case

WAIT = 60.0


def _wait(tools, job_id: str) -> dict:
    job = tools.jobs.get(job_id)
    assert job.done.wait(WAIT)
    return tools.job_status(job_id)


# -- helpers / discovery --------------------------------------------------------


def test_repo_dirs_found() -> None:
    assert repo_examples_dir() == CASES
    docs = repo_docs_dir()
    assert docs is not None and (docs / "planning-options.md").is_file()


def test_locate_element_and_field() -> None:
    assert _locate("Demand 'd1' (uid=1): negative lmax value(s): [-1]") == (
        "Demand",
        "d1",
        "lmax",
    )
    assert _locate("Generator 'g' has no known word") == ("Generator", "g", None)
    assert _locate("convergence_tol=2 must be in (0, 1)") == (None, None, None)


def test_info_with_fake_binary(make_tools) -> None:
    tools = make_tools(max_jobs=3)
    info = tools.gtopt_info()
    assert info["gtopt_version"] == "gtopt 9.9.9 (fake)"
    assert info["solvers"] == ["highs", "clp"]
    assert info["gtopt_binary_source"] == "--gtopt-bin"
    assert info["max_jobs"] == 3 and not info["allow_run"]
    assert info["example_roots"] == [str(CASES)]


def test_info_version_probe_failure(make_tools, tmp_path: Path) -> None:
    bad = tmp_path / "gtopt"
    bad.write_text("not executable")
    info = make_tools(gtopt_bin=str(bad)).gtopt_info()
    assert info["gtopt_version"] is None and info["solvers"] == []


def test_binary_sources(make_tools, fake_gtopt: str, monkeypatch, no_gtopt) -> None:
    tools = make_tools(gtopt_bin=None)
    assert tools.binary() == (None, None)
    assert tools.gtopt_info()["gtopt_version"] is None
    with pytest.raises(PolicyError, match="not found"):
        tools._require_binary()
    finder = "gtopt_shared.gtopt_binary.find_gtopt_binary"
    monkeypatch.setattr(finder, lambda: fake_gtopt)
    monkeypatch.setenv("GTOPT_BIN", fake_gtopt)
    assert tools.binary() == (fake_gtopt, "GTOPT_BIN")
    monkeypatch.delenv("GTOPT_BIN")
    assert tools.binary() == (fake_gtopt, "this install")
    monkeypatch.setattr(
        "gtopt_shared.gtopt_binary._standard_build_paths", lambda: [Path(fake_gtopt)]
    )
    assert tools.binary() == (fake_gtopt, "build directory")
    monkeypatch.setattr("gtopt_shared.gtopt_binary._standard_build_paths", list)
    # On PATH: reported as PATH only when the PATH lookup is opted in (#798).
    monkeypatch.setenv("PATH", str(Path(fake_gtopt).parent))
    monkeypatch.delenv("GTOPT_ALLOW_PATH_TOOLS", raising=False)
    assert tools.binary() == (fake_gtopt, "this install")
    monkeypatch.setenv("GTOPT_ALLOW_PATH_TOOLS", "1")
    assert tools.binary() == (fake_gtopt, "PATH")


# -- list_cases ---------------------------------------------------------------------


def test_list_local_cases(make_tools, ws: Path) -> None:
    copy_case("ieee_4b_ori", ws / "a" / "ieee_4b_ori")
    copy_case("exp_gen_4b", ws / "b")
    (ws / "b" / "notes.json").write_text('{"x": 1}')
    (ws / ".hidden").mkdir()
    (ws / "c").mkdir()
    (ws / "c" / "huge.json").write_text('{"system": {}}')
    tools = make_tools()
    res = tools.list_cases()
    by_name = {c["name"]: c for c in res["cases"]}
    assert set(by_name) == {"ieee_4b_ori", "b", "c"}
    assert by_name["ieee_4b_ori"]["has_output"]
    assert by_name["b"]["json"].endswith("exp_gen_4b.json")
    assert res["searched"] == [str(ws.resolve())]
    shallow = tools.list_cases(root=str(ws), max_depth=1)
    assert {c["name"] for c in shallow["cases"]} == {"b", "c"}
    tiny = make_tools(max_json_bytes=4)
    assert {c["name"] for c in tiny.list_cases()["cases"]} == set()


def test_list_cases_errors_and_truncation(make_tools, ws: Path, monkeypatch) -> None:
    (ws / "f.txt").write_text("x")
    tools = make_tools()
    with pytest.raises(PolicyError, match="not a directory"):
        tools.list_cases(root="f.txt")
    with pytest.raises(PolicyError, match="source must be"):
        tools.list_cases(source="nope")
    for i in range(3):
        copy_case("ieee_4b_ori", ws / f"c{i}")
    monkeypatch.setattr(_tools, "MAX_CASES", 2)
    res = tools.list_cases()
    assert res["truncated"] and len(res["cases"]) == 2
    assert any("truncated" in n for n in res["notes"])


def test_list_examples_bundled_and_catalog(make_tools, ws: Path, monkeypatch) -> None:
    tools = make_tools()
    res = tools.list_cases(source="examples", max_depth=1)
    names = {c["name"] for c in res["cases"]}
    assert {"ieee_4b_ori", "exp_gen_4b"} <= names
    # a fetched gtopt-cases checkout is listed from its catalog
    checkout = ws / "gtopt-cases"
    (checkout / "bench" / "one" / "case").mkdir(parents=True)
    shutil.copy(CASES / "ieee_4b_ori" / "ieee_4b_ori.json", checkout / "bench/one/case")
    catalog = {
        "cases": [
            {"id": "bench/one", "path": "bench/one", "method": "monolithic"},
            {"id": "bench/two", "path": "bench/two", "country": None},
            {"id": "no-path"},
            "junk",
        ]
    }
    (checkout / "catalog.json").write_text(json.dumps(catalog))
    only = make_tools(examples=[]).list_cases(source="examples")
    assert [c["name"] for c in only["cases"]] == ["bench/one", "bench/two"]
    assert only["cases"][0]["json"].endswith("ieee_4b_ori.json")
    assert only["cases"][0]["details"] == {"method": "monolithic"}
    assert only["cases"][1]["json"] is None
    monkeypatch.setattr(_tools, "MAX_CASES", 1)
    assert make_tools(examples=[]).list_cases(source="examples")["truncated"]


def test_list_examples_none(make_tools) -> None:
    res = make_tools(examples=[]).list_cases(source="examples")
    assert res["cases"] == [] and "fetch_examples" in res["notes"][0]


# -- validate_case -------------------------------------------------------------------


def test_validate_static_only(make_tools) -> None:
    res = make_tools().validate_case(str(CASES / "ieee_4b_ori"))
    assert res["ok"] and res["issues"] == []
    assert not res["engine"]["ran"] and "--allow-run" in res["engine"]["reason"]
    off = make_tools().validate_case(str(CASES / "ieee_4b_ori"), engine=False)
    assert "engine=false" in off["engine"]["reason"]


def test_validate_with_engine(make_tools, ws: Path, monkeypatch) -> None:
    case = copy_case("ieee_4b_ori", ws / "c")
    js = case / "ieee_4b_ori.json"
    planning = json.loads(js.read_text())
    planning["system"]["demand_array"][0]["lmax"] = -5
    planning["system"]["generator_array"][0]["pmax"] = 0
    planning["system"]["generator_array"][0]["capacity"] = 0
    js.write_text(json.dumps(planning))
    monkeypatch.setenv(
        "FAKE_GTOPT_LOG",
        "[x] [warning] Validation: Generator 'g1' (uid 1): pmin above pmax|"
        "[x] [error] Validation: Line 'l1' (uid 1): tmax_ab negative",
    )
    tools = make_tools(allow_run=True)
    res = tools.validate_case(str(js))
    assert res["engine"]["ran"] and res["engine"]["ok"]
    by_src: dict[str, list] = {}
    for issue in res["issues"]:
        by_src.setdefault(issue["source"], []).append(issue)
    dem = [i for i in by_src["check_json"] if i["element_type"] == "Demand"]
    assert dem and dem[0]["field"] == "lmax"
    eng = by_src["engine"]
    assert {(i["element_type"], i["element"], i["field"]) for i in eng} == {
        ("Generator", "g1", "pmin"),
        ("Line", "l1", "tmax_ab"),
    }
    assert not res["ok"]  # an engine error is CRITICAL
    assert any(i["check"] == "zero_rated_units" for i in by_src["sanity"])
    zero = next(i for i in by_src["sanity"] if i["check"] == "zero_rated_units")
    assert zero["element"] == "g1" and "score" not in zero["details"]


def test_validate_engine_failure_and_no_binary(
    make_tools, monkeypatch, no_gtopt
) -> None:
    monkeypatch.setenv("FAKE_GTOPT_RC", "2")
    res = make_tools(allow_run=True).validate_case(str(CASES / "ieee_4b_ori"))
    assert res["engine"]["ok"] is False and not res["ok"]
    assert res["engine"]["errors"] == [
        "[2026-01-01 00:00:00] [error] fake engine failure"
    ]
    none = make_tools(allow_run=True, gtopt_bin=None).validate_case(
        str(CASES / "ieee_4b_ori")
    )
    assert none["engine"]["reason"] == "gtopt binary not found" and none["ok"]


@pytest.mark.parametrize(
    ("setup", "match"),
    [
        ("empty_dir", "no planning JSON"),
        ("txt", "expected a case directory"),
        ("array_json", "must be an object"),
        ("escape", "points outside"),
    ],
)
def test_validate_rejects(
    make_tools, ws: Path, tmp_path: Path, setup: str, match: str
) -> None:
    target = ws / "t"
    if setup == "empty_dir":
        target.mkdir()
    elif setup == "txt":
        target = ws / "t.txt"
        target.write_text("x")
    elif setup == "array_json":
        target = ws / "t.json"
        target.write_text("[1]")
    else:
        target = ws / "t.json"
        target.write_text(json.dumps({"options": {"input_directory": str(tmp_path)}}))
    with pytest.raises(PolicyError, match=match):
        make_tools().validate_case(str(target))


# -- run_case / jobs ----------------------------------------------------------------


def test_run_case_and_job_tools(make_tools, ws: Path) -> None:
    copy_case("ieee_4b_ori", ws / "c")
    tools = make_tools(allow_run=True)
    st = tools.run_case(
        "c",
        output_dir="runs/r1",
        solver="highs",
        options={"model_options.use_single_bus": True, "scale_objective": 10},
    )
    assert st["state"] in ("queued", "running", "finished")
    assert "--solver" in st["command"]
    assert "model_options.use_single_bus=true" in st["command"]
    assert "scale_objective=10" in st["command"]
    done = _wait(tools, st["job_id"])
    assert done["state"] == "finished"
    assert done["solution"]["objective"] == pytest.approx(123.5)
    assert done["output_dir"] == str(ws.resolve() / "runs" / "r1")
    log = tools.job_log(st["job_id"], tail=2)
    assert log["lines"] == ["line 1", "line 2"]
    assert [j["job_id"] for j in tools.list_jobs()["jobs"]] == [st["job_id"]]
    assert tools.cancel_job(st["job_id"])["state"] == "finished"
    default = tools.run_case("c")
    assert _wait(tools, default["job_id"])["output_dir"] == str(
        ws.resolve() / "c" / "results"
    )


@pytest.mark.parametrize(
    ("kwargs", "match"),
    [
        ({"options": {"output_directory": "x"}}, "sets a path"),
        ({"options": {"sddp_options.cut_file": "x"}}, "sets a path"),
        ({"options": {"bad key": 1}}, "invalid option key"),
        ({"options": {"a": [1]}}, "must be a scalar"),
        ({"options": {"a": "x\ny"}}, "control"),
        ({"solver": "High S"}, "invalid solver"),
        ({"output_dir": "."}, "root itself"),
    ],
)
def test_run_case_rejects(make_tools, ws: Path, kwargs: dict, match: str) -> None:
    copy_case("ieee_4b_ori", ws / "c")
    with pytest.raises(PolicyError, match=match):
        make_tools(allow_run=True).run_case("c", **kwargs)


def test_run_case_needs_permissions(make_tools, ws: Path, no_gtopt) -> None:
    copy_case("ieee_4b_ori", ws / "c")
    with pytest.raises(PolicyError, match="--allow-run"):
        make_tools().run_case("c")
    with pytest.raises(PolicyError, match="writable root"):
        make_tools(allow_run=True).run_case(str(CASES / "ieee_4b_ori"))
    with pytest.raises(PolicyError, match="binary not found"):
        make_tools(allow_run=True, gtopt_bin=None).run_case("c")
    with pytest.raises(PolicyError, match="--allow-run"):
        make_tools().cancel_job("x")


# -- results -------------------------------------------------------------------------


def test_summarize_expansion_case(make_tools) -> None:
    res = make_tools().summarize_results(str(CASES / "exp_gen_4b" / "output"))
    assert res["kpi"]["obj_value"] == pytest.approx(5027.397260273972)
    assert res["dispatch"] == [{"uid": 1, "name": "g1", "total": 250.0}]
    assert res["investments"] == [
        {
            "class": "Generator",
            "uid": 1,
            "name": "g1",
            "last_stage": 1,
            "installed": 250.0,
        }
    ]
    assert "Bus/balance_dual" in res["tables"]


def test_summarize_investments_of_several_scenes(make_tools, ws: Path) -> None:
    """[regresión] The capacity of the last scene (80 MW) was reported.

    Scenes of probability 0.25 and 0.75 build 40 and 80 MW in the last
    stage: 0.25 x 40 + 0.75 x 80 = 70 MW.
    """
    out = ws / "out"
    (out / "Generator").mkdir(parents=True)
    for scene, mw in ((1, 40), (2, 80)):
        (out / "Generator" / f"capainst_sol_s{scene}.csv").write_text(
            '"scenario","stage","block","uid","value","phase"\n'
            f"0,1,0,1,{mw / 2},1\n0,2,0,1,{mw},2\n"
        )
    planning = {
        "simulation": {
            "scenario_array": [
                {"uid": 10, "probability_factor": 1},
                {"uid": 20, "probability_factor": 3},
            ],
            "scene_array": [
                {"uid": 1, "first_scenario": 0, "count_scenario": 1},
                {"uid": 2, "first_scenario": 1, "count_scenario": 1},
            ],
        },
        "system": {"generator_array": [{"uid": 1, "name": "g1"}]},
    }
    (out / "planning.json").write_text(json.dumps(planning))
    res = make_tools().summarize_results("out")
    (inv,) = res["investments"]
    assert inv["installed"] == pytest.approx(70.0)
    assert (inv["name"], inv["last_stage"]) == ("g1", 2)
    assert any("means over the scenes" in n for n in res["notes"])
    (out / "planning.json").unlink()
    res = make_tools().summarize_results("out")
    assert any("no planning found" in n for n in res["notes"])


def test_summarize_emissions_top_and_planning_json(make_tools, ws: Path) -> None:
    out = ws / "out"
    shutil.copytree(CASES / "ieee_4b_ori" / "output", out)
    (out / "EmissionSource").mkdir()
    (out / "EmissionSource" / "emissions_sol.csv").write_text(
        '"scenario","stage","block","uid","value"\n1,1,1,1,2.5\n1,1,1,2,1.5\n'
    )
    (out / "Generator" / "generation_sol.csv").write_text(
        '"scenario","stage","block","uid","value"\n1,1,1,1,200\n1,1,1,2,50\n'
    )
    planning = json.loads((CASES / "ieee_4b_ori" / "ieee_4b_ori.json").read_text())
    (out / "planning.json").write_text(json.dumps(planning))
    res = make_tools().summarize_results("out", top=1)
    assert res["emissions"]["EmissionSource/emissions_sol"] == {
        "total": 4.0,
        "cells": 2,
    }
    assert len(res["dispatch"]) == 1 and res["dispatch"][0]["name"]
    assert any("top 1" in n for n in res["notes"])
    (out / "planning.json").write_text("[broken")
    again = make_tools().summarize_results("out")
    assert all(d["name"] is None for d in again["dispatch"])


def test_summarize_empty_dir_and_errors(make_tools, ws: Path) -> None:
    (ws / "empty").mkdir()
    res = make_tools().summarize_results("empty")
    assert res["dispatch"] == [] and res["tables"] == []
    (ws / "f").write_text("x")
    with pytest.raises(PolicyError, match="not a directory"):
        make_tools().summarize_results("f")


def test_export_excel(make_tools, ws: Path) -> None:
    out = str(CASES / "ieee_4b_ori" / "output")
    tools = make_tools(allow_run=True)
    res = tools.export_excel(out, "r.xlsx", tables=["Bus/balance_dual"])
    assert res["tables"] == ["Bus/balance_dual"] and res["bytes"] > 0
    assert (ws / "r.xlsx").is_file()
    with pytest.raises(PolicyError, match="exists"):
        tools.export_excel(out, "r.xlsx")
    full = tools.export_excel(out, "r.xlsx", overwrite=True)
    assert "Generator/generation_sol" in full["tables"]
    with pytest.raises(PolicyError, match="unknown tables"):
        tools.export_excel(out, "x.xlsx", tables=["Nope/x"])
    with pytest.raises(PolicyError, match=r"\.xlsx"):
        tools.export_excel(out, "x.csv")
    with pytest.raises(PolicyError, match="writable root"):
        tools.export_excel(out, str(CASES / "x.xlsx"))
    with pytest.raises(PolicyError, match="--allow-run"):
        make_tools().export_excel(out, "y.xlsx")


def test_unit_economics_of_a_cvar_run(make_tools, ws: Path) -> None:
    """[regresión] The capture price used the risk-weighted duals.

    Risk weight pi / p = 2 on the only scenario: half of the 20.114155
    USD/MWh written, and capture price x energy is still the revenue.
    """
    out = ws / "out"
    shutil.copytree(CASES / "exp_gen_4b" / "output", out)
    shutil.copy(CASES / "exp_gen_4b" / "exp_gen_4b.json", out / "planning.json")
    (out / "risk_measure.csv").write_text(
        "scene,phase,scenario,probability,cost,eta,excess,dual,"
        "risk_probability,risk_factor,alpha,weight\n"
        "0,0,1,0.5,1,1,0,0.5,1,2,0.5,1\n"
    )
    res = make_tools().unit_economics("out", "g1")
    assert res["capture_price"] == pytest.approx(20.114155 / 2)
    assert res["capture_price"] * res["energy_mwh"] == pytest.approx(
        res["unit"]["revenue"]
    )


def test_unit_economics_generator(make_tools) -> None:
    out = str(CASES / "exp_gen_4b" / "output")
    res = make_tools().unit_economics(out, "g1")
    unit = res["unit"]
    assert unit["name"] == "g1" and unit["built"]
    assert res["bus"] == "b1"
    assert res["energy_mwh"] == pytest.approx(250.0)
    assert res["capture_price"] == pytest.approx(20.114155)
    assert res["capture_ratio"] == pytest.approx(1.0)
    assert res["capture_price"] * res["energy_mwh"] == pytest.approx(unit["revenue"])
    assert any("balance_dual" in a for a in res["assumptions"])
    by_uid = make_tools().unit_economics(out, "1", per_year=True)
    assert by_uid["unit"]["name"] == "g1"
    assert any("one year" in a for a in by_uid["assumptions"])
    with pytest.raises(PolicyError, match="not found; known"):
        make_tools().unit_economics(out, "zz")


def test_unit_economics_planning_sources(make_tools, ws: Path) -> None:
    out = ws / "o"
    shutil.copytree(CASES / "exp_gen_4b" / "output", out)
    with pytest.raises(PolicyError, match="no planning found"):
        make_tools().unit_economics("o", "g1")
    explicit = make_tools().unit_economics(
        "o", "g2", planning=str(CASES / "exp_gen_4b" / "exp_gen_4b.json")
    )
    assert explicit["unit"]["name"] == "g2" and not explicit["unit"]["built"]
    shutil.copy(CASES / "exp_gen_4b" / "exp_gen_4b.json", out / "planning.json")
    assert make_tools().unit_economics("o", "g1")["unit"]["built"]
    (out / "Bus" / "balance_dual.csv").unlink()
    with pytest.raises(PolicyError, match="balance_dual"):
        make_tools().unit_economics("o", "g1")


def test_capture_non_generator_and_missing_bus(ws: Path) -> None:
    plan = ws / "p.json"
    planning = json.loads((CASES / "exp_gen_4b" / "exp_gen_4b.json").read_text())
    planning["system"]["generator_array"][0]["bus"] = "nope"
    plan.write_text(json.dumps(planning))
    out = CASES / "exp_gen_4b" / "output"
    cap = _tools.GtoptTools._capture
    assert cap(plan, out, "Line", 1)["capture_price"] is None
    assert cap(plan, out, "Generator", 99)["bus"] is None
    assert cap(plan, out, "Generator", 1)["bus"] is None


def test_capture_zero_output(ws: Path) -> None:
    out = ws / "o"
    shutil.copytree(CASES / "exp_gen_4b" / "output", out)
    (out / "Generator" / "generation_sol.csv").write_text(
        '"scenario","stage","block","uid","value"\n1,1,1,1,0\n'
    )
    plan = CASES / "exp_gen_4b" / "exp_gen_4b.json"
    res = _tools.GtoptTools._capture(plan, out, "Generator", 1)
    assert res["energy_mwh"] == 0.0 and res["capture_price"] is None
    assert res["capture_ratio"] is None and res["mean_lmp"] == pytest.approx(20.114155)


# -- diff / derive / fetch --------------------------------------------------------------


def test_diff_cases(make_tools) -> None:
    res = make_tools().diff_cases(str(CASES / "ieee_4b_ori"), str(CASES / "exp_gen_4b"))
    assert not res["identical"] and res["a"].endswith("ieee_4b_ori.json")
    assert "system.generator_array" in res["arrays"]


def test_derive_case(make_tools, ws: Path) -> None:
    tools = make_tools(allow_run=True)
    res = tools.derive_case(
        str(CASES / "ieee_4b_ori"),
        "mine/solar",
        [{"op": "set", "path": "/system/generator_array/name=g1/pmax", "value": 123}],
    )
    dest = ws.resolve() / "mine" / "solar"
    assert res["path"] == str(dest) and res["edits_applied"] == 1
    assert not (dest / "output").exists() and (dest / "README.md").is_file()
    planning = json.loads((dest / "ieee_4b_ori.json").read_text())
    assert planning["system"]["generator_array"][0]["pmax"] == 123
    prov = json.loads((dest / "provenance.yml").read_text())
    assert prov["derived_from"].endswith("ieee_4b_ori.json")
    assert res["validation"] is not None and res["validation"]["engine"]["ran"]
    plain = tools.derive_case("mine/solar", "copy2", validate=False)
    assert plain["validation"] is None and plain["edits_applied"] == 0


def test_derive_case_rejects_and_rolls_back(make_tools, ws: Path, monkeypatch) -> None:
    tools = make_tools(allow_run=True)
    with pytest.raises(PolicyError, match="--allow-run"):
        make_tools().derive_case(str(CASES / "ieee_4b_ori"), "x")
    (ws / "exists").mkdir()
    with pytest.raises(PolicyError, match="already exists"):
        tools.derive_case(str(CASES / "ieee_4b_ori"), "exists")
    copy_case("ieee_4b_ori", ws / "base")
    with pytest.raises(PolicyError, match="inside the base"):
        tools.derive_case("base", "base/sub")
    with pytest.raises(PolicyError, match="edit 1"):
        tools.derive_case("base", "y", [{"op": "remove", "path": "/nope"}])
    assert not (ws / "y").exists()

    def boom(*_a, **_k):
        raise RuntimeError("validation crashed")

    monkeypatch.setattr(tools, "_validate", boom)
    with pytest.raises(RuntimeError):
        tools.derive_case("base", "z")
    assert not (ws / "z").exists()


def test_derive_case_skips_nested_tool_dirs(make_tools, ws: Path) -> None:
    base = copy_case("ieee_4b_ori", ws / "base")
    (base / "data" / "__pycache__").mkdir(parents=True)
    (base / "data" / "__pycache__" / "x.pyc").write_bytes(b"x")
    (base / "data" / "keep.csv").write_text("a\n")
    make_tools(allow_run=True).derive_case("base", "d", validate=False)
    assert (ws / "d" / "data" / "keep.csv").is_file()
    assert not (ws / "d" / "data" / "__pycache__").exists()


def _fake_git(tmp_path: Path, rc: int) -> Path:
    bindir = tmp_path / "gitbin"
    bindir.mkdir(parents=True)
    git = bindir / "git"
    git.write_text(
        f"#!{sys.executable}\n"
        "import sys, pathlib\n"
        f"if {rc}:\n"
        "    print('fatal: nope', file=sys.stderr); sys.exit(128)\n"
        "dest = pathlib.Path(sys.argv[-1]); dest.mkdir(parents=True)\n"
        "(dest / 'catalog.json').write_text('{\"cases\": []}')\n"
        "(dest / 'args.txt').write_text(' '.join(sys.argv[1:]))\n"
    )
    git.chmod(git.stat().st_mode | stat.S_IXUSR)
    return bindir


def test_fetch_examples(make_tools, ws: Path, tmp_path: Path, monkeypatch) -> None:
    with pytest.raises(PolicyError, match="--allow-network"):
        make_tools(allow_run=True).fetch_examples()
    with pytest.raises(PolicyError, match="--allow-run"):
        make_tools(allow_network=True).fetch_examples()
    tools = make_tools(allow_run=True, allow_network=True)
    monkeypatch.setenv("PATH", str(_fake_git(tmp_path, 0)))
    res = tools.fetch_examples()
    assert res["ref"] == _tools.EXAMPLES_REF and res["url"] == _tools.EXAMPLES_URL
    args = (ws / "gtopt-cases" / "args.txt").read_text()
    assert "--depth 1" in args and f"-- {_tools.EXAMPLES_URL}" in args
    with pytest.raises(PolicyError, match="already exists"):
        tools.fetch_examples()
    monkeypatch.setenv("PATH", str(_fake_git(tmp_path / "f", 1)))
    with pytest.raises(PolicyError, match="git clone failed"):
        tools.fetch_examples("other")
    assert not (ws / "other").exists()
    monkeypatch.setenv("PATH", os.devnull)
    with pytest.raises(PolicyError, match="git is not installed"):
        tools.fetch_examples("third")


# -- derive_case add_unit adapter (gtopt_shared.derive_case) -------------------


def _fake_derive_module(monkeypatch) -> None:
    import types

    mod = types.ModuleType("gtopt_shared.derive_case")

    def spec_from_dict(raw):
        if "kind" not in raw:
            raise ValueError("a unit needs kind, bus and capacity")
        return types.SimpleNamespace(name=raw.get("name", "new"), kind=raw["kind"])

    def add_unit(planning, case_dir, spec):
        out = json.loads(json.dumps(planning))
        out["system"]["generator_array"].append({"uid": 99, "name": spec.name})
        info = types.SimpleNamespace(
            spec=spec,
            uid=99,
            bus_uid=1,
            bus_name="b1",
            element="generator_array",
            profile_source=str(case_dir),
        )
        return out, info

    mod.spec_from_dict = spec_from_dict  # type: ignore[attr-defined]
    mod.add_unit = add_unit  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "gtopt_shared.derive_case", mod)
    import gtopt_shared

    monkeypatch.setattr(gtopt_shared, "derive_case", mod, raising=False)


def test_derive_case_add_unit_adapter(make_tools, ws: Path, monkeypatch) -> None:
    _fake_derive_module(monkeypatch)
    tools = make_tools(allow_run=True)
    res = tools.derive_case(
        str(CASES / "ieee_4b_ori"),
        "solar",
        add_unit={"kind": "solar", "bus": "b1", "capacity": 100, "name": "pv"},
        validate=False,
    )
    assert res["unit"]["uid"] == 99 and res["unit"]["kind"] == "solar"
    assert res["unit"]["profile_source"] == str(CASES / "ieee_4b_ori")
    planning = json.loads((ws / "solar" / "ieee_4b_ori.json").read_text())
    assert planning["system"]["generator_array"][-1]["name"] == "pv"
    prov = json.loads((ws / "solar" / "provenance.yml").read_text())
    assert prov["added_unit"]["name"] == "pv"
    with pytest.raises(PolicyError, match="add_unit: a unit needs"):
        tools.derive_case(str(CASES / "ieee_4b_ori"), "bad", add_unit={"bus": 1})
    assert not (ws / "bad").exists()


def test_derive_case_add_unit_missing_module(make_tools, monkeypatch) -> None:
    monkeypatch.setitem(sys.modules, "gtopt_shared.derive_case", None)
    import gtopt_shared

    monkeypatch.delattr(gtopt_shared, "derive_case", raising=False)
    with pytest.raises(PolicyError, match="gtopt_shared.derive_case"):
        make_tools(allow_run=True).derive_case(
            str(CASES / "ieee_4b_ori"), "x", add_unit={"kind": "solar"}
        )


def test_derive_case_add_unit_real(make_tools, ws: Path) -> None:
    pytest.importorskip("gtopt_shared.derive_case")
    res = make_tools(allow_run=True).derive_case(
        str(CASES / "ieee_4b_ori"),
        "gas",
        add_unit={"kind": "gas", "bus": "b1", "capacity": 50, "gcost": 40},
        validate=False,
    )
    assert res["unit"]["element"] == "generator_array"
    planning = json.loads((ws / "gas" / "ieee_4b_ori.json").read_text())
    assert planning["system"]["generator_array"][-1]["uid"] == res["unit"]["uid"]
