# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solve the synthetic toy case with gtopt (needs ``GTOPT_BIN``).

Fixed head (a plain LP): the two-stage SDDP must converge with LB = UB,
and its value can never be below the wait-and-see value of the
monolithic run (each year with perfect foresight).
"""

from __future__ import annotations

import csv
import json
import os
import subprocess
from pathlib import Path

import pytest

from almeida2gtopt.convert import ConvertOptions, convert
from almeida2gtopt.reader import read_inflows, read_system

pytestmark = pytest.mark.integration

GTOPT_BIN = os.environ.get("GTOPT_BIN", "")
needs_gtopt = pytest.mark.skipif(
    not GTOPT_BIN or not Path(GTOPT_BIN).is_file(),
    reason="set GTOPT_BIN to a gtopt build",
)


def _solve(planning: dict, workdir: Path) -> Path:
    workdir.mkdir(parents=True, exist_ok=True)
    (workdir / "case.json").write_text(json.dumps(planning), encoding="utf-8")
    proc = subprocess.run(
        ["bash", "-c",
         (f'ulimit -c unlimited; exec "{GTOPT_BIN}" case.json --solver highs '
          "--set output_directory=out")],
        cwd=workdir, capture_output=True, text=True, timeout=600, check=False,
    )  # fmt: skip
    assert proc.returncode == 0, proc.stderr[-2000:]
    return workdir / "out"


@needs_gtopt
def test_toy_two_stage_vs_wait_and_see(toy_dir: Path) -> None:
    sysm = read_system(toy_dir / "TOY2.txt")
    hist = read_inflows(toy_dir / "inflows_TOY2.txt")
    base = {"head_model": "fixed", "spill_om_cost": 0.0, "sddp_convergence_tol": 1e-7}
    two = convert(sysm, hist, ConvertOptions(phases="two-stage", **base)).planning
    mono = convert(sysm, hist, ConvertOptions(method="monolithic", **base)).planning

    out = _solve(two, toy_dir / "two")
    status = json.loads((out / "solver_status.json").read_text(encoding="utf-8"))
    assert status["converged"]
    assert status["lower_bound"] == pytest.approx(status["upper_bound"], rel=1e-6)

    out = _solve(mono, toy_dir / "mono")
    with (out / "solution.csv").open(encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert all(r["status_name"] == "optimal" for r in rows)
    wait_and_see = sum(float(r["obj_value"]) for r in rows)  # probability-weighted
    assert status["upper_bound"] >= wait_and_see - 1e-6 * max(1.0, wait_and_see)


#: Expected thermal cost [USD/yr] of the fixed-head ``*_lp_*.json`` cases,
#: from the independent extensive-form LP
#: ``cases/bra_hydro_sse2/reference_nlp.py <SYS>.txt --head fixed``.
LP_REFERENCE_USD = {"sse2": 511.5697592, "ssp4": 195511.6467328}

CASES = Path(__file__).resolve().parents[3] / "cases"


@needs_gtopt
@pytest.mark.parametrize(
    ("system", "variant"),
    [("sse2", "lp_mono"), ("sse2", "lp_sddp"), ("ssp4", "lp_sddp")],
)
def test_case_vs_reference(tmp_path: Path, system: str, variant: str) -> None:
    case = CASES / f"bra_hydro_{system}" / f"bra_hydro_{system}_{variant}.json"
    out = _solve(json.loads(case.read_text(encoding="utf-8")), tmp_path)
    expected = LP_REFERENCE_USD[system]
    if variant == "lp_sddp":
        status = json.loads((out / "solver_status.json").read_text(encoding="utf-8"))
        assert status["converged"]
        assert status["lower_bound"] == pytest.approx(expected, rel=1e-6)
        assert status["upper_bound"] == pytest.approx(expected, rel=1e-6)
        return
    with (out / "solution.csv").open(encoding="utf-8") as fh:
        total = sum(float(r["obj_value"]) for r in csv.DictReader(fh))
    assert total == pytest.approx(expected, rel=1e-6)
