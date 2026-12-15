# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the gtopt2pf command line."""

import json
import runpy
import shutil
import sys
from pathlib import Path

import pytest

from gtopt2pf.main import main, parse_block
from gtopt2pf.tests.dgs_parse import parse

CASES = Path(__file__).resolve().parents[3] / "cases"


def test_parse_block():
    assert parse_block("1,2,3") == (1, 2, 3)
    assert parse_block(" 5 ") == (None, None, 5)
    for bad in ("1,2", "a,b,c", ""):
        with pytest.raises(Exception, match="--block"):
            parse_block(bad)


def test_cli_with_solution(tmp_path, capsys):
    out = tmp_path / "ieee14.dgs"
    report = tmp_path / "rep" / "r.json"
    rc = main(
        [
            str(CASES / "ieee_14b" / "ieee_14b.json"),
            "-o",
            str(out),
            "--output-dir",
            str(CASES / "ieee_14b" / "output"),
            "--block",
            "1,1,3",
            "--default-kv",
            "138",
            "--frequency",
            "60",
            "--report",
            str(report),
        ]
    )
    assert rc == 0
    assert "14 buses, 20 lines" in capsys.readouterr().out
    p = parse(out.read_text(encoding="utf-8-sig"))
    assert p.version == "7.0"
    assert p.by_name("ElmSym")["g1"]["ip_ctrl"] == "1"
    data = json.loads(report.read_text())
    assert data["dgs_version"] == "7.0"
    assert data["classes"]["ElmTerm"] == 14
    assert data["operating_point"].endswith("block 3")


def test_cli_defaults_and_v5(tmp_path, monkeypatch):
    case = tmp_path / "ieee_9b.json"
    shutil.copy(CASES / "ieee_9b" / "ieee_9b.json", case)
    assert main([str(case), "--dgs-version", "5", "--skip-gen-type", "none"]) == 0
    text = (tmp_path / "ieee_9b.dgs").read_text(encoding="utf-8-sig")
    assert parse(text).version == "5.0"
    monkeypatch.setattr(
        sys, "argv", ["gtopt2pf", str(case), "-o", str(tmp_path / "m.dgs")]
    )
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt2pf", run_name="__main__")
    assert exc.value.code == 0
    assert (tmp_path / "m.dgs").exists()


@pytest.mark.parametrize(
    "extra",
    [
        ["--dgs-version", "9"],
        ["--block", "999"],
        ["--output-dir", "does-not-exist"],
    ],
)
def test_cli_errors(tmp_path, capsys, extra):
    case = CASES / "ieee_9b" / "ieee_9b.json"
    rc = main([str(case), "-o", str(tmp_path / "x.dgs"), *extra])
    assert rc == 1
    assert capsys.readouterr().err.startswith("gtopt2pf: ")


def test_cli_missing_case(tmp_path):
    assert main([str(tmp_path / "nope.json")]) == 1
