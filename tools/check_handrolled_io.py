#!/usr/bin/env python3
"""Refuse hand-rolled JSON and CSV reading or writing.

gtopt reads and writes JSON and CSV through libraries only:

* C++: daw_json_link (a struct + ``json_data_contract``, see
  ``include/gtopt/json/``) for JSON; Apache Arrow (``arrow::csv``, the
  ``CsvTable`` helpers of ``include/gtopt/csv_table_writer.hpp``) for CSV;
* Python: ``json``, ``csv``, pyarrow / pandas.

Never ``std::format`` / string appends into ``{"key": ...}``, hand
escaping of quotes, ``getline`` + split, ``<<`` / ``+=`` with commas,
``split(',')`` on a CSV line, ``','.join`` into a file, or a regex on a
JSON key.  This check finds those patterns:

* C++ (``source/``, ``include/``, ``standalone/``, ``plugins/``; comments
  ignored, string literals scanned): an escaped JSON member name
  (``"\\"key\\": "``), a raw string holding one (``R"({"key": ...})"``),
  a format string opening an object (``"{{\\"``), hand JSON escaping
  (``"\\\\\\""``), a ``find`` on a quoted key, a comma streamed / appended
  as a CSV separator (``<< ','``, ``+= ','``, ``push_back(',')``), a
  ``"{},{}"`` format, ``getline`` / ``split`` on ``','``;
* Python (``scripts/``, ``guiservice/``, ``tools/``, ``integration_test/``;
  tests excluded; ``#`` comments ignored): ``split(',')`` on a line /
  row / header, ``readline().split(',')``, a ``write`` of a
  ``','.join(...)`` or of an f-string / literal holding comma-separated
  fields and a newline, JSON text built by an f-string or concatenation
  (``f'{{"key": ...'``, ``'{"key": ' + ...``), hand JSON escaping
  (``.replace('"', '\\\\"')``), a regex on a JSON key.

Code that must stay (an RFC 8785 canonical form, a native fixed-width
format, a signed byte layout with committed vectors, conversions still
to be done) is listed in ``tools/handrolled_io_allow.txt``: one path per
line with ``|`` and the reason.  An entry without a reason, or (on a
full-tree run) one whose file no longer has a finding, is an error.
Exit 0 = clean, 1 = violations.

Usage: ``python3 tools/check_handrolled_io.py [FILES...]`` (no files:
the whole tree).
"""

from __future__ import annotations

import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import NamedTuple

CPP_DIRS = ("source", "include", "standalone", "plugins")
CPP_EXTS = (".cpp", ".hpp", ".h", ".cc")
PY_DIRS = ("scripts", "guiservice", "tools", "integration_test")
ALLOW_FILE = "tools/handrolled_io_allow.txt"

# This checker and its tests hold every pattern on purpose.
SELF = frozenset({"tools/check_handrolled_io.py", "tools/test_check_handrolled_io.py"})


class Rule(NamedTuple):
    """One pattern and what it means."""

    rule_id: str
    pattern: re.Pattern[str]
    what: str


CPP_RULES: tuple[Rule, ...] = (
    Rule(
        "cpp-json-key",
        re.compile(r'\\"[A-Za-z_$][\w$.-]*\\"\s*:'),
        "JSON member name in a string literal (JSON built by hand)",
    ),
    Rule(
        "cpp-json-raw",
        re.compile(r'R"\([^)\n]*"[A-Za-z_$][\w$.-]*"\s*:'),
        "JSON member name in a raw string (JSON built by hand)",
    ),
    Rule(
        "cpp-json-object",
        re.compile(r'\{\{\\"|"\{\{"'),
        "format string opening a JSON object",
    ),
    Rule(
        "cpp-json-escape",
        re.compile(r'"\\\\\\""'),
        "hand-written JSON escaping of a quote",
    ),
    Rule(
        "cpp-json-find",
        re.compile(r'\bfind\s*\(\s*"\\"'),
        "JSON read by searching for a quoted key",
    ),
    Rule(
        "cpp-csv-sep",
        re.compile(
            r"""<<\s*['"],['"]|\+=\s*['"],['"]|push_back\s*\(\s*','\s*\)"""
            r"""|"\{\},\{\}"""
        ),
        "comma written as a CSV separator",
    ),
    Rule(
        "cpp-csv-split",
        re.compile(r"""\b(?:getline|split)\s*\([^;\n]*,\s*','\s*\)"""),
        "CSV line split by hand",
    ),
)

