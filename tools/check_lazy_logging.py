#!/usr/bin/env python3
"""Keep gtopt's log calls lazy: no string built for a line that is dropped.

``include/gtopt/logging.hpp`` makes every ``SPDLOG_<LEVEL>`` macro (and
``GTOPT_LOG(level, ...)``) check the logger level BEFORE its arguments
are evaluated.  spdlog's functions (``spdlog::debug(fmt, args...)``) and
its stock macros check the level before FORMATTING, but the arguments
(a ``std::format``, ``as_label``, ``to_string``, a name lookup) are
evaluated on every call, also when the line is dropped.  This check
scans ``source/``, ``include/``, ``standalone/`` and ``plugins/`` (C++,
comments ignored, every call parsed with its full, multi-line argument
list) for:

* ``direct-call``: ``spdlog::trace/debug/info/warn/error/critical/log(``
  -- use ``SPDLOG_<LEVEL>(...)`` / ``GTOPT_LOG(level, ...)``;
* ``spdlog-include``: ``#include <spdlog/spdlog.h>`` -- include
  ``<gtopt/logging.hpp>`` (the lazy macros and the one compile-time
  level, CMake option ``GTOPT_LOG_ACTIVE_LEVEL``);
* ``preformatted``: a log call whose message is itself built by
  ``std::format`` / ``std::vformat`` / ``to_string`` / ``as_label`` --
  pass the format string and the raw values;
* ``eager-arg``: ``std::format`` / ``std::vformat`` / ``as_label`` /
  ``to_string`` among the arguments -- pass the raw values (spdlog
  formats them lazily); a computed value goes under
  ``if (gtopt::log_enabled(spdlog::level::X))``.

``tools/lazy_logging_allow.txt`` tolerates ``eager-arg`` findings, per
file: ``path | count | reason``.  A file with more findings than its
count fails; on a full-tree run an entry whose count is now too high (or
whose file has none) is stale and fails too, so the list only shrinks.
Exit 0 = clean, 1 = violations.

Usage: ``python3 tools/check_lazy_logging.py [FILES...]`` (no files: the
whole tree).
"""

from __future__ import annotations

import re
import subprocess
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

CPP_DIRS = ("source", "include", "standalone", "plugins")
CPP_EXTS = (".cpp", ".hpp", ".h", ".cc")
ALLOW_FILE = "tools/lazy_logging_allow.txt"
# The header that defines the lazy macros includes spdlog itself.
LOGGING_HEADER = "include/gtopt/logging.hpp"

LEVELS = "trace|debug|info|warn|error|critical"
DIRECT_RE = re.compile(rf"(?<![\w:])(?:::)?spdlog::({LEVELS}|log)\s*\(")
MACRO_RE = re.compile(
    r"(?<![\w])(SPDLOG_(?:TRACE|DEBUG|INFO|WARN|ERROR|CRITICAL)|GTOPT_LOG)\s*\("
)
INCLUDE_RE = re.compile(r"^[ \t]*#[ \t]*include[ \t]*<spdlog/spdlog\.h>", re.MULTILINE)
EAGER_RE = re.compile(
    r"\bstd::v?format\s*\(|(?<![\w])as_label\s*\(|(?<![\w])(?:std::)?to_string\s*\("
)
_RAW_OPEN = re.compile(r'R"([^(\s\\]{0,16})\(')


@dataclass(frozen=True)
class Finding:
    """One violation."""

    path: str
    line: int
    rule_id: str
    what: str

    def __str__(self) -> str:
        return f"{self.path}:{self.line}: [{self.rule_id}] {self.what}"


def _blank(out: list[str], begin: int, end: int, fill: str) -> None:
    """Overwrite ``out[begin:end]`` with ``fill``, keeping newlines."""
    for k in range(begin, min(end, len(out))):
        if out[k] != "\n":
            out[k] = fill


def _skip_literal(src: str, out: list[str], i: int) -> int:
    """Mask the comment / literal starting at ``i``; its end, or -1."""
    n = len(src)
    if src.startswith("//", i) or src.startswith("/*", i):
        line = src[i + 1] == "/"
        j = src.find("\n" if line else "*/", i + 2)
        j = n if j < 0 else (j if line else j + 2)
        _blank(out, i, j, " ")
        return j
    prev = src[i - 1] if i else ""
    if src[i] == "R" and not (prev.isalnum() or prev == "_"):
        m = _RAW_OPEN.match(src, i)
        if m:
            close = ")" + m.group(1) + '"'
            end = src.find(close, m.end())
            end = n if end < 0 else end
            _blank(out, m.end(), end, "x")
            return end + len(close)
    if src[i] in "\"'" and not (src[i] == "'" and prev.isalnum()):
        j = i + 1  # (a ' after a digit is a separator: 1'000)
        while j < n and src[j] not in (src[i], "\n"):
            j += 2 if src[j] == "\\" else 1
        _blank(out, i + 1, j, "x")
        return j + 1
    return -1


def mask_cpp(src: str) -> str:
    """Blank comments and the contents of string / char literals.

    Offsets and newlines are kept, so positions map back to ``src``;
    quotes stay, so a literal is still recognisable as one.
    """
    out = list(src)
    i = 0
    while i < len(src):
        nxt = _skip_literal(src, out, i)
        i = nxt if nxt >= 0 else i + 1
    return "".join(out)


