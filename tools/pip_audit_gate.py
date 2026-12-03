#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Gate on ``pip-audit --format json`` reports: fail only on fixable advisories.

pip-audit exits non-zero on every known vulnerability, including those
for which no fixed release exists yet -- failing CI on those blocks
every change without anything to act on.  This gate reads one or more
JSON reports and

* fails (exit 1) when an advisory names a fixed version (upgrade the
  pin: ``tools/update_python_locks.sh --upgrade``);
* reports advisories without a fix as warnings (exit 0);
* fails (exit 2) when a report is missing or unreadable, so a pip-audit
  that crashed or could not reach the database never passes silently.

Findings are printed as GitHub Actions annotations and, when
``$GITHUB_STEP_SUMMARY`` is set, appended to the job summary as a table.

Usage::

    uvx pip-audit==2.10.1 --disable-pip --require-hashes -f json \\
        -o audit.json -r scripts/requirements-lock.txt || true
    python tools/pip_audit_gate.py audit.json [more.json ...]
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from collections.abc import Iterable, Sequence
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class Finding:
    """One advisory against one installed / pinned package."""

    report: str
    package: str
    version: str
    vuln_id: str
    fix_versions: tuple[str, ...]
    aliases: tuple[str, ...] = ()

    @property
    def fixable(self) -> bool:
        """True when a release fixing the advisory exists."""
        return bool(self.fix_versions)

    def label(self) -> str:
        """``id (alias, ...)`` for messages."""
        ids = ", ".join(self.aliases)
        return f"{self.vuln_id} ({ids})" if ids else self.vuln_id


class ReportError(ValueError):
    """A report file is missing or not a pip-audit JSON report."""


def load_findings(path: Path) -> list[Finding]:
    """Parse one ``pip-audit -f json`` report."""
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError as exc:
        raise ReportError(f"{path}: report not found (did pip-audit run?)") from exc
    except (OSError, json.JSONDecodeError) as exc:
        raise ReportError(f"{path}: unreadable report: {exc}") from exc
    deps = data.get("dependencies") if isinstance(data, dict) else None
    if not isinstance(deps, list):
        raise ReportError(f"{path}: no 'dependencies' list (not a pip-audit report)")
    out: list[Finding] = []
    for dep in deps:
        for vuln in dep.get("vulns") or ():
            out.append(
                Finding(
                    report=str(path),
                    package=str(dep.get("name", "?")),
                    version=str(dep.get("version", "?")),
                    vuln_id=str(vuln.get("id", "?")),
                    fix_versions=tuple(str(v) for v in vuln.get("fix_versions") or ()),
                    aliases=tuple(str(a) for a in vuln.get("aliases") or ()),
                )
            )
    return out


def _summary_table(findings: Iterable[Finding]) -> str:
    rows = [
        "| package | version | advisory | fixed in | action |",
        "|---|---|---|---|---|",
    ]
    for f in findings:
        fixed = ", ".join(f.fix_versions) or "no fix yet"
        action = "**upgrade**" if f.fixable else "watch"
        rows.append(f"| {f.package} | {f.version} | {f.label()} | {fixed} | {action} |")
    return "\n".join(rows)


def gate(paths: Sequence[Path], summary: Path | None = None) -> int:
    """Print the findings of *paths*; return the exit status (see module doc)."""
    findings: list[Finding] = []
    errors: list[str] = []
    for path in paths:
        try:
            findings.extend(load_findings(path))
        except ReportError as exc:
            errors.append(str(exc))
    for msg in errors:
        print(f"::error::pip-audit: {msg}")
    fixable = [f for f in findings if f.fixable]
    for f in findings:
        level = "error" if f.fixable else "warning"
        fix = (
            f"fixed in {', '.join(f.fix_versions)}"
            if f.fixable
            else "no fixed release yet"
        )
        print(
            f"::{level}::pip-audit: {f.package} {f.version}: {f.label()} -- "
            f"{fix} [{f.report}]"
        )
    if summary is not None:
        with summary.open("a", encoding="utf-8") as fh:
            fh.write("### pip-audit\n\n")
            if errors:
                fh.write("".join(f"- error: {e}\n" for e in errors) + "\n")
            if findings:
                fh.write(_summary_table(findings) + "\n\n")
            elif not errors:
                fh.write("No known vulnerabilities in the audited packages.\n\n")
    n_watch = len(findings) - len(fixable)
    print(
        f"pip-audit gate: {len(fixable)} fixable, {n_watch} without a fix, "
        f"{len(errors)} report error(s)"
    )
    if errors:
        return 2
    return 1 if fixable else 0


def main(argv: Sequence[str] | None = None) -> int:
    """Command-line entry point."""
    p = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0])
    p.add_argument("reports", nargs="+", type=Path, help="pip-audit JSON reports")
    p.add_argument(
        "--summary",
        type=Path,
        default=None,
        help="Markdown summary file (default: $GITHUB_STEP_SUMMARY when set)",
    )
    args = p.parse_args(argv)
    summary = args.summary
    if summary is None and os.environ.get("GITHUB_STEP_SUMMARY"):
        summary = Path(os.environ["GITHUB_STEP_SUMMARY"])
    return gate(args.reports, summary)


if __name__ == "__main__":
    sys.exit(main())
