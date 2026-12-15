# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Edge-case coverage for gtopt_check_cases (pure helpers + CLI guards)."""

from __future__ import annotations

import argparse
import importlib
import json
from pathlib import Path

import pytest

from gtopt_check_cases import checks

# ``gtopt_check_cases.main`` the function shadows the submodule attribute.
main_mod = importlib.import_module("gtopt_check_cases.main")


def test_gtopt_command_without_threads(tmp_path: Path) -> None:
    spec = checks.RunSpec("gtopt", 0, None, [])
    cmd = checks.gtopt_command(spec, tmp_path / "c.json", None, tmp_path / "o")
    assert not any("solver_options.threads" in c for c in cmd)
    assert cmd[0] == "gtopt"


def test_read_solution_missing_empty_and_bad_numbers(tmp_path: Path) -> None:
    assert checks.read_solution(tmp_path) is None
    (tmp_path / "solution.csv").write_text("", encoding="utf-8")
    assert checks.read_solution(tmp_path) is None
    (tmp_path / "solution.csv").write_text(
        "scene,phase,status,obj_value,kappa,scale_objective\n0,0,1,5.0,bad,1\n",
        encoding="utf-8",
    )
    sol = checks.read_solution(tmp_path)
    assert sol is not None
    assert sol["status"] == "1"
    assert sol["kappa"] is None
    assert sol["gap"] is None


def test_check_case_solve_without_reference(tmp_path: Path, monkeypatch) -> None:
    repo = tmp_path / "repo"
    (repo / "a").mkdir(parents=True)
    rcs = iter([0, 3])
    monkeypatch.setattr(checks, "run_gtopt", lambda *a, **k: next(rcs))
    res = checks.check_case(
        repo,
        {"id": "x/a", "path": "a", "case_json": "a.json"},
        checks.RunSpec("gtopt", 1, None, []),
        tmp_path / "work",
        solve_dir=tmp_path / "solve",
        keep=True,
    )
    assert res["lp"] is None
    assert "lp_match" not in res
    assert res["solve_rc"] == 3
    assert res["solution"] is None
    assert "obj_match" not in res
    assert checks.has_problem(res)
    line = checks.format_result(res)
    assert "status=None" in line


def test_check_case_records_lp_match(tmp_path: Path, monkeypatch) -> None:
    dims = {"lps": 1, "rows": 1, "cols": 2, "nnz": 3}
    monkeypatch.setattr(checks, "run_gtopt", lambda *a, **k: 0)
    monkeypatch.setattr(checks, "lp_dims", lambda _p: dict(dims))
    res = checks.check_case(
        tmp_path / "repo",
        {"id": "x", "path": "a", "case_json": "a.json", "size": {"lp": dims}},
        checks.RunSpec("gtopt", 1, None, []),
        tmp_path / "work",
    )
    assert res["lp_match"] is True


def test_check_case_clears_stale_workdir(tmp_path: Path, monkeypatch) -> None:
    stale = tmp_path / "work" / "x__a"
    stale.mkdir(parents=True)
    (stale / "old.txt").write_text("x")
    monkeypatch.setattr(checks, "run_gtopt", lambda *a, **k: 0)
    res = checks.check_case(
        tmp_path / "repo",
        {"id": "x/a", "path": "a", "case_json": "a.json"},
        checks.RunSpec("gtopt", 1, None, []),
        tmp_path / "work",
    )
    assert res["lp"] is None
    assert not stale.exists()


def test_cpu_slot_variants() -> None:
    ns = argparse.Namespace(cpus="0-3", cpus_base=None, threads=4)
    assert main_mod._cpu_slot(2, ns) == "0-3"
    ns = argparse.Namespace(cpus=None, cpus_base=8, threads=4)
    assert main_mod._cpu_slot(2, ns) == "16-19"
    ns = argparse.Namespace(cpus=None, cpus_base=None, threads=4)
    assert main_mod._cpu_slot(0, ns) is None


def test_main_without_gtopt_binary(tmp_path: Path, monkeypatch, capsys) -> None:
    (tmp_path / "catalog.json").write_text(json.dumps({"cases": []}))
    monkeypatch.delenv("GTOPT_BIN", raising=False)
    monkeypatch.setattr(main_mod, "find_gtopt_binary", lambda: None)
    assert main_mod.main(["--repo", str(tmp_path)]) == 2
    assert "gtopt binary not found" in capsys.readouterr().err


@pytest.mark.parametrize("rc", [0])
def test_has_problem_clean(rc: int) -> None:
    assert not checks.has_problem({"lp_rc": rc})


def test_solution_without_kappa_columns(tmp_path: Path) -> None:
    """kappa_mode=off writes no kappa/max_kappa columns: tolerated, not printed."""
    (tmp_path / "solution.csv").write_text(
        "scene,phase,status,status_name,obj_value,gap,gap_change,solve_ticks,"
        "solve_time_s,solve_calls,infeasible_count,scale_objective,"
        "gtopt_version,gtopt_revision\n"
        "1,1,0,optimal,12.5,0,0,0,0.01,1,0,1,1.0.0,v1.0.0\n",
        encoding="utf-8",
    )
    sol = checks.read_solution(tmp_path)
    assert sol is not None
    assert sol["status"] == "optimal"
    assert sol["objective"] == pytest.approx(12.5)
    assert sol["kappa"] is None
    assert sol["max_kappa"] is None
    res = {"id": "x", "lp_rc": 0, "lp": None, "solve_rc": 0, "solution": sol}
    line = checks.format_result(res)
    assert "kappa" not in line
    assert "obj=12.5" in line


def test_format_result_prints_kappa_when_present() -> None:
    res = {
        "id": "x",
        "lp_rc": 0,
        "lp": None,
        "solve_rc": 0,
        "solution": {"status": "optimal", "objective": 1.0, "kappa": 3.0},
    }
    assert "kappa=3.0" in checks.format_result(res)


def test_run_gtopt_without_shell_keeps_core_limit(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import resource
    import sys

    probe = (
        "import resource, sys; "
        "print(resource.getrlimit(resource.RLIMIT_CORE)[0]); sys.exit(7)"
    )
    monkeypatch.setattr(
        checks, "gtopt_command", lambda *a, **k: [sys.executable, "-c", probe]
    )
    spec = checks.RunSpec("gtopt", 0, None, [])
    out = tmp_path / "out"
    (out).mkdir()
    (out / "model_1.lp").write_text("x", encoding="utf-8")
    # gtopt's default lp_compression writes model*.lp.zst (gzip: .lp.gz).
    (out / "model_2.lp.zst").write_bytes(b"x")
    (out / "model_3.lp.gz").write_bytes(b"x")
    (out / "model_1.scales.json").write_text("{}", encoding="utf-8")
    rc = checks.run_gtopt(spec, tmp_path / "c.json", None, out, lp_only=True)
    assert rc == 7
    hard = resource.getrlimit(resource.RLIMIT_CORE)[1]
    assert (out / "lp_only.log").read_text(encoding="utf-8").strip() == str(hard)
    assert not list(out.glob("model*.lp*"))
    assert (out / "model_1.scales.json").is_file()
