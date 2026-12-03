# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Repo hygiene: no developer home paths in tracked code.

Tests that read from ``/home/<someone>/...`` skip on every other host
(the gtopt_marginal_units IEEE integration tests did so for months), and
such paths leak host details into comments.  This test scans every
*tracked* source, test and script file (``git ls-files``, one read per
file, well under a second) and fails on ``/home/<user>/`` unless
``<user>`` is an obvious placeholder.

Not scanned: Markdown/docs (they may show example paths), case data
(``cases/``, ``studies/``) and non-code files.  Derive paths from
``__file__``, ``$HOME``, ``$TMPDIR`` or an environment variable instead.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest

_REPO = Path(__file__).resolve().parent.parent

# Code, test and script files.
_CODE_SUFFIXES = frozenset(
    {
        ".py",
        ".pyi",
        ".sh",
        ".bash",
        ".cpp",
        ".hpp",
        ".h",
        ".cc",
        ".cxx",
        ".hxx",
        ".cmake",
        ".ts",
        ".tsx",
        ".js",
        ".mjs",
        ".jl",
        ".toml",
        ".yml",
        ".yaml",
    }
)
_CODE_NAMES = frozenset({"CMakeLists.txt"})

# Data / prose trees, never code.
_SKIP_PREFIXES = ("cases/", "studies/", "docs/", "support/")

# Placeholder user names that are fine in examples and redaction tests.
# (``/home/<user>/``, ``/home/$USER/`` and regex classes never match.)
_PLACEHOLDERS = frozenset({"user", "u", "someone", "username"})

_HOME_RE = re.compile(r"/home/([A-Za-z_][A-Za-z0-9._-]*)/")

# Files whose host-specific defaults are intentional.  Keep it short and
# say why.
_ALLOWLIST = frozenset(
    {
        # Local nightly runner for the maintainer's build host: every
        # default is documented and overridable via GTOPT_NIGHTLY_*.
        "tools/nightly_full.sh",
        # This test: its self-test vectors are example /home paths.
        "tools/test_no_home_paths.py",
    }
)


def _is_code(path: str) -> bool:
    if path.startswith(_SKIP_PREFIXES) or path in _ALLOWLIST:
        return False
    p = Path(path)
    return p.suffix in _CODE_SUFFIXES or p.name in _CODE_NAMES


def find_home_paths(text: str) -> list[tuple[int, str]]:
    """Return ``(line number, line)`` for each non-placeholder home path."""
    hits = []
    for lineno, line in enumerate(text.splitlines(), start=1):
        for match in _HOME_RE.finditer(line):
            if match.group(1) not in _PLACEHOLDERS:
                hits.append((lineno, line.strip()))
                break
    return hits


def _tracked_files() -> list[str]:
    try:
        proc = subprocess.run(
            ["git", "-C", str(_REPO), "ls-files", "-z"],
            capture_output=True,
            check=True,
        )
    except (OSError, subprocess.CalledProcessError):
        pytest.skip("not a git checkout (git ls-files unavailable)")
    return [f for f in proc.stdout.decode().split("\0") if f]


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("x = '/home/alice/git/gtopt'", 1),
        ("# see /home/bob/tmp/out", 1),
        ('p = "/home/user/case"', 0),
        ("redact /home/u/cases/x.parquet", 0),
        ("/home/<user>/git/gtopt and /home/$USER/x", 0),
        ("no path here; /homework/alice/", 0),
        (r're.compile(r"/home/[A-Za-z0-9_.-]+/")', 0),
        ("a\n/home/carol/x\nb\n/home/dave/y", 2),
    ],
)
def test_find_home_paths(text: str, expected: int) -> None:
    assert len(find_home_paths(text)) == expected


def test_no_home_paths_in_tracked_code() -> None:
    offenders = []
    for rel in filter(_is_code, _tracked_files()):
        path = _REPO / rel
        if not path.is_file():  # deleted in the worktree, symlink to dir
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        if "/home/" not in text:
            continue
        offenders.extend(f"{rel}:{n}: {line}" for n, line in find_home_paths(text))
    assert not offenders, (
        "hardcoded /home/<user>/ paths in tracked code (derive them from "
        "__file__, $HOME or an env var):\n" + "\n".join(offenders)
    )
