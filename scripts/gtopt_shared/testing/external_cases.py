# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Locate large study cases that live outside the gtopt repository.

The large reference data sets (CEN PLP cases, CEN PCP PLEXOS bundles,
the 2-year ``gtopt_case_2y*`` cases, LP dumps, ...) are kept in the
separate case repository ``the internal case repository``, laid out as
``<country>/<application>/<case>/{case/, source/, README.md}``.  Point
``GTOPT_CASES_DIR`` at a checkout of it (``tools/get_cases.sh`` clones
it at the commit pinned in ``tools/cases.lock``) to enable the tests
that need those data; without it they skip with a message saying so.

Relative paths are given from the case-repository root, e.g.
``chile/medium_long_term/plp_2y/source``.  For compatibility with
checkouts where ``GTOPT_CASES_DIR`` points at a single application
folder (``<repo>/chile/medium_long_term``), the last path components are
also tried below ``GTOPT_CASES_DIR``.
"""

from __future__ import annotations

import os
from pathlib import Path, PurePosixPath

#: Environment variable naming the case-repository checkout.
CASES_DIR_ENV = "GTOPT_CASES_DIR"


def cases_root() -> Path | None:
    """Return ``$GTOPT_CASES_DIR`` as a directory, or ``None`` if unset."""
    env = os.environ.get(CASES_DIR_ENV, "").strip()
    if not env:
        return None
    root = Path(env).expanduser()
    return root if root.is_dir() else None


def external_case_path(relpath: str) -> Path | None:
    """Return ``$GTOPT_CASES_DIR/<relpath>`` if it exists, else ``None``.

    ``relpath`` is a POSIX path relative to the case-repository root.
    When the full path is missing, its trailing components are tried
    directly below ``GTOPT_CASES_DIR`` (longest first), so a variable
    that points at an application folder still resolves.
    """
    root = cases_root()
    if root is None:
        return None
    parts = PurePosixPath(relpath).parts
    for start in range(len(parts)):
        candidate = root.joinpath(*parts[start:])
        if candidate.exists():
            return candidate
    return None


def missing_case_reason(relpath: str) -> str:
    """Return a skip reason explaining how to enable tests on *relpath*."""
    root = os.environ.get(CASES_DIR_ENV, "")
    where = f"{CASES_DIR_ENV}={root!r}" if root else f"{CASES_DIR_ENV} is unset"
    return (
        f"external case data {relpath!r} not found ({where}); "
        "run tools/get_cases.sh and set GTOPT_CASES_DIR to enable"
    )