_PY_LINE = r"(?:line|ln|row|header|hdr|head|record|rec|sol)\w*"
PY_RULES: tuple[Rule, ...] = (
    Rule(
        "py-csv-split",
        re.compile(
            rf"""\b{_PY_LINE}(?:\[[^\]\n]*\])?(?:\.(?:strip|rstrip|lstrip)"""
            r"""\([^)\n]*\))*\.split\(\s*['"][,;]['"]"""
            r"""|readline\(\)[^\n]*\.split\(\s*['"][,;]['"]"""
            r"""|\blines?\[[^\]\n]+\]\.split\(\s*['"][,;]['"]"""
        ),
        "CSV line split by hand (use csv.reader / csv.DictReader)",
    ),
    Rule(
        "py-csv-join-write",
        re.compile(r"""\.write\([^\n]*['"][,;]['"]\s*\.join\("""),
        "CSV row joined by hand into a file (use csv.writer)",
    ),
    Rule(
        "py-csv-fwrite",
        re.compile(
            r"""\.write\(\s*f?(['"])[^'"\n]*(?:\}|\w|")\s*,\s*(?:\{|\w|")"""
            r"""[^'"\n]*\\n\1"""
        ),
        "CSV row written as a string with commas (use csv.writer)",
    ),
    Rule(
        "py-json-fstring",
        re.compile(r"""f(['"])\{\{\s*\\?"[\w$.-]+\\?"\s*:"""),
        "JSON object built by an f-string (use json.dumps)",
    ),
    Rule(
        "py-json-concat",
        re.compile(r"""(['"])\{\s*"[\w$.-]+"\s*:\s*\1\s*\+"""),
        "JSON object built by concatenation (use json.dumps)",
    ),
    Rule(
        "py-json-escape",
        re.compile(r"""\.replace\(\s*'"'\s*,\s*'\\\\"'\s*\)"""),
        "hand-written JSON escaping (use json.dumps)",
    ),
    Rule(
        "py-json-regex",
        re.compile(
            r"""\bre\.(?:search|match|findall|fullmatch)\(\s*r?(['"])"""
            r"""[^\n]*\\?"[\w$.-]+\\?"\s*:"""
        ),
        "JSON read with a regex on a key (use json.loads)",
    ),
)


@dataclass(frozen=True)
class Hit:
    """One violation."""

    path: str
    line: int
    rule_id: str
    text: str


def strip_cpp_comments(src: str) -> str:
    """Blank out ``//`` and ``/* */`` comments, keeping line numbers.

    Ordinary string and character literals and raw strings
    (``R"delim( ... )delim"``) are kept verbatim.
    """
    out: list[str] = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if (
            c == "R"
            and src.startswith('R"', i)
            and (i == 0 or not src[i - 1].isalnum())
        ):
            open_paren = src.find("(", i + 2)
            if open_paren > 0:
                delim = src[i + 2 : open_paren]
                close = src.find(")" + delim + '"', open_paren + 1)
                end = n if close < 0 else close + len(delim) + 2
                out.append(src[i:end])
                i = end
                continue
        if c in "\"'":
            j = i + 1
            while j < n and src[j] != c and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            out.append(src[i : j + 1])
            i = j + 1
            continue
        if src.startswith("//", i):
            j = src.find("\n", i)
            i = n if j < 0 else j
            continue
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            block = src[i : (n if j < 0 else j + 2)]
            out.append("\n" * block.count("\n"))
            i = n if j < 0 else j + 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def strip_py_comment(line: str) -> str:
    """The code part of one Python line (a ``#`` outside quotes ends it)."""
    quote = ""
    i = 0
    while i < len(line):
        c = line[i]
        if quote:
            if c == "\\":
                i += 2
                continue
            if c == quote:
                quote = ""
        elif c in "\"'":
            quote = c
        elif c == "#":
            return line[:i]
        i += 1
    return line


def scan_cpp(rel: str, src: str) -> list[Hit]:
    """Violations in one C++ file."""
    hits: list[Hit] = []
    for no, line in enumerate(strip_cpp_comments(src).splitlines(), 1):
        for rule in CPP_RULES:
            if rule.pattern.search(line):
                hits.append(Hit(rel, no, rule.rule_id, line.strip()))
                break
    return hits


