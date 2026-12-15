# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: synthetic LEAP area -> gtopt case -> solve -> balance.

Needs a gtopt binary: set ``GTOPT_BIN`` (a build of master or the
installed one, ``GTOPT_BIN=~/.local/bin/gtopt``).
"""

from __future__ import annotations

import csv
import json
import os
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from leap2gtopt.balance import read_balance
from leap2gtopt.main import main
from leap2gtopt.tests import synthetic

pytestmark = pytest.mark.integration

GTOPT_BIN = os.environ.get("GTOPT_BIN", "")
needs_gtopt = pytest.mark.skipif(
    not GTOPT_BIN or not Path(GTOPT_BIN).is_file(),
    reason="set GTOPT_BIN to a gtopt binary",
)


def _solve(case: Path) -> None:
    proc = subprocess.run(
        ["bash", "-c", f'ulimit -c unlimited; exec "{GTOPT_BIN}" {case.name}.json'],
        cwd=case,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr[-2000:]
    with (case / "output" / "solution.csv").open(encoding="utf-8") as fh:
        row = next(csv.DictReader(fh))
    assert row["status_name"] == "optimal", row


@needs_gtopt
@pytest.mark.parametrize("scenario", ["Reference", "Policy"])
def test_synthetic_area_balance(area_dir: Path, tmp_path: Path, scenario: str) -> None:
    case = tmp_path / "syn"
    shape = tmp_path / "shape.json"
    shape.write_text(json.dumps(synthetic.LOAD_SHARE))
    rc = main(
        [
            "convert",
            str(area_dir / "area.xlsx"),
            "-o",
            str(case),
            "--scenario",
            scenario,
            "--load-shape",
            str(shape),
            "--no-expansion",
        ]
    )
    assert rc == 0
    _solve(case)
    bal = read_balance(case)
    exp = synthetic.expected_tj(scenario)
    tfc = bal[bal["flow"] == "TFC"].set_index(["year", "item", "carrier"])["value_tj"]
    for (year, sector, fuel), value in exp.items():
        assert tfc[(year, sector, fuel)] == pytest.approx(value, rel=1e-5), (
            year,
            sector,
            fuel,
        )
    assert bal[bal["flow"] == "UNMET"]["value_tj"].abs().sum() == pytest.approx(
        0.0, abs=1e-3
    )
    for year in synthetic.YEARS:
        yr = bal[bal["year"] == year]

        def total(carrier: str, flow: str, frame: pd.DataFrame = yr) -> float:
            sel = frame[(frame["carrier"] == carrier) & (frame["flow"] == flow)]
            return float(sel["value_tj"].sum())

        # Electricity: generation = final consumption (no losses at level 1).
        assert total("electricity", "TRANS_OUT") == pytest.approx(
            total("electricity", "TFC"), rel=1e-5
        )
        # Gas: supply = final consumption + power-plant input.
        assert total("natural_gas", "SUPPLY") == pytest.approx(
            total("natural_gas", "TFC") - total("natural_gas", "TRANS_IN"), rel=1e-5
        )
        assert total("natural_gas", "TRANS_IN") < 0.0
