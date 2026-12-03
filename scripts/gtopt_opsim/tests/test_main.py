# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line."""

from __future__ import annotations

import json
import runpy
import sys
from pathlib import Path

import pytest

from gtopt_opsim.main import main


def test_example_to_stdout_and_file(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main(["example"]) == 0
    data = json.loads(capsys.readouterr().out)
    assert data["engine"]["kind"] == "merit"
    out = tmp_path / "sc.json"
    assert main(["example", "-o", str(out)]) == 0
    assert json.loads(out.read_text(encoding="utf-8")) == data
    assert main(["example", "--match-case"]) == 0
    case = json.loads(capsys.readouterr().out)
    assert case["profiles"]["load_d2"]["kind"] == "points"


def test_run(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    sc = tmp_path / "sc.json"
    main(["example", "-o", str(sc)])
    out = tmp_path / "out"
    rc = main(
        [
            "run",
            str(sc),
            "-o",
            str(out),
            "--seed",
            "3",
            "--engine",
            "participation",
            "--set",
            "options.duration_s=600",
            "--set",
            "options.substep_s=0.5",
        ]
    )
    assert rc == 0
    assert "CPS1" in capsys.readouterr().out
    summary = json.loads((out / "summary.json").read_text(encoding="utf-8"))
    assert summary["engine"]["dispatch"]["calls"] == 2
    rc = main(
        [
            "run",
            str(sc),
            "-o",
            str(out),
            "-q",
            "--set",
            "options.duration_s=300",
            "--set",
            "options.substep_s=0.5",
        ]
    )
    assert rc == 0 and capsys.readouterr().out == ""


@pytest.mark.parametrize(
    "extra",
    [
        ["--set", "engine.kind=bogus"],
        ["--set", 'events=["1m trip nope"]'],
        ["--set", 'events=["xx trip coal"]'],
        ["--engine", "sced"],
        [
            "--engine",
            "sced",
            "--sced-case",
            "c.json",
            "--sced-upstream",
            "u",
            "--gtopt",
            "/nonexistent/gtopt",
            "--sced-solve-upstream",
        ],
    ],
)
def test_run_errors(tmp_path: Path, extra: list[str]) -> None:
    sc = tmp_path / "sc.json"
    main(["example", "-o", str(sc)])
    assert main(["run", str(sc), "-o", str(tmp_path / "o"), "-q", *extra]) == 1


def test_run_missing_files(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    assert main(["run", str(tmp_path / "none.json"), "-o", str(tmp_path)]) == 1
    bad = tmp_path / "bad.json"
    bad.write_text("{", encoding="utf-8")
    assert main(["run", str(bad), "-o", str(tmp_path)]) == 1
    sc = tmp_path / "sc.json"
    main(["example", "-o", str(sc)])
    monkeypatch.setenv("GTOPT_BIN", str(tmp_path / "missing"))
    monkeypatch.setenv("PATH", str(tmp_path))
    rc = main(
        [
            "run",
            str(sc),
            "-o",
            str(tmp_path / "o"),
            "--engine",
            "sced",
            "--sced-case",
            "c.json",
            "--sced-upstream",
            "u",
        ]
    )
    assert rc == 1


def test_module_entry(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(sys, "argv", ["gtopt_opsim", "example"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_opsim", run_name="__main__")
    assert exc.value.code == 0
    assert "units" in capsys.readouterr().out