def scan_py(rel: str, src: str) -> list[Hit]:
    """Violations in one Python file."""
    hits: list[Hit] = []
    for no, line in enumerate(src.splitlines(), 1):
        code = strip_py_comment(line)
        for rule in PY_RULES:
            if rule.pattern.search(code):
                hits.append(Hit(rel, no, rule.rule_id, line.strip()))
                break
    return hits


def is_python_test(rel: str) -> bool:
    """True for test modules, fixtures and conftest files."""
    parts = rel.split("/")
    return (
        "tests" in parts
        or "test" in parts
        or "fixtures" in parts
        or parts[-1].startswith("test_")
        or parts[-1].endswith("_test.py")
        or parts[-1] == "conftest.py"
    )


def in_scope(rel: str) -> str | None:
    """``"cpp"`` / ``"py"`` for a file this check scans, else None."""
    if rel in SELF:
        return None
    top = rel.split("/", 1)[0]
    if top in CPP_DIRS and rel.endswith(CPP_EXTS):
        return "cpp"
    if top in PY_DIRS and rel.endswith(".py") and not is_python_test(rel):
        return "py"
    return None


def scan_file(root: Path, rel: str) -> list[Hit]:
    """Violations in *rel* (relative to *root*), allowlist not applied."""
    kind = in_scope(rel)
    if kind is None:
        return []
    src = (root / rel).read_text(encoding="utf-8", errors="replace")
    return scan_cpp(rel, src) if kind == "cpp" else scan_py(rel, src)


def load_allowlist(text: str) -> tuple[dict[str, str], list[str]]:
    """Parse the allowlist: ``{path: reason}`` and the format errors."""
    allowed: dict[str, str] = {}
    errors: list[str] = []
    for no, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        path, sep, reason = line.partition("|")
        path, reason = path.strip(), reason.strip()
        if not sep or not reason:
            errors.append(f"{ALLOW_FILE}:{no}: entry without a reason: {line}")
            continue
        if path in allowed:
            errors.append(f"{ALLOW_FILE}:{no}: duplicate entry: {path}")
            continue
        allowed[path] = reason
    return allowed, errors


def tracked_files(root: Path) -> list[str]:
    """Every git-tracked file under the scanned directories."""
    out = subprocess.run(
        ["git", "ls-files", "--", *CPP_DIRS, *PY_DIRS],
        cwd=root,
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    return [line for line in out.splitlines() if line]


def run(root: Path, files: list[str] | None) -> tuple[list[Hit], list[str]]:
    """Findings not allowlisted, and allowlist errors."""
    allow_path = root / ALLOW_FILE
    allowed, errors = load_allowlist(
        allow_path.read_text(encoding="utf-8") if allow_path.is_file() else ""
    )
    full = files is None
    hits: list[Hit] = []
    for rel in tracked_files(root) if full else files or []:
        if not (root / rel).is_file():
            continue
        found = scan_file(root, rel)
        if rel in allowed:
            continue
        hits.extend(found)
    if full:
        for rel in allowed:
            path = root / rel
            if not path.is_file():
                errors.append(f"{ALLOW_FILE}: stale entry (no such file): {rel}")
            elif in_scope(rel) is None:
                errors.append(f"{ALLOW_FILE}: entry out of scope: {rel}")
            elif not scan_file(root, rel):
                errors.append(f"{ALLOW_FILE}: stale entry (no finding left): {rel}")
    return hits, errors


def main(argv: list[str]) -> int:
    """Entry point; returns the exit code."""
    root = Path(__file__).resolve().parent.parent
    files = (
        [Path(a).resolve().relative_to(root).as_posix() for a in argv] if argv else None
    )
    hits, errors = run(root, files)
    for h in hits:
        print(f"{h.path}:{h.line}: [{h.rule_id}] hand-rolled JSON/CSV: {h.text}")
    for e in errors:
        print(e)
    if hits:
        print(
            "\nRead and write JSON / CSV through a library: daw_json_link"
            " (a struct + json_data_contract, include/gtopt/json/) and"
            " arrow::csv (csv_table_writer.hpp) in C++; json / csv /"
            " pyarrow / pandas in Python.  A case that must stay goes to"
            f" {ALLOW_FILE} with its reason.",
            file=sys.stderr,
        )
    return 1 if hits or errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
