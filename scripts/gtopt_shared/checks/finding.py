# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Finding record and severity shared by the gtopt check tools.

The Python counterpart of the C++ ``gtopt/validation/diagnostic.hpp``:
one :class:`Finding` per issue, tagged with the check that produced it.
``gtopt_check_json`` uses these classes directly; ``gtopt_check_output``
keeps its string severities (``"CRITICAL"`` / ``"WARNING"`` /
``"INFO"``), which :func:`severity_rank` and the report helpers accept
as well.
"""

from __future__ import annotations

from collections.abc import Callable, Iterable, Sequence
from dataclasses import dataclass
from enum import Enum
from typing import TypeVar


class Severity(Enum):
    """Severity levels of a finding (most severe first)."""

    CRITICAL = "CRITICAL"
    WARNING = "WARNING"
    NOTE = "NOTE"
    INFO = "INFO"


@dataclass
class Finding:
    """A single check finding."""

    check_id: str
    severity: Severity
    message: str
    action: str = ""


#: Rank of a severity (higher is worse); ``NOTE`` and ``INFO`` tie.
SEVERITY_RANK: dict[str, int] = {"INFO": 0, "NOTE": 0, "WARNING": 1, "CRITICAL": 2}


def severity_rank(severity: Severity | str) -> int:
    """Rank of *severity* (a :class:`Severity` or its name)."""
    name = severity.value if isinstance(severity, Severity) else severity
    return SEVERITY_RANK[name.upper()]


T = TypeVar("T")


def count_by_severity(
    findings: Iterable[T],
    severities: Sequence[str],
    severity_of: Callable[[T], str],
) -> dict[str, int]:
    """Number of findings per severity name, in *severities* order."""
    items = list(findings)
    return {sev: sum(1 for f in items if severity_of(f) == sev) for sev in severities}


def worst_by_check(
    findings: Iterable[T],
    check_of: Callable[[T], str],
    severity_of: Callable[[T], str],
    floor: str = "INFO",
) -> dict[str, str]:
    """Worst severity name per check id, in first-seen check order."""
    checks: dict[str, str] = {}
    for f in findings:
        check = check_of(f)
        worst = checks.get(check, floor)
        sev = severity_of(f)
        if severity_rank(sev) > severity_rank(worst):
            worst = sev
        checks[check] = worst
    return checks