def _close_paren(masked: str, start: int) -> int:
    """Index just past the ``)`` that closes the ``(`` before ``start``."""
    depth, i, n = 1, start, len(masked)
    while i < n and depth:
        ch = masked[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        i += 1
    return i


def _split_args(masked: str) -> list[str]:
    """Top-level comma split of a (masked) argument list."""
    parts, depth, begin = [], 0, 0
    for k, ch in enumerate(masked):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(masked[begin:k])
            begin = k + 1
    parts.append(masked[begin:])
    return parts


def _is_directive(masked: str, pos: int) -> bool:
    line_start = masked.rfind("\n", 0, pos) + 1
    return masked[line_start:pos].lstrip().startswith("#")


def scan_text(path: str, src: str) -> list[Finding]:
    """Every finding of one C++ source text."""
    masked = mask_cpp(src)
    findings: list[Finding] = []

    def line_of(pos: int) -> int:
        return src.count("\n", 0, pos) + 1

    if path != LOGGING_HEADER:
        for m in INCLUDE_RE.finditer(masked):
            findings.append(
                Finding(
                    path,
                    line_of(m.start()),
                    "spdlog-include",
                    "include <gtopt/logging.hpp>, not <spdlog/spdlog.h>",
                )
            )
    for m in DIRECT_RE.finditer(masked):
        if _is_directive(masked, m.start()):
            continue
        name = m.group(1)
        hint = "GTOPT_LOG(level, ...)" if name == "log" else f"SPDLOG_{name.upper()}"
        findings.append(
            Finding(
                path,
                line_of(m.start()),
                "direct-call",
                f"spdlog::{name}( evaluates its arguments at any level; use {hint}",
            )
        )
    for m in list(DIRECT_RE.finditer(masked)) + list(MACRO_RE.finditer(masked)):
        if _is_directive(masked, m.start()):
            continue
        end = _close_paren(masked, m.end())
        args = _split_args(masked[m.end() : end - 1])
        if m.group(1) == "GTOPT_LOG" or m.group(1) == "log":
            args = args[1:]  # the level
        if not args:
            continue
        if EAGER_RE.search(args[0]):
            findings.append(
                Finding(
                    path,
                    line_of(m.start()),
                    "preformatted",
                    "message pre-built by std::format / to_string / as_label; "
                    "pass the format string and the values",
                )
            )
        for arg in args[1:]:
            if EAGER_RE.search(arg):
                findings.append(
                    Finding(
                        path,
                        line_of(m.start()),
                        "eager-arg",
                        "std::format / as_label / to_string in a log argument; "
                        "pass the raw value",
                    )
                )
                break
    return sorted(findings, key=lambda f: (f.line, f.rule_id))


def load_allow(root: Path) -> tuple[dict[str, int], list[str]]:
    """``path -> tolerated eager-arg count`` plus format errors."""
    allow: dict[str, int] = {}
    errors: list[str] = []
    allow_path = root / ALLOW_FILE
    if not allow_path.is_file():
        return allow, errors
    for num, raw in enumerate(allow_path.read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        fields = [f.strip() for f in line.split("|")]
        if len(fields) != 3 or not fields[2] or not fields[1].isdigit():
            errors.append(
                f"{ALLOW_FILE}:{num}: expected 'path | count | reason': {raw!r}"
            )
            continue
        allow[fields[0]] = int(fields[1])
    return allow, errors


def _tree_files(root: Path) -> list[str]:
    try:
        out = subprocess.run(
            ["git", "ls-files", "--", *CPP_DIRS],
            cwd=root,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.splitlines()
    except (OSError, subprocess.CalledProcessError):
        out = [
            str(p.relative_to(root))
            for d in CPP_DIRS
            for p in (root / d).rglob("*")
            if p.is_file()
        ]
    return sorted(f for f in out if f.endswith(CPP_EXTS))


def _in_scope(rel: str) -> bool:
    return rel.startswith(tuple(d + "/" for d in CPP_DIRS)) and rel.endswith(CPP_EXTS)


def check(root: Path, files: list[str] | None) -> list[str]:
    """All error lines for ``files`` (None = the whole tree)."""
    full = files is None
    rels = _tree_files(root) if files is None else [f for f in files if _in_scope(f)]
    allow, errors = load_allow(root)
    eager: Counter[str] = Counter()
    for rel in rels:
        path = root / rel
        if not path.is_file():
            continue
        found = scan_text(rel, path.read_text(errors="replace"))
        rel_eager = [f for f in found if f.rule_id == "eager-arg"]
        eager[rel] = len(rel_eager)
        errors.extend(str(f) for f in found if f.rule_id != "eager-arg")
        if len(rel_eager) > allow.get(rel, 0):
            errors.extend(str(f) for f in rel_eager)
            errors.append(
                f"{rel}: {len(rel_eager)} eager-arg finding(s), "
                f"{allow.get(rel, 0)} allowed in {ALLOW_FILE}"
            )
    if full:
        for rel, count in sorted(allow.items()):
            if eager.get(rel, 0) < count:
                errors.append(
                    f"{ALLOW_FILE}: stale entry {rel} (allows {count}, "
                    f"found {eager.get(rel, 0)}): lower or remove it"
                )
    return errors


def main(argv: list[str]) -> int:
    root = Path(__file__).resolve().parent.parent
    files: list[str] = []
    for arg in argv:
        resolved = Path(arg).resolve()
        if resolved.is_relative_to(root):
            files.append(str(resolved.relative_to(root)))
    # No files, or the allow list itself changed: the whole tree.
    full = not argv or ALLOW_FILE in files
    errors = check(root, None if full else files)
    for e in errors:
        print(e)
    if errors:
        print(
            f"\n{len(errors)} lazy-logging violation(s); see "
            "include/gtopt/logging.hpp and tools/check_lazy_logging.py",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
