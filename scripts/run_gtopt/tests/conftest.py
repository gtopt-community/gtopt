# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared fixtures of the run_gtopt tests."""

import pytest
from run_gtopt.tui import term


@pytest.fixture(autouse=True)
def _default_ui_mode(monkeypatch: pytest.MonkeyPatch) -> None:
    """Start every test in ``auto``: ``main()`` sets a process-wide mode."""
    monkeypatch.setattr(term, "_ui_mode", "auto")
