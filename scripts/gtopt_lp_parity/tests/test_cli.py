# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the command line and of the report writers."""

from __future__ import annotations

import csv
import json
import runpy
import sys
from pathlib import Path

import pytest

from gtopt_lp_parity import compare, main, render
from gtopt_lp_parity._output import CSV_FIELDS, csv_rows

from .conftest import GTOPT_LP, PLP_LP


def test_prints_the_tables(
    plp_lp: Path, gtopt_lp: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main([str(plp_lp), str(gtopt_lp)]) == 0
    out, err = capsys.readouterr()
    for title in (
        "Summary",
        "Columns by class",
        "Column bounds and coefficient ranges",
        "Rows by class",
        "Classes on one side only",
        "Unclassified names",
        "Notes",
        "Issues",
    ):
        assert f"{title}\n{'=' * len(title)}\n" in out
    assert "plp columns: 1 x zzN" in out
    assert "plp rows: 1 x gN_N zzN" in out
    assert "- gtopt only: row class turbine_conversion (1) -- PLP:" in out
    assert "- plp only: column class irrigation (4) -- PLP:" in out
    line = next(ln for ln in out.splitlines() if ln.startswith("generation "))
    assert line.split() == [
        *["generation", "3", "3", "+0", "3", "3", "2", "3", "+1", "6", "7"],
        "differs",
    ]
    lines = [ln for ln in out.splitlines() if ln.startswith("bus_angle ")]
    assert lines[1].split()[1:3] == ["1/1/1/0/0/0", "1/1/0/1/0/0"]
    assert "gtopt_lp_parity: issue: plp: only 96.30 % of the columns" in err


def test_strict_exit_code(plp_lp: Path, gtopt_lp: Path) -> None:
    args = [str(plp_lp), str(gtopt_lp), "--quiet"]
    assert main([*args, "--strict"]) == 1
    assert main([*args, "--strict", "--min-classified", "90"]) == 0


def test_strict_fails_on_a_binary_section(
    tmp_path: Path, plp_lp: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    gtopt = tmp_path / "mip.lp"
    gtopt.write_text(
        GTOPT_LP.replace("End", "Binary\n generator_generation_1_51_3_7\nEnd"),
        encoding="utf-8",
    )
    args = [str(plp_lp), str(gtopt), "-q", "--min-classified", "0"]
    assert main(args) == 0
    assert main([*args, "--strict"]) == 1
    out, err = capsys.readouterr()
    assert out == ""
    assert "gtopt: binary section with 1 entries" in err


def test_output_files(plp_lp: Path, gtopt_lp: Path, tmp_path: Path) -> None:
    out_json = tmp_path / "parity.json"
    out_csv = tmp_path / "parity.csv"
    out_md = tmp_path / "parity.md"
    args = [str(plp_lp), str(gtopt_lp), "-q"]
    args += ["--json", str(out_json), "--csv", str(out_csv), "--markdown", str(out_md)]
    assert main(args) == 0

    data = json.loads(out_json.read_text(encoding="utf-8"))
    assert data["plp"]["rows"] == 17
    assert data["gtopt"]["unclassified_rows"] == {}
    by_class = {(cls["kind"], cls["class"]): cls for cls in data["classes"]}
    assert by_class[("column", "generation")]["range_diffs"] == ["obj"]
    assert by_class[("column", "bus_angle")]["diff"]["free"] == -1
    assert not list(tmp_path.glob(".*.tmp"))  # atomic writers leave nothing
    assert {cls["class"] for cls in data["classes"]} >= {"generation", "kirchhoff"}

    with open(out_csv, encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert list(rows[0]) == CSV_FIELDS
    by_name = {(row["kind"], row["class"]): row for row in rows}
    gen = by_name[("column", "generation")]
    assert (gen["plp_count"], gen["gtopt_count"], gen["diff_active"]) == ("3", "3", "1")
    assert (gen["diff_boxed"], gen["diff_equal"], gen["range_diffs"]) == (
        "1",
        "",
        "obj",
    )
    balance = by_name[("row", "bus_balance")]
    assert (balance["diff_rhs_nonzero"], balance["diff_boxed"]) == ("-1", "")
    assert balance["range_diffs"] == "coef rhs"
    assert gen["plp_obj_max"] == "500.0"
    load = by_name[("column", "load")]
    assert (load["plp_count"], load["diff_count"], load["status"]) == (
        "",
        "",
        "gtopt_only",
    )
    assert "," in gen["note"]  # quoted by the csv module

    text = out_md.read_text(encoding="utf-8")
    assert text.startswith("# LP parity report\n")
    assert "## Rows by class\n" in text
    assert "| class " in text and "| ---" in text
    assert "- plp only: row class irrigation (1)" in text


def test_render_limit_and_no_findings(plp_lp: Path, gtopt_lp: Path) -> None:
    report = compare(plp_lp, gtopt_lp)
    report.plp.unclassified_columns = {"aN": 3, "bN": 2, "cN": 1}
    report.plp.unclassified_rows = {"": 2}
    text = render(report, limit=1)
    assert "plp columns: 3 x aN" in text
    assert "plp columns: 3 more in 2 other signatures (see --json)" in text
    assert "plp rows: 2 x (empty)" in text

    same = compare(gtopt_lp, gtopt_lp, left_dialect="gtopt")
    text = render(same)
    for title in ("Classes on one side only", "Unclassified names", "Issues"):
        assert f"{title}\n{'=' * len(title)}\nnone\n" in text
    assert len(csv_rows(same)) == len(same.classes)


def test_dialect_options(gtopt_lp: Path, capsys: pytest.CaptureFixture[str]) -> None:
    args = [str(gtopt_lp), str(gtopt_lp), "--left-dialect", "gtopt", "--strict"]
    assert main(args) == 0
    assert "differs" not in capsys.readouterr().out


def test_errors(
    plp_lp: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main([str(plp_lp), str(tmp_path / "missing.lp")]) == 2
    assert "gtopt_lp_parity: error:" in capsys.readouterr().err
    bad = tmp_path / "bad.lp"
    bad.write_text("not an LP file\n", encoding="utf-8")
    assert main([str(plp_lp), str(bad)]) == 2
    assert "text before the objective" in capsys.readouterr().err
    with pytest.raises(SystemExit) as exc:
        main([str(plp_lp)])
    assert exc.value.code == 2


def test_module_entry_point(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    plp = tmp_path / "a.lp"
    plp.write_text(PLP_LP, encoding="utf-8")
    gtopt = tmp_path / "b.lp"
    gtopt.write_text(GTOPT_LP, encoding="utf-8")
    monkeypatch.setattr(sys, "argv", ["gtopt_lp_parity", str(plp), str(gtopt), "-q"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_lp_parity", run_name="__main__")
    assert exc.value.code == 0
    assert capsys.readouterr().out == ""


def test_unwritable_output_is_an_error(
    plp_lp: Path, gtopt_lp: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    blocker = tmp_path / "file"
    blocker.write_text("x", encoding="utf-8")
    for option in ("--json", "--csv", "--markdown"):
        target = blocker / "sub" / "out"  # its parent is a regular file
        assert main([str(plp_lp), str(gtopt_lp), "-q", option, str(target)]) == 2
        assert "gtopt_lp_parity: error:" in capsys.readouterr().err


def test_missing_codec_module_is_an_error(
    plp_lp: Path,
    gtopt_lp: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    def no_zstd(*_args: object, **_kwargs: object) -> None:
        raise ImportError("zstandard package required for reading .zst files")

    # the package attribute ``main`` is the function, not the module
    monkeypatch.setattr(sys.modules["gtopt_lp_parity.main"], "compare", no_zstd)
    assert main([str(plp_lp), str(gtopt_lp)]) == 2
    assert "error: zstandard package required" in capsys.readouterr().err


def test_row_table_shows_ranged_rows_and_range_flags(
    plp_lp: Path, gtopt_lp: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main([str(plp_lp), str(gtopt_lp)]) == 0
    out = capsys.readouterr().out
    lines = [ln for ln in out.splitlines() if ln.startswith("bus_balance ")]
    cells = lines[0].split()
    assert cells[7:9] == ["2/0/0/0", "2/0/0/0"]  # E/L/G/R
    assert cells[-2:] == ["coef,rhs", "differs"]
    lines = [ln for ln in out.splitlines() if ln.startswith("battery_stage ")]
    assert lines[0].split()[-1] == "match"
    assert lines[1].split()[-1] == "="  # no range differs
    lines = [ln for ln in out.splitlines() if ln.startswith("load ")]
    assert lines[1].split()[-1] == "-"  # one side only
