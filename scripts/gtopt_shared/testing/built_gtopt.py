# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Make test runs use a *compiled* gtopt, never the installed one.

Tests used to find gtopt with ``shutil.which("gtopt")``, so on a
developer box they silently ran an older ``~/.local/bin/gtopt`` instead
of the binary built from the checkout under test (stale JSON schema,
missing options, wrong goldens).  :func:`install_built_gtopt` fixes the
binary for the whole test session:

1. ``GTOPT_BIN`` when set (CTest passes ``$<TARGET_FILE:gtoptStandalone>``,
   CI passes its build or artifact);
2. otherwise the standard in-tree build dirs (``build/standalone/gtopt``);
3. otherwise, when a ``gtopt`` is on ``PATH`` (an install), it is
   *blocked* unless ``GTOPT_TEST_ALLOW_INSTALLED=1``; with no gtopt
   anywhere nothing changes and solver tests skip as before (CI unit
   jobs).

It exports ``GTOPT_BIN`` and prepends a private directory to ``PATH``
whose ``gtopt`` is that binary, so ``shutil.which("gtopt")`` in tests and
the ``gtopt`` that subprocesses spawn resolve to it too.  With no
compiled binary but an installed one on ``PATH`` (and no opt-in) that
directory holds a stub ``gtopt``
that exits with an explanation, so tests needing the solver fail loudly
instead of passing against a stale install.  Pure-Python tests are not
affected.
"""

from __future__ import annotations

import atexit
import os
import shutil
import stat
import tempfile
from collections.abc import MutableMapping
from pathlib import Path

ALLOW_INSTALLED_ENV = "GTOPT_TEST_ALLOW_INSTALLED"

_STUB = """#!/bin/sh
echo "gtopt test guard: no compiled gtopt for this test run." >&2
echo "Build it (cmake -S all -B build) or set GTOPT_BIN=<build>/standalone/gtopt." >&2
echo "To use the installed gtopt on purpose: GTOPT_TEST_ALLOW_INSTALLED=1." >&2
exit 127
"""


def _repo_root() -> Path:
    # scripts/gtopt_shared/testing/built_gtopt.py -> repo root
    return Path(__file__).resolve().parents[3]


def built_candidates(repo: Path | None = None) -> list[Path]:
    """In-tree build locations, most common first."""
    root = repo if repo is not None else _repo_root()
    return [
        root / "build" / "standalone" / "gtopt",
        root / "build" / "test" / "_deps" / "gtopt-build" / "standalone" / "gtopt",
    ]


def _is_exe(path: Path) -> bool:
    return path.is_file() and os.access(path, os.X_OK)


def resolve_built_gtopt(
    environ: MutableMapping[str, str] | None = None,
    repo: Path | None = None,
) -> Path | None:
    """Return the compiled gtopt to test against, or ``None``."""
    env = os.environ if environ is None else environ
    explicit = env.get("GTOPT_BIN", "")
    if explicit:
        path = Path(explicit)
        return path if _is_exe(path) else None
    for cand in built_candidates(repo):
        if _is_exe(cand):
            return cand
    return None


def install_built_gtopt(
    environ: MutableMapping[str, str] | None = None,
    repo: Path | None = None,
    shim_root: Path | None = None,
) -> Path | None:
    """Pin the session's gtopt; return the binary used (``None`` = stub).

    Idempotent per process: a second call with the same environment
    keeps the first shim directory.
    """
    env = os.environ if environ is None else environ
    if env.get("_GTOPT_TEST_SHIM_DIR"):
        current = env.get("GTOPT_BIN")
        return Path(current) if current else None

    binary = resolve_built_gtopt(env, repo)
    if binary is None:
        if env.get(ALLOW_INSTALLED_ENV) == "1":
            # Leave PATH alone: the user asked for the install, which the
            # closed-by-default tools only find with the PATH opt-in.
            env.setdefault("GTOPT_ALLOW_PATH_TOOLS", "1")
            return None
        if shutil.which("gtopt", path=env.get("PATH", "")) is None:
            return None  # no gtopt anywhere: solver tests skip as before

    base = shim_root if shim_root is not None else Path(tempfile.gettempdir())
    shim_dir = Path(tempfile.mkdtemp(prefix="gtopt-test-bin-", dir=base))
    atexit.register(shutil.rmtree, shim_dir, True)
    shim = shim_dir / "gtopt"
    if binary is not None:
        binary = binary.resolve()
        shim.symlink_to(binary)
        env["GTOPT_BIN"] = str(binary)
    else:
        shim.write_text(_STUB, encoding="utf-8")
        shim.chmod(shim.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP)
        env.pop("GTOPT_BIN", None)
    env["PATH"] = os.pathsep.join([str(shim_dir), env.get("PATH", "")])
    env["_GTOPT_TEST_SHIM_DIR"] = str(shim_dir)
    return binary
