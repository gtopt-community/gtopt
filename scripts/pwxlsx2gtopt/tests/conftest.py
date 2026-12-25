# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures of the pwxlsx2gtopt tests."""

from __future__ import annotations

from pathlib import Path

import pytest

from ._synthetic import GAMS_TEXT, make_workbook


@pytest.fixture
def workbook(tmp_path: Path) -> Path:
    """Path of a fresh synthetic workbook."""
    return make_workbook(tmp_path / "pw_test.xlsx")


@pytest.fixture
def gams_file(tmp_path: Path) -> Path:
    """Path of the synthetic GAMS data file."""
    path = tmp_path / "model.gms"
    path.write_text(GAMS_TEXT, encoding="latin-1")
    return path
