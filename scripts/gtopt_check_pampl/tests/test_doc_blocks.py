# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""docs/user-constraints.md snippets vs ``check_linearity``.

Mirror of the C++ ``PAMPL doc code blocks all parse`` doctest
(test/source/test_pampl_doc_claims.cpp): a ```text block preceded by
``<!-- pampl-check: lines|blocks -->`` holds valid constraint expressions,
one marked ``rejected`` holds expressions gtopt rejects.  The Python
linearity check must agree with the C++ parser on both, so the two
implementations cannot drift apart on the documented forms.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_check_pampl._checks import check_linearity

DOC = Path(__file__).resolve().parents[3] / "docs" / "user-constraints.md"
MARKER = "<!-- pampl-check: "


def _blocks() -> list[tuple[str, int, str]]:
    """(mode, line, body) of every marked ```text block."""
    out: list[tuple[str, int, str]] = []
    lines = DOC.read_text(encoding="utf-8").splitlines()
    mode = ""
    idx = 0
    while idx < len(lines):
        line = lines[idx]
        if line.startswith(MARKER):
            mode = line[len(MARKER) :].split(" -->")[0]
        elif line.startswith("```") and mode:
            start = idx + 1
            idx += 1
            while not lines[idx].startswith("```"):
                idx += 1
            out.append((mode, start, "\n".join(lines[start:idx])))
            mode = ""
        elif line:
            mode = ""
        idx += 1
    return out


def _statements(mode: str, body: str) -> list[str]:
    if mode == "blocks":
        parts = body.split("\n\n")
    else:
        parts = body.splitlines()
    out = []
    for part in parts:
        kept = [ln for ln in part.splitlines() if not ln.lstrip().startswith("#")]
        text = "\n".join(kept).strip()
        if text:
            out.append(text)
    return out


CASES = [
    pytest.param(mode, stmt, id=f"L{line}-{n}")
    for mode, line, body in _blocks()
    for n, stmt in enumerate(_statements(mode, body))
]


def test_doc_has_marked_blocks() -> None:
    assert len(CASES) >= 40


@pytest.mark.parametrize(("mode", "stmt"), CASES)
def test_doc_snippet_agrees_with_cpp(mode: str, stmt: str) -> None:
    findings = check_linearity(f"constraint doc_snippet: {stmt};")
    if mode == "rejected":
        assert findings, "gtopt rejects this documented form"
    else:
        assert not findings, [f.message for f in findings]
