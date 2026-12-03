# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tiers 2 and 3: the whole workflow with the real gtopt binary.

* ``cases/unit_study_demo`` (public, synthetic): base -> 80 MW solar at b3
  -> cold + hot SDDP -> report.  Pins the cut-validity signature of a
  hot start from a base without the unit (LB > UB, prices biased up).
* a 5-year PLP case of the external case data (not distributed; path
  relative to ``$GTOPT_CASES_DIR``, overridable with
  ``GTOPT_UNIT_STUDY_PLP_CASE``): the same chain on a real system;
  skipped when the data are absent.  Heavy: run with
  ``-m integration`` on a host with the heavy lock.

Skipped when no gtopt binary is found (``GTOPT_BIN`` / build dirs).
"""

from __future__ import annotations

import os
from pathlib import Path

import pandas as pd
import pytest

from gtopt_shared.gtopt_binary import find_gtopt_binary
from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)
from gtopt_unit_study.main import main

REPO = Path(__file__).resolve().parents[3]
DEMO = REPO / "cases" / "unit_study_demo" / "unit_study_demo.json"
PLP_CASE = os.environ.get("GTOPT_UNIT_STUDY_PLP_CASE", "chile/medium_long_term/plp_5y")


def _binary() -> str:
    binary = find_gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    return str(binary)


def _solver_args() -> list[str]:
    solver = os.environ.get("GTOPT_SOLVER")
    return ["--solver", solver] if solver else []


@pytest.mark.integration
def test_demo_case_hot_vs_cold(tmp_path: Path) -> None:
    binary = _binary()
    w = tmp_path / "study"
    rc = main(
        [
            "run",
            str(DEMO),
            "-w",
            str(w),
            "--gtopt",
            binary,
            *_solver_args(),
            "--hot",
            "--kind",
            "solar",
            "--bus",
            "b3",
            "--capacity",
            "80",
            "--capex",
            "750000",
            "--fixed-om",
            "12000",
        ]
    )
    assert rc == 0
    rep = w / "NEW_SOLAR_b3_80MW" / "report"
    conv = pd.read_excel(rep / "unit_study.xlsx", sheet_name="convergence")
    by = conv.set_index("label")
    # the cold run converges to a valid gap; the unit lowers the cost
    assert abs(by.loc["cold", "gap"]) < 1e-3
    assert by.loc["cold", "upper_bound"] < by.loc["base", "upper_bound"]
    # base cuts overestimate the new system's future cost: LB > UB
    assert bool(by.loc["hot", "negative_gap"])
    assert by.loc["hot", "lower_bound"] > by.loc["cold", "upper_bound"]
    # ... and bias the prices up, while the policy cost barely moves
    cmp = pd.read_excel(rep / "unit_study.xlsx", sheet_name="policy_comparison")
    cmp = cmp.set_index("run")
    assert cmp.loc["hot", "capture_price"] > cmp.loc["cold", "capture_price"]
    ub_rel = by.loc["hot", "upper_bound"] / by.loc["cold", "upper_bound"] - 1.0
    assert abs(ub_rel) < 0.01
    tot = pd.read_excel(rep / "unit_study.xlsx", sheet_name="total")
    mean = tot[tot["statistic"] == "mean"].iloc[0]
    assert 0.1 < mean["capacity_factor"] < 0.5
    assert mean["revenue"] > 0.0


@pytest.mark.integration
def test_plp_case_new_solar(tmp_path: Path) -> None:
    case_dir = external_case_path(PLP_CASE)
    if case_dir is None:
        pytest.skip(missing_case_reason(PLP_CASE))
    binary = _binary()
    base_json = case_dir / "case" / "gtopt_case_5y.json"
    rc = main(
        [
            "run",
            str(base_json),
            "-w",
            str(tmp_path / "study"),
            "--gtopt",
            binary,
            *_solver_args(),
            "--set",
            "sddp_options.max_iterations=2",
            "--set",
            "sddp_options.num_apertures=3",
            "--kind",
            "solar",
            "--bus",
            "Polpaico220",
            "--capacity",
            "200",
        ]
    )
    assert rc == 0
    rep = tmp_path / "study" / "NEW_SOLAR_Polpaico220_200MW" / "report"
    tot = pd.read_excel(rep / "unit_study.xlsx", sheet_name="total")
    assert (tot["generation_gwh"] > 0).all()
    assert set(tot["statistic"]) == {"scenario", "mean", "P10", "P50", "P90"}
