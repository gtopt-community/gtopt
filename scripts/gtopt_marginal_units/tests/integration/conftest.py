# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solve the canonical cases with the compiled gtopt for the IEEE tests.

The IEEE integration tests used to read outputs that an earlier
integration-suite run had left in a developer's build directory, so they
skipped on every other host.  :func:`solved_case` instead runs the
compiled gtopt (``GTOPT_BIN``, pinned by ``scripts/conftest.py`` via
:mod:`gtopt_shared.testing.built_gtopt`) on ``cases/<name>/<name>.json``
once per session, into a private tmp dir.  The output dir holds the
solution files plus the ``planning.json`` gtopt writes next to them.

The tests skip only when no compiled gtopt exists.
"""

from __future__ import annotations

import os
import subprocess
from collections.abc import Callable
from pathlib import Path

import pytest

from gtopt_shared.testing.built_gtopt import resolve_built_gtopt

# scripts/gtopt_marginal_units/tests/integration/conftest.py -> repo root
REPO_ROOT = Path(__file__).resolve().parents[4]
CASES_DIR = REPO_ROOT / "cases"

NO_GTOPT_REASON = (
    "no compiled gtopt: build it (cmake -S all -B build) or set "
    "GTOPT_BIN=<build>/standalone/gtopt"
)


def gtopt_binary() -> Path | None:
    """The compiled gtopt pinned for this session, or ``None``."""
    return resolve_built_gtopt(os.environ)


@pytest.fixture(name="solved_case", scope="session")
def fixture_solved_case(
    tmp_path_factory: pytest.TempPathFactory,
) -> Callable[[str], Path]:
    """Return ``solve(name) -> output dir`` (cached per session)."""
    binary = gtopt_binary()
    if binary is None:
        pytest.skip(NO_GTOPT_REASON)
    cache: dict[str, Path] = {}

    def solve(name: str) -> Path:
        if name in cache:
            return cache[name]
        case_json = CASES_DIR / name / f"{name}.json"
        assert case_json.is_file(), f"missing case {case_json}"
        out_dir = tmp_path_factory.mktemp(f"{name}_out")
        proc = subprocess.run(
            [
                str(binary),
                str(case_json),
                "--write-out",
                "sol,dual,rc",
                "-d",
                str(out_dir),
            ],
            cwd=case_json.parent,
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 0, (
            f"gtopt failed on {name} (rc={proc.returncode}):\n"
            f"{proc.stdout[-2000:]}\n{proc.stderr[-2000:]}"
        )
        assert (out_dir / "planning.json").is_file(), (
            f"gtopt wrote no planning.json for {name} in {out_dir}"
        )
        cache[name] = out_dir
        return out_dir

    return solve
