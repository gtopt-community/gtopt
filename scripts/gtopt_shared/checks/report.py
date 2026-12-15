# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Plain-text and JSON report helpers shared by the gtopt check tools."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

#: ANSI colour of each severity tag in the plain finding line.
SEVERITY_COLORS: dict[str, str] = {
    "CRITICAL": "\033[91m",
    "WARNING": "\033[93m",
    "NOTE": "\033[96m",
    "INFO": "\033[0m",
}
_RESET = "\033[0m"


def finding_line(severity: str, message: str, *, use_color: bool) -> str:
    """``  [SEVERITY] message`` with the tag padded to 8 columns."""
    if use_color:
        tag = f"{SEVERITY_COLORS.get(severity, '')}[{severity:8s}]{_RESET}"
    else:
        tag = f"[{severity:8s}]"
    return f"  {tag} {message}"


def json_report_text(data: Any) -> str:
    """The JSON report text of *data* (2-space indent, final newline)."""
    return json.dumps(data, indent=2) + "\n"


def write_json_report(path: Path, data: Any) -> None:
    """Write :func:`json_report_text` of *data* to *path* (UTF-8)."""
    path.write_text(json_report_text(data), encoding="utf-8")
