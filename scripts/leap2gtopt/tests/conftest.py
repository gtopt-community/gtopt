# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared fixtures: the synthetic LEAP area in every layout."""

from __future__ import annotations

from pathlib import Path

import pytest

from leap2gtopt.tests import synthetic


@pytest.fixture(scope="session")
def area_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """A directory with the synthetic area in all layouts + a results export."""
    root = tmp_path_factory.mktemp("leap_area")
    synthetic.write_leap_export(root / "area.xlsx")
    synthetic.write_leap_export(root / "area_expr.xlsx", expressions=True)
    synthetic.write_pelp_layout(root / "pelp.xlsx")
    synthetic.write_csv_layout(root / "area.csv")
    exp = synthetic.expected_tj("Reference")
    totals: dict[tuple[int, str], float] = {}
    for (year, sector, _fuel), value in exp.items():
        totals[(year, sector)] = totals.get((year, sector), 0.0) + value
    synthetic.write_results_export(root / "results.xlsx", totals)
    return root
