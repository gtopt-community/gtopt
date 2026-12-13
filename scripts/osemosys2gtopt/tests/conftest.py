# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures of the osemosys2gtopt tests: the UTOPIA case in cases/."""

from __future__ import annotations

from pathlib import Path

import pytest

from osemosys2gtopt import OsemosysData, read_data

CASE_DIR = Path(__file__).resolve().parents[3] / "cases" / "osemosys_utopia"
UTOPIA_TXT = CASE_DIR / "source" / "utopia.txt"
REFERENCE_DIR = CASE_DIR / "reference"


@pytest.fixture(scope="session")
def utopia() -> OsemosysData:
    """The parsed UTOPIA data file (Apache-2.0, OSeMOSYS_GNU_MathProg)."""
    if not UTOPIA_TXT.exists():
        pytest.skip(f"{UTOPIA_TXT} not in this checkout")
    return read_data(UTOPIA_TXT)
