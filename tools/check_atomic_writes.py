#!/usr/bin/env python3
"""Refuse hand-rolled "write a temporary, then rename it" code.

gtopt has ONE atomic writer per language:

* C++: ``include/gtopt/atomic_file.hpp`` (``write_file_atomic``,
  ``with_atomic_fd``, ``with_atomic_file``);
* Python: ``scripts/gtopt_shared/atomic_write.py``.

 was a hand-rolled fixed ``<path>.tmp`` shared by two writers
(one truncated the other's temporary before its rename, leaving an empty
SDDP status file).  This check fails on a new temporary-name pattern
outside those helpers:

* C++ (``source/``, ``include/``, ``standalone/``, ``plugins/``): a string
  literal holding ``.tmp`` / ``.part`` / ``.partial``, or a call of
  ``mkstemp`` / ``mkostemp`` / ``mkostemps``;
* Python (the packages under ``scripts/`` and ``guiservice/``, tests
  excluded): ``with_name(... + ".tmp")``, ``with_suffix("....tmp")`` and
  the same for ``.part`` / ``.partial``, or ``... + ".tmp"``.

Comments are ignored.  Legitimate uses (a directory walk that SKIPS
``*.tmp``, the download code still to be converted) are listed in
``ALLOWED`` with the reason.  Exit 0 = clean, 1 = violations.

Usage: ``python3 tools/check_atomic_writes.py [FILES...]`` (no files:
the whole tree).
"""

from __future__ import annotations

import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

CPP_DIRS = ("source", "include", "standalone", "plugins")
CPP_EXTS = (".cpp", ".hpp", ".h", ".cc")
PY_DIRS = ("scripts", "guiservice")

# The helpers themselves.
HELPERS = frozenset(
    {
        "include/gtopt/atomic_file.hpp",
        "source/atomic_file.cpp",
        "include/gtopt/file_io.hpp",
        "source/file_io.cpp",
        "scripts/gtopt_shared/atomic_write.py",
    }
)

# path -> reason.  Each entry names why the pattern is not a hand-rolled
# temporary; new entries need the same justification in review.
ALLOWED: dict[str, str] = {
    "source/output_cert.cpp": "skips *.tmp files in the output walk",
    "source/staged_output.cpp": (
        "staging_path_of: the documented `.<name>.tmp` of a result stream "
        "(internal #830; moved here from confidential_mode.cpp) -- "
        "written over many phases through Arrow / "
        "sealing / hashing streams, one writer per final path, renamed by "
        "commit_staged_output (platform::replace_file); a scene cut short "
        "keeps this name with keep_partial_outputs, and the start-up sweep "
        "(fio::sweep_stale) finds it, so it must stay predictable"
    ),
    # Follow-up (streamed HTTP downloads / archive extraction, `.part`):
    "scripts/gtopt_shared/download.py": "download .part, follow-up",
    "scripts/gtopt_shared/infotecnica.py": "download .part, follow-up",
    "scripts/gtopt_operators/fetch/backends.py": "download .part, follow-up",
    "scripts/gtopt_operators/fetch/cache.py": "jsonl .part, follow-up",
    "scripts/cen_demanda/main.py": "download .partial, follow-up",
    "scripts/mpdist2gtopt/matpower.py": "download .part, follow-up",
    "scripts/cen2gtopt/pcp_archive.py": "archive .part, follow-up",
    "scripts/sienna2gtopt/_bundle.py": "mkstemp .part download, follow-up",
    "scripts/cucdata2gtopt/_source.py": "mkstemp .part download, follow-up",
    "scripts/gtopt_sealed/_manifest.py": (
        "self-contained sealed-build tool (no gtopt_shared import), follow-up"
    ),
}

_TMP_LITERAL = re.compile(r'"[^"\n]*\.(?:tmp|part|partial)\b[^"\n]*"')
_MKSTEMP = re.compile(r"\bmk(?:o)?stemps?\s*\(")
_PY_PATTERNS = (
    re.compile(
        r"""\.with_(?:name|suffix)\([^)\n]*['"][^'"\n]*\.(?:tmp|part|partial)['"]"""
    ),
    re.compile(r"""\+\s*['"]\.(?:tmp|part|partial)['"]"""),
    re.compile(r"""\bmkstemp\s*\([^)\n]*suffix\s*=\s*['"]\.(?:tmp|part)"""),
)


@dataclass(frozen=True)
class Hit:
    """One violation."""

    path: str
    line: int
    text: str


def strip_cpp_comments(src: str) -> str:
    """Blank out ``//`` and ``/* */`` comments, keeping line numbers."""
    out: list[str] = []
    i, n = 0, len(src)
    in_str = False
    while i < n:
        c = src[i]
        if in_str:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(src[i + 1])
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
            continue
        if c == '"':
            in_str = True
            out.append(c)
            i += 1
        elif src.startswith("//", i):
            j = src.find("\n", i)
            i = n if j < 0 else j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            block = src[i : (n if j < 0 else j + 2)]
            out.append("\n" * block.count("\n"))
            i = n if j < 0 else j + 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def scan_cpp(rel: str, src: str) -> list[Hit]:
    """Violations in one C++ file."""
    hits: list[Hit] = []
    for no, line in enumerate(strip_cpp_comments(src).splitlines(), 1):
        if _TMP_LITERAL.search(line) or _MKSTEMP.search(line):
            hits.append(Hit(rel, no, line.strip()))
    return hits


def scan_py(rel: str, src: str) -> list[Hit]:
    """Violations in one Python file."""
    hits: list[Hit] = []
    for no, line in enumerate(src.splitlines(), 1):
        code = line.split("#", 1)[0]
        if any(p.search(code) for p in _PY_PATTERNS):
            hits.append(Hit(rel, no, line.strip()))
    return hits


def _is_python_test(rel: str) -> bool:
    parts = rel.split("/")
    return (
        "tests" in parts or parts[-1].startswith("test_") or rel.endswith("conftest.py")
    )


def scan_file(root: Path, rel: str) -> list[Hit]:
    """Violations in *rel* (relative to *root*), or none when out of scope."""
    if rel in HELPERS or rel in ALLOWED:
        return []
    top = rel.split("/", 1)[0]
    path = root / rel
    if top in CPP_DIRS and rel.endswith(CPP_EXTS):
        return scan_cpp(rel, path.read_text(encoding="utf-8", errors="replace"))
    if top in PY_DIRS and rel.endswith(".py") and not _is_python_test(rel):
        return scan_py(rel, path.read_text(encoding="utf-8", errors="replace"))
    return []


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


def main(argv: list[str]) -> int:
    """Entry point; returns the exit code."""
    root = Path(__file__).resolve().parent.parent
    files = (
        [Path(a).resolve().relative_to(root).as_posix() for a in argv]
        if argv
        else tracked_files(root)
    )
    hits: list[Hit] = []
    for rel in files:
        if (root / rel).is_file():
            hits.extend(scan_file(root, rel))
    for h in hits:
        print(f"{h.path}:{h.line}: hand-rolled temporary file: {h.text}")
    if hits:
        print(
            "\nUse the shared atomic writer instead: gtopt::write_file_atomic /"
            " with_atomic_fd / with_atomic_file (include/gtopt/atomic_file.hpp)"
            " or gtopt_shared.atomic_write (Python). See.",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
