# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared building blocks of the gtopt check tools.

- :mod:`.finding`  -- :class:`Severity`, :class:`Finding`, severity ranks,
  per-severity counts and per-check worst severity;
- :mod:`.registry` -- :class:`CheckSpec` / :class:`CheckRegistry` (ordered,
  cost class ``cheap`` / ``costly``, keyword arguments by need);
- :mod:`.report`   -- the plain ``[SEVERITY] message`` line and the JSON
  report writer;
- :mod:`.terminal` -- Rich tables, sections, finding / summary lines;
- :mod:`.colors`   -- plain ANSI helpers with a module-level colour flag.

``gtopt_check_json`` and ``gtopt_check_output`` are built on it; new check
tools import it instead of copying it.  See docs/validation-framework.md.
"""

from gtopt_shared.checks.finding import (
    SEVERITY_RANK,
    Finding,
    Severity,
    count_by_severity,
    severity_rank,
    worst_by_check,
)
from gtopt_shared.checks.registry import CHEAP, COSTLY, CheckRegistry, CheckSpec
from gtopt_shared.checks.report import (
    SEVERITY_COLORS,
    finding_line,
    json_report_text,
    write_json_report,
)

__all__ = [
    "CHEAP",
    "COSTLY",
    "SEVERITY_COLORS",
    "SEVERITY_RANK",
    "CheckRegistry",
    "CheckSpec",
    "Finding",
    "Severity",
    "count_by_severity",
    "finding_line",
    "json_report_text",
    "severity_rank",
    "worst_by_check",
    "write_json_report",
]
