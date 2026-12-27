# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Engine-side validation check — shells out to ``gtopt --check-options`` and
harvests the C++-side ``Validation: …`` warnings / errors as Findings.

This avoids re-implementing every C++ validator (`check_referential_integrity`,
`check_positivity`, `check_piecewise_feasibility`, `check_aperture_references`,
`check_completeness`, `check_scenario_probabilities`, …) in Python: instead
we ask the canonical authority — the gtopt engine itself — to validate the
case and surface its findings as `gtopt_check_json` `Finding`s.

Picks up *every* future C++ validator automatically with zero drift.
"""

from __future__ import annotations

import re
import subprocess
import tempfile
from pathlib import Path
from typing import Any

from gtopt_check_json._checks_common import Finding, Severity
from gtopt_shared.gtopt_binary import find_gtopt_binary


# ── Binary discovery: the shared, closed-by-default resolver ─────────────


def _find_gtopt_binary() -> str | None:
    """Locate the gtopt binary (:func:`gtopt_shared.gtopt_binary.find_gtopt_binary`).

    ``GTOPT_BIN``, this install, the checkout's build tree; never a bare
    ``PATH`` search. ``None`` if no binary is found.
    """
    return find_gtopt_binary()


# ── Output parsing ────────────────────────────────────────────────────────

# Matches a single `[ts] [warning] Validation: <msg>` or
#                  `[ts] [error]   Validation: <msg>` line written by
# `validate_planning.cpp` via `spdlog::warn("Validation: {}", …)` /
# `spdlog::error("Validation: {}", …)`.  We tolerate optional source-file
# prefix (`[file.cpp:LINE]`) inserted by some spdlog patterns.
_VALIDATION_RE = re.compile(
    r"\[(?P<level>warning|error)\]\s*"
    r"(?:\[[^\]]*\]\s*)?"
    r"Validation:\s*(?P<msg>.+?)\s*$"
)


# Matches a `[ts] [critical] <msg>` line: gtopt could not load the case
# (e.g. a strict-JSON type error) and stopped before any validation ran.
_CRITICAL_RE = re.compile(r"\[critical\]\s*(?:\[[^\]]*\]\s*)?(?P<msg>.+?)\s*$")


def _parse_log_lines(log_text: str) -> list[Finding]:
    """Convert ``Validation: …`` and ``[critical]`` lines of a gtopt log
    into Findings."""
    findings: list[Finding] = []
    for raw_line in log_text.splitlines():
        c = _CRITICAL_RE.search(raw_line)
        if c is not None:
            findings.append(
                Finding(
                    check_id="engine_validate",
                    severity=Severity.CRITICAL,
                    message=f"gtopt could not load the case: {c.group('msg')}",
                )
            )
            continue
        m = _VALIDATION_RE.search(raw_line)
        if m is None:
            continue
        level = m.group("level")
        msg = m.group("msg")
        sev = Severity.CRITICAL if level == "error" else Severity.WARNING
        findings.append(
            Finding(
                check_id="engine_validate",
                severity=sev,
                message=msg,
            )
        )
    return findings


# ── Check entry point ─────────────────────────────────────────────────────


def check_engine_validate(
    planning: dict[str, Any],
    json_paths: list[str] | None = None,
    base_dir: str = "",
) -> list[Finding]:
    """Run ``gtopt --check-options`` on the same JSON inputs and harvest
    the C++ ``Validation: …`` log lines as Findings.

    Parameters
    ----------
    planning
        The merged planning dict, read only for its user constraints — the
        gtopt binary parses the original JSON files directly so JSON-merge
        precedence is exactly what gtopt itself sees.
    json_paths
        Original JSON file paths the user passed to ``gtopt_check_json``.
    base_dir
        Case directory (unused for this check).
    """
    # Silence unused-parameter linters — kept in the signature for the
    # uniform check-function contract.
    _ = base_dir

    if not json_paths:
        return []

    binary = _find_gtopt_binary()
    if binary is None:
        return [
            Finding(
                check_id="engine_validate",
                severity=Severity.NOTE,
                message=(
                    "skipped: gtopt binary not found "
                    "(set GTOPT_BIN, add gtopt to PATH, or build the standalone)"
                ),
            )
        ]

    # --check-options parses the case, runs every input check (tables
    # included) and exits before any LP is built, so no time limit is
    # needed.  --output-directory + --log-directory point
    # both at a single tempdir we control, so the validation messages
    # land in `<tmpdir>/gtopt_*.log` (per the non-TTY logging convention).
    with tempfile.TemporaryDirectory(prefix="gtopt_check_lp_") as tmpdir:
        tmp = Path(tmpdir)
        cmd: list[str] = [
            binary,
            *json_paths,
            "--check-options",
            "--set",
            f"output_directory={tmp}",
            "--set",
            f"log_directory={tmp}",
        ]
        try:
            proc = subprocess.run(  # noqa: S603
                cmd,
                check=False,  # exit 2 on invalid input is expected
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except OSError as exc:
            # The binary exists but does not run: the case was not checked.
            return [
                Finding(
                    check_id="engine_validate",
                    severity=Severity.CRITICAL,
                    message=f"not checked: gtopt invocation failed: {exc}",
                )
            ]

        returncode = getattr(proc, "returncode", 0)
        log_files = sorted(tmp.glob("gtopt_*.log"))
        if not log_files:
            if returncode != 0:
                return [_exit_finding(returncode)]
            return [
                Finding(
                    check_id="engine_validate",
                    severity=Severity.WARNING,
                    message=(
                        "not checked: gtopt produced no log file "
                        f"(checked {tmp}); the binary may be older than "
                        "the per-run gtopt_N.log convention"
                    ),
                )
            ]

        log_text = log_files[-1].read_text(encoding="utf-8", errors="replace")

    findings = _parse_log_lines(log_text)
    if returncode != 0 and not any(f.severity == Severity.CRITICAL for f in findings):
        # gtopt failed without a message we recognise: never report a case
        # that does not load as clean.
        findings.append(_exit_finding(returncode))
    if _has_user_constraints(planning):
        findings.append(
            Finding(
                check_id="engine_validate",
                severity=Severity.NOTE,
                message=(
                    "the element names used by the user constraints are "
                    "resolved only when the LP is built (gtopt --lp-only)"
                ),
            )
        )
    return findings


def _has_user_constraints(planning: dict[str, Any]) -> bool:
    """True when the case has user constraints, inline or in PAMPL files."""
    system = planning.get("system") or {}
    return any(
        system.get(key)
        for key in (
            "user_constraint_array",
            "user_constraint_file",
            "user_constraint_files",
        )
    )


def _exit_finding(returncode: int) -> Finding:
    """CRITICAL finding for a gtopt run that ended with an unexpected code."""
    return Finding(
        check_id="engine_validate",
        severity=Severity.CRITICAL,
        message=(
            f"gtopt --check-options exited with code {returncode}: the case "
            "did not load, so the engine validation is not complete"
        ),
    )
