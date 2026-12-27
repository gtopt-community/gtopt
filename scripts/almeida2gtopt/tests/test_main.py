# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the ``almeida2gtopt`` command line."""

from __future__ import annotations

import json
import runpy
import sys
from pathlib import Path

import pytest

from almeida2gtopt.main import build_parser, default_inflow_file, main


def test_cli_writes_case_and_summary(
    toy_dir: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = toy_dir / "case" / "toy.json"
    summary = toy_dir / "case" / "summary.json"
    rc = main([str(toy_dir / "TOY2.txt"), "-o", str(out), "--summary", str(summary)])
    assert rc == 0
    assert "2 plants, 2 scenarios" in capsys.readouterr().out
    plan = json.loads(out.read_text(encoding="utf-8"))
    assert len(plan["simulation"]["phase_array"]) == 12
    data = json.loads(summary.read_text(encoding="utf-8"))
    assert data["legacy_profile"] is None and data["legacy_toggles"] == []
    assert data["inflow_file"] == "inflows_TOY2.txt"
    assert not (out.parent / "gtopt_case.cred.json").exists()


def test_cli_legacy_profile(toy_dir: Path) -> None:
    out = toy_dir / "two.json"
    summary = toy_dir / "two_summary.json"
    argv = [str(toy_dir / "TOY2.txt"), "-o", str(out), "--summary", str(summary),
            "--legacy-profile", "almeida", "-v"]  # fmt: skip
    assert main(argv) == 0
    plan = json.loads(out.read_text(encoding="utf-8"))
    assert len(plan["simulation"]["phase_array"]) == 2
    assert json.loads(summary.read_text(encoding="utf-8"))["legacy_toggles"] == [
        "phases=two-stage"
    ]
    # an explicit --phases wins over the profile
    assert main([*argv, "--phases", "monthly"]) == 0
    plan = json.loads(out.read_text(encoding="utf-8"))
    assert len(plan["simulation"]["phase_array"]) == 12


def test_cli_options_reach_the_case(toy_dir: Path) -> None:
    out = toy_dir / "m.json"
    argv = [str(toy_dir / "TOY2.txt"), "-i", str(toy_dir / "inflows_TOY2.txt"),
            "-o", str(out), "--method", "monolithic", "--head-model", "fixed",
            "--tailrace-flow", "qmax", "--inflow-kind", "incremental",
            "--negative-inflow", "clip", "--first-stage-inflow", "scenario",
            "--final-volume", "initial", "--start-month", "5",
            "--thermal-segments", "3", "--max-scenarios", "1",
            "--production-factor-mode", "fixed", "--qmax-unit", "m3s",
            "--scale-objective", "1", "--demand-fail-cost", "500",
            "--sddp-max-iterations", "7", "--sddp-convergence-tol", "0.01",
            "--output-format", "parquet", "--spill-om-cost", "0",
            "--name", "toy"]  # fmt: skip
    assert main(argv) == 0
    plan = json.loads(out.read_text(encoding="utf-8"))
    opts = plan["options"]
    assert opts["method"] == "monolithic"
    assert opts["model_options"]["demand_fail_cost"] == 500.0
    assert opts["model_options"]["spill_om_cost"] == 0.0
    assert opts["sddp_options"] == {
        "cut_sharing_mode": "none",
        "max_iterations": 7,
        "convergence_tol": 0.01,
    }
    assert plan["system"]["name"] == "toy"
    assert len(plan["simulation"]["scenario_array"]) == 1
    assert (
        sum(1 for g in plan["system"]["generator_array"] if "thermal" in g["name"]) == 3
    )


def test_cli_errors(tmp_path: Path, toy_dir: Path) -> None:
    assert main([str(tmp_path / "missing.txt"), "-o", str(tmp_path / "x.json")]) == 2
    bad = toy_dir / "BAD.txt"
    bad.write_text("nothing\n", encoding="utf-8")
    assert main([str(bad), "-i", str(toy_dir / "inflows_TOY2.txt"),
                 "-o", str(tmp_path / "x.json")]) == 2  # fmt: skip
    # a range error is an argparse error now (rc 2 naming the option)
    with pytest.raises(SystemExit) as exc:
        main([str(toy_dir / "TOY2.txt"), "-o", str(tmp_path / "x.json"),
              "--thermal-segments", "0"])  # fmt: skip
    assert exc.value.code == 2


@pytest.mark.parametrize(
    ("flag", "value"),
    [
        ("--start-month", "13"),
        ("--start-month", "0"),
        ("--thermal-segments", "0"),
        ("--max-scenarios", "0"),
        ("--scale-objective", "nan"),
        ("--scale-objective", "0"),
        ("--demand-fail-cost", "inf"),
        ("--demand-fail-cost", "-1"),
        ("--sddp-convergence-tol", "nan"),
        ("--sddp-max-iterations", "0"),
    ],
)
def test_check_options_rejects_out_of_range(
    flag: str, value: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options returned 0 for values the conversion
    rejects (or wrote as NaN): now rc 2 naming the option."""
    with pytest.raises(SystemExit) as exc:
        main(["SSE2.txt", "-o", "x.json", "--check-options", flag, value])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_shows_legacy_profile(
    capsys: pytest.CaptureFixture[str],
) -> None:
    """[regresión] --legacy-profile almeida: --check-options printed the
    pre-profile phases; it prints what the run uses, an explicit flag
    still wins."""
    with pytest.raises(SystemExit) as exc:
        main(["SSE2.txt", "-o", "x.json", "--legacy-profile", "almeida",
              "--check-options"])  # fmt: skip
    assert exc.value.code == 0
    opts = json.loads(capsys.readouterr().out)["options"]
    assert opts["phases"] == "two-stage"
    assert opts["legacy_toggles"] == ["phases=two-stage"]
    with pytest.raises(SystemExit):
        main(["SSE2.txt", "-o", "x.json", "--legacy-profile", "almeida",
              "--phases", "monthly", "--check-options"])  # fmt: skip
    assert json.loads(capsys.readouterr().out)["options"]["phases"] == "monthly"


def test_default_inflow_file(tmp_path: Path) -> None:
    (tmp_path / "inflows_SS2.txt").write_text("1\n", encoding="utf-8")
    assert default_inflow_file(tmp_path / "SSE2.txt").name == "inflows_SS2.txt"
    (tmp_path / "inflows_SUL7.txt").write_text("1\n", encoding="utf-8")
    assert default_inflow_file(tmp_path / "SUL7.txt").name == "inflows_SUL7.txt"
    assert default_inflow_file(tmp_path / "NONE.txt").name == "inflows_NONE.txt"


def test_help_and_module_entry(monkeypatch: pytest.MonkeyPatch) -> None:
    assert "almeida2gtopt" in build_parser().format_help()
    monkeypatch.setattr(sys, "argv", ["almeida2gtopt", "--version"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("almeida2gtopt", run_name="__main__")
    assert exc.value.code == 0
