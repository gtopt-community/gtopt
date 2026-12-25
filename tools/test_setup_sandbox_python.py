# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``tools/setup_sandbox.sh`` installs and verifies the test Python deps."""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]
SCRIPT = (REPO / "tools/setup_sandbox.sh").read_text(encoding="utf-8")
DEPS = SCRIPT[SCRIPT.index("TEST_PY_DEPS=(") : SCRIPT.index("# Standalone Python CLIs")]
_STEP = SCRIPT[SCRIPT.index('  log "Pre-installing Python scripts') :]
STEP = _STEP[: _STEP.index('  for t in "${UV_TOOLS[@]}"')]


def test_deps_match_cmake_and_pyproject() -> None:
    """One list: the script, the CMake check and pyproject.toml agree."""
    cmake = (REPO / "integration_test/cmake/SelectTestPython.cmake").read_text(
        encoding="utf-8"
    )
    wanted = re.search(r'_GTOPT_TEST_PYTHON_IMPORTS "([^"]+)"', cmake)
    listed = re.search(r"TEST_PY_DEPS=\(([^)]+)\)", DEPS)
    assert wanted and listed
    dist = {"nacl": "pynacl"}
    modules = wanted[1].split(", ")
    assert sorted(dist.get(m, m) for m in modules) == sorted(listed[1].split())
    assert f'import {wanted[1]}"' in DEPS
    out = subprocess.run(
        ["bash", "-c", f'REPO_ROOT="{REPO}"\n{DEPS}\ntest_py_dep_specs'],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.split("\n")[:-1]
    assert [re.split("[<>=~]", s)[0] for s in out] == listed[1].split()


@pytest.mark.parametrize("works", [True, False])
def test_read_only_system_python(tmp_path: Path, works: bool) -> None:
    """System install refused: the user site is used, or the script stops."""
    fake = {
        # --system is refused; --target "installs" only when it works
        "uv": f'echo "$*" >> {tmp_path}/uv.log\n'
        f'case "$*" in *--system*) exit 1;; *--target*) '
        f"{'touch ' + str(tmp_path / 'done') if works else 'exit 1'};; esac",
        "pip": "exit 1",
        "python3": f'case "$*" in *user-site*) echo {tmp_path}/site;; '
        f"*import*) test -e {tmp_path}/done;; esac",
    }
    for name, body in fake.items():
        path = tmp_path / name
        path.write_text(f"#!/bin/bash\n{body}\n", encoding="utf-8")
        path.chmod(0o755)
    helpers = 'log(){ echo "$*"; }; ok(){ echo "OK $*"; }; warn(){ echo "WARN $*"; }'
    run = subprocess.run(
        [
            "bash",
            "-c",
            f'set -euo pipefail\nREPO_ROOT="{REPO}"\n{helpers}\n{DEPS}\n{STEP}',
        ],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}"},
    )
    assert "pandas>=2" in (tmp_path / "uv.log").read_text(encoding="utf-8")
    assert run.returncode == (0 if works else 1), run.stdout + run.stderr
    assert ("OK test Python deps" in run.stdout) is works
