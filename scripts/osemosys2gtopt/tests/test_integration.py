# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solve the UTOPIA case with the gtopt binary and compare with OSeMOSYS.

Skipped when no binary is found (``GTOPT_BIN`` / build dirs).  Checks:

* the objective equals the OSeMOSYS reference 29446.86269 M$ (rtol 1e-6)
  with the capped unmet-service penalty (the case on disk), with the
  data's 99999 penalty (``unmet_cost_factor=None``), and with Parquet
  output: the cap does not move the optimum;
* ``osemosys2gtopt compare`` reports no DIFF row on the real (partitioned)
  output, CSV or Parquet.
"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path

import pytest

from gtopt_shared.gtopt_binary import find_gtopt_binary
from osemosys2gtopt import ConvertOptions, OsemosysData, convert
from osemosys2gtopt._results import (
    UTOPIA_OBJECTIVE,
    compare_tables,
    format_report,
    gtopt_tables,
)

from .conftest import CASE_DIR


def _solve(case_json: Path, out: Path, output_format: str = "csv") -> None:
    binary = find_gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    proc = subprocess.run(
        [
            str(binary),
            case_json.name,
            "--solver",
            "highs",
            "--set",
            f"output_directory={out}",
            "--set",
            f"output_format={output_format}",
        ],
        cwd=case_json.parent,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout[-4000:] + proc.stderr[-4000:]


def _check(out: Path, utopia: OsemosysData) -> None:
    tables = gtopt_tables(out, utopia)
    assert tables["objective"] == pytest.approx(UTOPIA_OBJECTIVE, rel=1e-6)
    rows = compare_tables(tables)
    bad = [r for r in rows if not r.ok(1e-3, 1e-4)]
    assert not bad, format_report(bad)


@pytest.mark.integration
@pytest.mark.parametrize("output_format", ["csv", "parquet"])
def test_utopia_case_matches_osemosys(
    tmp_path: Path, utopia: OsemosysData, output_format: str
) -> None:
    out = tmp_path / "output"
    _solve(CASE_DIR / "osemosys_utopia.json", out, output_format)
    _check(out, utopia)


@pytest.mark.integration
def test_penalty_cap_keeps_the_objective(tmp_path: Path, utopia: OsemosysData) -> None:
    """The data's 99999 penalty and the capped one give the same optimum."""
    raw = convert(
        utopia, ConvertOptions(name="osemosys_utopia", unmet_cost_factor=None)
    )
    case_json = tmp_path / "osemosys_utopia.json"
    case_json.write_text(json.dumps(raw, indent=1) + "\n", encoding="utf-8")
    out_raw = tmp_path / "raw"
    _solve(case_json, out_raw)
    out_capped = tmp_path / "capped"
    _solve(CASE_DIR / "osemosys_utopia.json", out_capped)
    obj_raw = gtopt_tables(out_raw, utopia)["objective"]
    obj_capped = gtopt_tables(out_capped, utopia)["objective"]
    assert obj_capped == pytest.approx(obj_raw, rel=1e-7)
    assert obj_capped == pytest.approx(UTOPIA_OBJECTIVE, rel=1e-6)
    activity = gtopt_tables(out_capped, utopia)["TotalTechnologyModelPeriodActivity"]
    for unmet in ("RHu", "RLu", "TXu"):
        assert activity[unmet] == pytest.approx(0.0, abs=1e-6)
