# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The result line of a check."""

from __future__ import annotations

from dataclasses import dataclass


@dataclass
class Finding:
    """A single check result."""

    check: str
    severity: str  # "CRITICAL", "WARNING", "INFO"
    message: str
