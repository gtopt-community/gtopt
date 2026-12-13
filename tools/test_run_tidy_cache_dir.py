# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for the ctcache directory chosen by tools/run_tidy.sh.

The cache must be ONE shared directory (``~/.cache/ctcache``, central on
hosts with an NFS home), not a per-``$TMPDIR`` one: a per-run TMPDIR used
to give every run an empty cache.  Fake clang-tidy / run-clang-tidy /
ctcache wrapper binaries record the environment run-clang-tidy sees.

Run:  cd tools && python -m pytest test_run_tidy_cache_dir.py -q
"""

from __future__ import annotations

import json
import os
import stat
import subprocess
from pathlib import Path

import pytest

# pylint: disable=redefined-outer-name

TOOLS = Path(__file__).resolve().parent
REPO = TOOLS.parent
RUN_TIDY = TOOLS / "run_tidy.sh"
SOURCE = REPO / "source" / "resource_limits.cpp"


def _exe(path: Path, body: str) -> Path:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


@pytest.fixture
def fake_env(tmp_path: Path) -> dict[str, str]:
    """Fake tools, a one-entry DB and a private HOME / TMPDIR."""
    bindir = tmp_path / "bin"
    bindir.mkdir()
    record = tmp_path / "seen_cache_dir.txt"
    _exe(bindir / "clang-tidy-23", "#!/bin/bash\nexit 0\n")
    _exe(
        bindir / "run-clang-tidy-23",
        f'#!/bin/bash\nprintf "%s" "$CTCACHE_DIR" > "{record}"\nexit 0\n',
    )
    wrapper = _exe(
        tmp_path / "ctcache-clang-tidy",
        "#!/bin/bash\n# clang-tidy cache wrapper (fake)\nexit 0\n",
    )
    db = tmp_path / "db"
    db.mkdir()
    (db / "compile_commands.json").write_text(
        json.dumps(
            [
                {
                    "directory": str(REPO),
                    "file": str(SOURCE),
                    "command": f"c++ -c {SOURCE}",
                }
            ]
        ),
        encoding="utf-8",
    )
    home = tmp_path / "home"
    home.mkdir()
    tmpdir = tmp_path / "tmp"
    tmpdir.mkdir()
    env = {
        k: v
        for k, v in os.environ.items()
        if k not in {"CTCACHE_DIR", "XDG_CACHE_HOME", "GTOPT_TIDY_NO_CACHE"}
    }
    env.update(
        {
            "PATH": f"{bindir}:{env.get('PATH', '/usr/bin:/bin')}",
            "CLANG_TIDY": str(bindir / "clang-tidy-23"),
            "RUN_CLANG_TIDY": str(bindir / "run-clang-tidy-23"),
            "CTCACHE_WRAPPER": str(wrapper),
            "HOME": str(home),
            "TMPDIR": str(tmpdir),
            "_DB": str(db),
            "_RECORD": str(record),
        }
    )
    return env


def _run(env: dict[str, str]) -> str:
    proc = subprocess.run(
        ["bash", str(RUN_TIDY), "-p", env["_DB"], "-j", "1", str(SOURCE)],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    return Path(env["_RECORD"]).read_text(encoding="utf-8")


def test_default_is_shared_home_cache_not_tmpdir(fake_env: dict[str, str]) -> None:
    seen = _run(fake_env)
    assert seen == f"{fake_env['HOME']}/.cache/ctcache"
    assert not seen.startswith(fake_env["TMPDIR"])


def test_xdg_cache_home_is_honoured(fake_env: dict[str, str], tmp_path: Path) -> None:
    fake_env["XDG_CACHE_HOME"] = str(tmp_path / "xdg")
    assert _run(fake_env) == f"{tmp_path / 'xdg'}/ctcache"


def test_explicit_ctcache_dir_wins(fake_env: dict[str, str], tmp_path: Path) -> None:
    fake_env["XDG_CACHE_HOME"] = str(tmp_path / "xdg")
    fake_env["CTCACHE_DIR"] = str(tmp_path / "explicit")
    assert _run(fake_env) == str(tmp_path / "explicit")
