# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/n1_gate.py (skip N-1 tests on binaries without N-1)."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position
import n1_gate


def fake_gtopt(tmp_path: Path, schema: str, rc: int = 0) -> str:
    """An executable that prints ``schema`` for --json-schema options."""
    path = tmp_path / "gtopt"
    path.write_text(
        f"#!{sys.executable}\nimport sys\nprint({schema!r})\nsys.exit({rc})\n",
        encoding="utf-8",
    )
    path.chmod(0o755)
    return str(path)


def py(code: str) -> list[str]:
    return [sys.executable, "-c", code]


WITH = '{"properties": {"contingency_mode": {}}}'
WITHOUT = '{"properties": {"kirchhoff_mode": {}}}'


def test_skips_without_option(tmp_path: Path, capsys: pytest.CaptureFixture) -> None:
    gtopt = fake_gtopt(tmp_path, WITHOUT)
    assert n1_gate.main(["--gtopt", gtopt, "--", *py("raise SystemExit(3)")]) == 77
    assert "contingency_mode" in capsys.readouterr().out


def test_skips_when_binary_unusable(tmp_path: Path) -> None:
    assert n1_gate.main(["--gtopt", str(tmp_path / "none"), "--", "true"]) == 77
    broken = fake_gtopt(tmp_path, WITH, rc=2)
    assert n1_gate.main(["--gtopt", broken, "--", "true"]) == 77


def test_runs_command_and_returns_its_code(tmp_path: Path) -> None:
    gtopt = fake_gtopt(tmp_path, WITH)
    assert n1_gate.main(["--gtopt", gtopt, "--", *py("raise SystemExit(0)")]) == 0
    assert n1_gate.main(["--gtopt", gtopt, "--", *py("raise SystemExit(5)")]) == 5


def test_extra_required_token(tmp_path: Path) -> None:
    gtopt = fake_gtopt(tmp_path, WITH)
    args = [
        "--gtopt",
        gtopt,
        "--require",
        "contingency_mode",
        "--require",
        "contingency_tep",
        "--",
        "true",
    ]
    assert n1_gate.main(args) == 77


def test_expect_fail(tmp_path: Path) -> None:
    gtopt = fake_gtopt(tmp_path, WITH)
    out = tmp_path / "out"
    base = ["--gtopt", gtopt, "--expect", "fail", "--output-dir", str(out), "--"]
    assert n1_gate.main([*base, *py("raise SystemExit(1)")]) == 0
    # exit 0 and no solution.csv: not optimal -> expected failure seen
    assert n1_gate.main([*base, *py("pass")]) == 0
    out.mkdir()
    sol = out / "solution.csv"
    sol.write_text(
        "scene,phase,status,status_name,obj_value\n0,0,2,infeasible,0\n",
        encoding="utf-8",
    )
    assert n1_gate.main([*base, *py("pass")]) == 0
    sol.write_text(
        "scene,phase,status,status_name,obj_value\n0,0,0,optimal,1\n", encoding="utf-8"
    )
    assert n1_gate.main([*base, *py("pass")]) == 1
    assert n1_gate.solution_optimal(None) is False


def test_usage_errors(tmp_path: Path) -> None:
    gtopt = fake_gtopt(tmp_path, WITH)
    assert n1_gate.main(["--gtopt", gtopt]) == 2
    assert n1_gate.main(["--gtopt", gtopt, "--"]) == 2
