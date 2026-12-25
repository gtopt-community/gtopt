# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the no-spill-by-design table (``Reservoir.no_spill_reason``)."""

from __future__ import annotations

import csv
from pathlib import Path

import pytest

from gtopt_shared.hydro_network import (
    DEFAULT_NO_SPILL_BY_DESIGN_TABLE,
    load_no_spill_by_design,
)


def _write(path: Path, rows: list[list[str]]) -> Path:
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(["system", "reservoir", "reason", "source"])
        writer.writerows(rows)
    return path


def test_packaged_table_has_lago_laja() -> None:
    assert DEFAULT_NO_SPILL_BY_DESIGN_TABLE.is_file()
    table = load_no_spill_by_design("cen")
    assert set(table) == {"ELTORO"}
    assert table["ELTORO"].startswith("Lago Laja")
    assert load_no_spill_by_design("CEN ") == table
    assert not load_no_spill_by_design("aemo")


def test_system_filter_and_case(tmp_path: Path) -> None:
    path = _write(
        tmp_path / "t.csv",
        [
            ["cen", " eltoro ", " lake ", "s"],
            ["coes", "X", "other", "s"],
            ["cen", "", "no name row is skipped", "s"],
        ],
    )
    assert load_no_spill_by_design("cen", path) == {"ELTORO": "lake"}
    assert load_no_spill_by_design("coes", str(path)) == {"X": "other"}


def test_missing_reason_is_an_error(tmp_path: Path) -> None:
    path = _write(tmp_path / "t.csv", [["cen", "ELTORO", "  ", "s"]])
    with pytest.raises(ValueError, match="ELTORO has no reason"):
        load_no_spill_by_design("cen", path)
