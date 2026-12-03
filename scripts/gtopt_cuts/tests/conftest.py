# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared fixtures: the cross-language cut fixtures in test/fixtures/cuts."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

FIXTURES = Path(__file__).resolve().parents[3] / "test" / "fixtures" / "cuts"


@pytest.fixture(name="fixtures")
def fixtures_dir() -> Path:
    """Directory of the shared fixtures."""
    return FIXTURES


@pytest.fixture(name="expected")
def expected_values() -> dict[str, Any]:
    """Hashes both the C++ and the Python side must reproduce."""
    return json.loads((FIXTURES / "expected.json").read_text(encoding="utf-8"))
