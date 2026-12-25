# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Matrix table and JSON report of a solver-corpus run."""

from __future__ import annotations

import json
import platform
from collections import Counter
from pathlib import Path
from typing import Any

from ._corpus import RunResult

#: Exit code when every run is PASS / XFAIL / SKIP (and no XPASS under strict).
EXIT_OK = 0
#: Exit code on any FAIL (or XPASS under strict).
EXIT_FAIL = 1


def cell_text(result: RunResult) -> str:
    """Short matrix cell: ``ok``, ``FAIL crash``, ``XFAIL wrong_obj``, ..."""
    if result.verdict == "SKIP":
        text = "skip"
    elif result.verdict == "PASS":
        text = "ok"
    elif result.verdict == "XPASS":
        text = "XPASS (fixed?)"
    else:
        text = f"{result.verdict} {result.outcome}"
    if result.stalled:
        text += " +stall"
    return text


def matrix_rows(results: list[RunResult]) -> tuple[list[str], list[list[str]]]:
    """(header, rows) of the case x solver matrix."""
    solvers: list[str] = []
    cases: list[str] = []
    cells: dict[tuple[str, str], str] = {}
    for r in results:
        col = r.solver if r.path == "gtopt" else f"{r.solver}[native]"
        if col not in solvers:
            solvers.append(col)
        if r.case not in cases:
            cases.append(r.case)
        cells[(r.case, col)] = cell_text(r)
    header = ["case", *solvers]
    rows = [[c, *(cells.get((c, s), "-") for s in solvers)] for c in cases]
    return header, rows


def format_matrix(results: list[RunResult]) -> str:
    """Plain-text matrix, columns padded to their widest cell."""
    header, rows = matrix_rows(results)
    widths = [len(h) for h in header]
    for row in rows:
        widths = [max(w, len(c)) for w, c in zip(widths, row, strict=True)]
    lines = [
        "  ".join(h.ljust(w) for h, w in zip(header, widths, strict=True)),
        "  ".join("-" * w for w in widths),
    ]
    lines += [
        "  ".join(c.ljust(w) for c, w in zip(row, widths, strict=True)) for row in rows
    ]
    return "\n".join(lines)


def format_details(results: list[RunResult]) -> str:
    """One line per non-PASS run (why it failed / was skipped)."""
    lines: list[str] = []
    for r in results:
        if r.verdict == "PASS" and not r.stalled:
            continue
        obj = ""
        if r.objective is not None:
            obj = f" obj={r.objective:.10g}"
            if r.expected is not None:
                obj += f" ref={r.expected:.10g}"
            if r.rel_err is not None:
                obj += f" rel_err={r.rel_err:.2e}"
        ver = f" {r.solver_version}" if r.solver_version else ""
        issue = f" [{r.known_issue}]" if r.known_issue else ""
        why = f" -- {r.detail}" if r.detail else ""
        lines.append(
            f"{r.verdict:<5} {r.case} / {r.solver}{ver} ({r.path}): "
            f"{r.outcome}{obj} {r.wall_s:.1f}s{issue}{why}"
        )
    return "\n".join(lines)


def summary(results: list[RunResult]) -> dict[str, int]:
    """Count of results per verdict (every verdict present, maybe 0)."""
    counts = Counter(r.verdict for r in results)
    return {v: counts.get(v, 0) for v in ("PASS", "FAIL", "XFAIL", "XPASS", "SKIP")}


def exit_code(results: list[RunResult], *, strict_xpass: bool = True) -> int:
    """EXIT_FAIL on any FAIL, or on XPASS when *strict_xpass*."""
    counts = summary(results)
    if counts["FAIL"] or (strict_xpass and counts["XPASS"]):
        return EXIT_FAIL
    return EXIT_OK


def to_json(
    results: list[RunResult],
    *,
    gtopt_bin: str,
    versions: dict[str, str],
    corpus_dir: Path,
) -> dict[str, Any]:
    """The JSON report document."""
    return {
        "version": 1,
        "host": platform.node(),
        "gtopt_bin": gtopt_bin,
        "corpus_dir": str(corpus_dir),
        "solver_versions": dict(versions),
        "summary": summary(results),
        "results": [r.to_json() for r in results],
    }


def write_json(path: Path, document: dict[str, Any]) -> None:
    """Write *document* to *path* (pretty-printed)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(document, fh, indent=2)
        fh.write("\n")
