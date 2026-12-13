# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the osemosys2gtopt command line."""

from __future__ import annotations

import json
from pathlib import Path

import pandas as pd
import pytest

from osemosys2gtopt.__main__ import main

from .conftest import UTOPIA_TXT


def test_convert_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    if not UTOPIA_TXT.exists():
        pytest.skip("no UTOPIA data")
    out = tmp_path / "utopia_case"
    rc = main(
        [
            "convert",
            str(UTOPIA_TXT),
            "-o",
            str(out),
            "--no-reserve-margin",
            "--no-free-disposal",
            "--electric-fuel",
            "ELC",
            "--output-format",
            "parquet",
        ]
    )
    assert rc == 0
    case = json.loads((out / "utopia_case.json").read_text())
    assert case["system"]["name"] == "utopia_case"
    assert case["options"]["output_format"] == "parquet"
    assert "user_constraint_array" not in case["system"]
    assert str(out / "utopia_case.json") in capsys.readouterr().out


def test_convert_cli_penalty_and_dot_dir(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """--no-unmet-cost-cap keeps 99999; ``-o .`` names the case after the
    directory (it used to write ``.json``)."""
    if not UTOPIA_TXT.exists():
        pytest.skip("no UTOPIA data")
    case_dir = tmp_path / "dotcase"
    case_dir.mkdir()
    monkeypatch.chdir(case_dir)
    assert main(["convert", str(UTOPIA_TXT), "-o", ".", "--no-unmet-cost-cap"]) == 0
    case = json.loads((case_dir / "dotcase.json").read_text())
    procs = {p["name"]: p for p in case["system"]["carrier_process_array"]}
    assert procs["RHu"]["vcost"] == pytest.approx(99999 / 8760)
    assert (
        main(["convert", str(UTOPIA_TXT), "-o", ".", "--unmet-cost-factor", "1000"])
        == 0
    )
    case = json.loads((case_dir / "dotcase.json").read_text())
    procs = {p["name"]: p for p in case["system"]["carrier_process_array"]}
    assert procs["RHu"]["vcost"] * 8760 == pytest.approx(99999.0)  # cap above


def test_convert_cli_errors(tmp_path: Path) -> None:
    assert main(["convert", str(tmp_path / "missing.txt"), "-o", str(tmp_path)]) == 2
    bad = tmp_path / "two.txt"
    bad.write_text("set REGION := A B;\nset YEAR := 2000;\nend;\n")
    assert main(["-v", "convert", str(bad), "-o", str(tmp_path / "c")]) == 2


def test_compare_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    if not UTOPIA_TXT.exists():
        pytest.skip("no UTOPIA data")
    pd.DataFrame([{"scene": 0, "phase": 0, "status": 0, "obj_value": 1.0}]).to_csv(
        tmp_path / "solution.csv", index=False
    )
    # No result streams: an error (exit 2), never a table of zeros.
    rc = main(["compare", str(tmp_path), "--data", str(UTOPIA_TXT)])
    assert rc == 2
    # Streams present but empty: the values do not match UTOPIA (DIFF).
    cls = tmp_path / "CarrierProcess"
    cls.mkdir()
    for field in ("activity", "activity_2", "expmod", "capainst"):
        pd.DataFrame(columns=["scenario", "stage", "block", "uid", "value"]).to_csv(
            cls / f"{field}_sol_s0_p0.csv", index=False
        )
    rc = main(["compare", str(tmp_path), "--data", str(UTOPIA_TXT)])
    assert rc == 1
    out = capsys.readouterr().out
    assert "objective" in out
    assert "DIFF" in out
