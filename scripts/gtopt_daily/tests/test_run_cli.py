# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily run``: the thin run_gtopt --stage wrapper (run_gtopt faked)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

import run_gtopt.main as run_main_mod
from gtopt_daily import main as daily_main


def _built(tmp_path: Path) -> Path:
    case = tmp_path / "case"
    case.mkdir()
    (case / "daily_x.json").write_text("{}", encoding="utf-8")
    (case / "daily_x.stage_sddp.json").write_text("{}", encoding="utf-8")
    (case / "daily_x_sanitized.json").write_text("{}", encoding="utf-8")
    (case / "daily_build_report.json").write_text(
        json.dumps({"case_json": "daily_x.json"}), encoding="utf-8"
    )
    return case


def test_case_json_resolution(tmp_path: Path) -> None:
    case = _built(tmp_path)
    assert daily_main.case_json(case) == case / "daily_x.json"
    assert daily_main.case_json(case / "daily_x.json") == case / "daily_x.json"
    (case / "daily_build_report.json").write_text("{}", encoding="utf-8")
    assert daily_main.case_json(case) == case / "daily_x.json"
    (case / "other.json").write_text("{}", encoding="utf-8")
    with pytest.raises(FileNotFoundError, match="one planning JSON"):
        daily_main.case_json(case)


def test_run_stage_argv(tmp_path: Path) -> None:
    case = _built(tmp_path)
    parser = daily_main.build_parser()
    args = parser.parse_args(
        [
            "run",
            str(case),
            "--stage",
            "mip",
            "--cuts-from",
            str(tmp_path / "r"),
            "--level",
            "L0_lp",
        ]
    )
    args.run_gtopt_args = ["--plain", "--", "--solver", "cplex"]
    assert daily_main.run_stage_argv(args) == [
        str(case / "daily_x.json"),
        "--stage",
        "mip",
        "--cuts-from",
        str(tmp_path / "r"),
        "--level",
        "L0_lp",
        "--plain",
        "--",
        "--solver",
        "cplex",
    ]
    args = parser.parse_args(["run", str(case)])
    assert daily_main.run_stage_argv(args) == [
        str(case / "daily_x.json"),
        "--stage",
        "all",
    ]


def test_cmd_run_passes_args_after_separator(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    case = _built(tmp_path)
    seen: list[list[str]] = []
    monkeypatch.setattr(run_main_mod, "main", seen.append)
    argv = ["run", str(case), "--stage", "mip", "--", "--plain", "--", "-s", "x"]
    assert daily_main.main(argv) == 0
    assert seen == [
        [str(case / "daily_x.json"), "--stage", "mip", "--plain", "--", "-s", "x"]
    ]


@pytest.mark.parametrize(
    ("code", "expected"), [(0, 0), (3, 3), (None, 0), ("boom", 1), ("none", 0)]
)
def test_cmd_run_exit_codes(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, code: object, expected: int
) -> None:
    case = _built(tmp_path)
    seen: list[list[str]] = []

    def _fake(argv: list[str]) -> None:
        seen.append(argv)
        if code != "none":
            raise SystemExit(code)

    monkeypatch.setattr(run_main_mod, "main", _fake)
    assert daily_main.main(["run", str(case), "--stage", "sddp"]) == expected
    assert seen == [[str(case / "daily_x.json"), "--stage", "sddp"]]
