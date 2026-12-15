#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Flag policy-dependent CMake in install(CODE) / install(SCRIPT).

The install(CODE ...) bodies and install(SCRIPT ...) files run inside the
generated ``cmake_install.cmake``, which has no ``cmake_minimum_required``
and so runs with every policy unset (OLD).  Operators that need a NEW
policy break there on the minimum CMake (3.31) even when a newer CMake
accepts them:

* ``IN_LIST``            CMP0057 -- use ``list(FIND ...)`` + ``EQUAL -1``
* ``if(TEST ...)``       CMP0064
* ``PATH_EQUAL``         CMP0139
* ``DEFINED CACHE{..}``  CMP0125-era syntax, not in OLD-policy scripts

Usage: check_install_code_policies.py [ROOT]   (exit 1 on findings)
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

BAD = (
    (re.compile(r"\bIN_LIST\b"), "IN_LIST (CMP0057): use list(FIND) + EQUAL -1"),
    (re.compile(r"\bif\s*\(\s*(NOT\s+)?TEST\b", re.IGNORECASE), "if(TEST) (CMP0064)"),
    (re.compile(r"\bPATH_EQUAL\b"), "PATH_EQUAL (CMP0139)"),
    (re.compile(r"\bDEFINED\s+CACHE\{"), "DEFINED CACHE{} (needs NEW policies)"),
)
SKIP_DIRS = {".git", "_deps", "node_modules", ".venv", "venv"}
INSTALL_RE = re.compile(r"\binstall\s*\(\s*(CODE|SCRIPT)\b", re.IGNORECASE)


def _string_arg(text: str, pos: int) -> tuple[str, int]:
    """The CMake argument starting at/after pos: quoted or bracket."""
    while pos < len(text) and text[pos].isspace():
        pos += 1
    if text.startswith('"', pos):
        i = pos + 1
        while i < len(text):
            if text[i] == "\\":
                i += 2
                continue
            if text[i] == '"':
                return text[pos + 1 : i], i + 1
            i += 1
        return text[pos + 1 :], len(text)
    m = re.match(r"\[(=*)\[", text[pos:])
    if m:
        close = "]" + m.group(1) + "]"
        end = text.find(close, pos + m.end())
        end = len(text) if end < 0 else end
        return text[pos + m.end() : end], end + len(close)
    m = re.match(r"[^\s)]+", text[pos:])
    if m:
        return m.group(0), pos + m.end()
    return "", pos


def _strip_comments(body: str) -> str:
    return "\n".join(line.split("#", 1)[0] for line in body.splitlines())


def check_text(text: str, where: str, base: Path) -> list[str]:
    """Findings for one CMake file's text."""
    out: list[str] = []
    for m in INSTALL_RE.finditer(text):
        kind = m.group(1).upper()
        body, _ = _string_arg(text, m.end())
        line = text.count("\n", 0, m.start()) + 1
        if kind == "SCRIPT":
            script = body.replace("${CMAKE_CURRENT_LIST_DIR}", str(base))
            script = script.replace("${CMAKE_CURRENT_SOURCE_DIR}", str(base))
            path = Path(script)
            if "$" in script or not path.is_file():
                continue
            body = path.read_text(encoding="utf-8", errors="replace")
            where_line = f"{where}:{line} -> {path}"
        else:
            where_line = f"{where}:{line}"
        code = _strip_comments(body)
        for rx, why in BAD:
            if rx.search(code):
                out.append(f"{where_line}: install({kind}) uses {why}")
    return out


def main(argv: list[str]) -> int:
    root = Path(argv[1] if len(argv) > 1 else Path(__file__).resolve().parents[1])
    findings: list[str] = []
    for path in sorted(root.rglob("*")):
        if path.name != "CMakeLists.txt" and path.suffix != ".cmake":
            continue
        if SKIP_DIRS & set(path.relative_to(root).parts):
            continue
        if any(p.startswith("build") for p in path.relative_to(root).parts):
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        findings += check_text(text, str(path.relative_to(root)), path.parent)
    for f in findings:
        print(f, file=sys.stderr)
    if findings:
        print(
            "check_install_code_policies: cmake_install.cmake runs without "
            "the project's policies (CMake 3.31 rejects these)",
            file=sys.stderr,
        )
        return 1
    print("check_install_code_policies: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
