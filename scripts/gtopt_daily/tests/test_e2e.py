# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small end-to-end: synthetic base + PCP week -> case -> compiled gtopt.

Needs the compiled solver (``GTOPT_BIN``, pinned by ``scripts/conftest.py``)
and the HiGHS plugin; skipped otherwise.
"""

from __future__ import annotations

import csv
import os
import shutil
import subprocess
from datetime import date
from pathlib import Path

import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.tests.synth import write_base, write_pcp

DAY = date(2026, 1, 5)


def _gtopt() -> str | None:
    exe = os.environ.get("GTOPT_BIN") or shutil.which("gtopt")
    return exe if exe and Path(exe).exists() else None


@pytest.mark.integration
@pytest.mark.parametrize("base", ["plp", "pcp"])
def test_daily_case_solves_lp_then_week_mip(tmp_path: Path, base: str) -> None:
    exe = _gtopt()
    if exe is None:
        pytest.skip("compiled gtopt not available (GTOPT_BIN)")
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    case = tmp_path / "case"
    build_case(
        tmp_path / "base",
        case,
        DAY,
        tmp_path / "pcp",
        BuildOptions(lp_iterations=8, mip_iterations=2, emission_price=35.0, base=base),
    )
    out = tmp_path / "out"
    proc = subprocess.run(
        [exe, str(case / "daily_20260105.json"), "-d", str(out), "--solver", "highs"],
        capture_output=True,
        text=True,
        check=False,
    )
    if "No solver plugins" in proc.stderr + proc.stdout or "highs" in (
        proc.stderr.lower() if proc.returncode and "not found" in proc.stderr else ""
    ):
        pytest.skip("HiGHS plugin not available")
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    with (out / "solution.csv").open(encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert rows, "no solution rows"
    assert all(
        r["status"] in ("0", "optimal") or r.get("status_name") == "optimal"
        for r in rows
    )
    phase0 = [float(r["obj_value"]) for r in rows if r["phase"] in ("0", "1")]
    assert phase0 and all(v > 0 for v in phase0)
    cuts = list((out / "cuts").glob("*.parquet")) if (out / "cuts").exists() else []
    assert cuts, "the cascade wrote no cut file"
    if base == "plp":
        em = list(out.rglob("EmissionSource/emissions_sol*"))
        assert em, "no EmissionSource output with a carbon price"
