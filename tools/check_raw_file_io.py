#!/usr/bin/env python3
"""Refuse raw file writes in gtopt's C++ outside the shared file layer.

Every file gtopt writes goes through one layer:
* ``include/gtopt/file_io.hpp`` (``gtopt::fio``: ``write_atomic``,
  ``write_output_atomic``, ``write_parquet_atomic``, ``commit_staged``);
* ``include/gtopt/atomic_file.hpp`` (``write_file_atomic``,
  ``with_atomic_fd``, ``with_atomic_file``);
* the staged result streams of ``staged_output.hpp``;
* the path-sandbox and ``platform/posix_io`` primitives they sit on.

They give the guarantees of docs/usage.md "Write failures and the output
directory": no truncated file under a final name, errors with the path and
strerror, exit code 7, no temporary left behind.  A raw ``std::ofstream``
/ ``fopen`` / ``FileOutputStream::Open`` / ``open(..., O_CREAT)`` /
``platform::open_fd(..., platform::o_creat)`` elsewhere bypasses all of
that, so this check fails on one in ``source/``, ``include/``,
``standalone/`` and ``plugins/``.

Comments are ignored.  Legitimate uses are listed in ``ALLOWED`` with the
reason (append-only logs, writability probes, writes inside an atomic
writer's callback, ...).  Exit 0 = clean, 1 = violations.

Usage: ``python3 tools/check_raw_file_io.py [FILES...]`` (no files: the
whole tree).
"""

from __future__ import annotations

import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

CPP_DIRS = ("source", "include", "standalone", "plugins")
CPP_EXTS = (".cpp", ".hpp", ".h", ".cc")

# The layer itself.
LAYER = frozenset(
    {
        "include/gtopt/file_io.hpp",
        "source/file_io.cpp",
        "include/gtopt/atomic_file.hpp",
        "source/atomic_file.cpp",
        "include/gtopt/path_sandbox.hpp",
        "source/path_sandbox.cpp",
        "include/gtopt/path_sandbox_arrow.hpp",
        "include/gtopt/platform/posix_io.hpp",
        "source/platform/posix_io.cpp",
        "source/staged_output.cpp",
    }
)

# path -> reason.  New entries need the same justification in review.
ALLOWED: dict[str, str] = {
    "source/cut_audit_parquet.cpp": (
        "Arrow FileOutputStream over a dup() of with_atomic_fd's temporary"
    ),
    "source/cut_seal.cpp": (
        "std::ofstream on the temporary inside atomic_private_write's "
        "callback (the atomic writer renames it; the stream state is checked)"
    ),
    "source/sddp_cut_parquet.cpp": (
        "CutParquetWriteOptions::in_place: the sealed cascade hand-off, "
        "written inside the private registry-tracked temp dir (no final "
        "name to protect); Close() is checked"
    ),
    "source/fcut_log.cpp": "append-only feasibility-cut log, follow-up",
    "include/gtopt/fcut_log.hpp": "append-only feasibility-cut log member",
    "source/linear_interface.cpp": (
        "solver log FILE* opened for append and handed to the solver's "
        "message callbacks, follow-up"
    ),
    "source/linear_interface_labels.cpp": (
        "writability probe before a native LP/MPS writer that writes the "
        "file by name (MindOpt aborts on its own fopen failure)"
    ),
    "source/process_util.cpp": (
        "O_CREAT|O_EXCL|O_NOFOLLOW 0600 creation of a private file (no "
        "rename; the exclusivity is the point)"
    ),
    "plugins/osi/osi_solver_backend.cpp": "solver log FILE* for CoinMessageHandler",
    "plugins/cuopt/cuopt_solver_backend.cpp": (
        "debug MPS dump inside the plugin (does not link libgtopt), follow-up"
    ),
}

_RAW = re.compile(
    r"\bofstream\b"
    r"|\bstd::fstream\b"
    r"|\bf(?:re)?open\s*\("
    r"|\bgzopen\s*\("
    r"|FileOutputStream::Open\b"
    r"|\bsandbox_ofstream\s*\("
    r"|\bsandbox_open_output\s*\("
    r"|\bO_CREAT\b"
    r"|\bo_creat\b"
    r"|::creat\s*\("
)


@dataclass(frozen=True)
class Hit:
    """One violation."""

    path: str
    line: int
    text: str


def strip_cpp_comments(src: str) -> str:
    """Blank out comments, keeping line numbers.

    String and character literals are honoured (a ``'"'`` does not open a
    string); a ``'`` after a digit or letter is a digit separator.
    """
    out: list[str] = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c in "\"'" and not (c == "'" and i > 0 and src[i - 1].isalnum()):
            j = i + 1
            while j < n and src[j] != c and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            out.append(src[i : j + 1])
            i = j + 1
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
    return [
        Hit(rel, no, line.strip())
        for no, line in enumerate(strip_cpp_comments(src).splitlines(), 1)
        if _RAW.search(line)
    ]


def scan_file(root: Path, rel: str) -> list[Hit]:
    """Violations in *rel* (relative to *root*), or none when out of scope."""
    if rel in LAYER or rel in ALLOWED:
        return []
    if rel.split("/", 1)[0] not in CPP_DIRS or not rel.endswith(CPP_EXTS):
        return []
    return scan_cpp(rel, (root / rel).read_text(encoding="utf-8", errors="replace"))


def tracked_files(root: Path) -> list[str]:
    """Every git-tracked file under the scanned directories."""
    out = subprocess.run(
        ["git", "ls-files", "--", *CPP_DIRS],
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
        print(f"{h.path}:{h.line}: raw file write: {h.text}")
    if hits:
        print(
            "\nWrite through the shared file layer instead: gtopt::fio"
            " (include/gtopt/file_io.hpp) or the atomic writer"
            " (include/gtopt/atomic_file.hpp). See and"
            " docs/usage.md 'Write failures and the output directory'.",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
