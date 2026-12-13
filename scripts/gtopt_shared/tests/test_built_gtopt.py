# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.testing.built_gtopt (compiled-binary test guard)."""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

from gtopt_shared.testing import built_gtopt as bg


def _exe(path: Path, body: str = "#!/bin/sh\necho built\n") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(0o755)
    return path


def test_explicit_gtopt_bin_wins(tmp_path: Path) -> None:
    built = _exe(tmp_path / "b" / "gtopt")
    env = {"GTOPT_BIN": str(built), "PATH": ""}
    got = bg.install_built_gtopt(env, repo=tmp_path / "repo", shim_root=tmp_path)
    assert got == built.resolve()
    assert env["GTOPT_BIN"] == str(built.resolve())
    assert shutil.which("gtopt", path=env["PATH"]) is not None
    shim = Path(env["_GTOPT_TEST_SHIM_DIR"]) / "gtopt"
    assert shim.resolve() == built.resolve()


def test_explicit_gtopt_bin_missing_is_not_resolved(tmp_path: Path) -> None:
    env = {"GTOPT_BIN": str(tmp_path / "nope")}
    assert bg.resolve_built_gtopt(env, repo=tmp_path) is None


def test_in_tree_build_used_before_installed(tmp_path: Path) -> None:
    repo = tmp_path / "repo"
    built = _exe(repo / "build" / "standalone" / "gtopt")
    installed = _exe(tmp_path / "local" / "bin" / "gtopt", "#!/bin/sh\necho old\n")
    env = {"PATH": str(installed.parent)}
    got = bg.install_built_gtopt(env, repo=repo, shim_root=tmp_path)
    assert got == built.resolve()
    found = shutil.which("gtopt", path=env["PATH"])
    assert found is not None
    assert Path(found).resolve() == built.resolve()


def test_installed_only_is_blocked_by_stub(tmp_path: Path) -> None:
    installed = _exe(tmp_path / "local" / "bin" / "gtopt", "#!/bin/sh\necho old\n")
    env = {"PATH": str(installed.parent), "GTOPT_BIN": ""}
    got = bg.install_built_gtopt(env, repo=tmp_path / "repo", shim_root=tmp_path)
    assert got is None
    assert "GTOPT_BIN" not in env
    found = shutil.which("gtopt", path=env["PATH"])
    assert found is not None
    assert Path(found).resolve() != installed.resolve()
    run = subprocess.run(
        [found], capture_output=True, text=True, check=False, env={**os.environ}
    )
    assert run.returncode == 127
    assert "no compiled gtopt" in run.stderr


def test_allow_installed_opt_in_leaves_path(tmp_path: Path) -> None:
    installed = _exe(tmp_path / "local" / "bin" / "gtopt")
    env = {"PATH": str(installed.parent), bg.ALLOW_INSTALLED_ENV: "1"}
    assert bg.install_built_gtopt(env, repo=tmp_path / "repo") is None
    assert env["PATH"] == str(installed.parent)
    # The closed-by-default tools find the install only through PATH.
    assert env["GTOPT_ALLOW_PATH_TOOLS"] == "1"


def test_no_gtopt_anywhere_changes_nothing(tmp_path: Path) -> None:
    env = {"PATH": str(tmp_path / "empty")}
    assert bg.install_built_gtopt(env, repo=tmp_path / "repo") is None
    assert env == {"PATH": str(tmp_path / "empty")}


def test_idempotent_second_call(tmp_path: Path) -> None:
    built = _exe(tmp_path / "b" / "gtopt")
    env = {"GTOPT_BIN": str(built), "PATH": ""}
    bg.install_built_gtopt(env, repo=tmp_path / "repo", shim_root=tmp_path)
    path_after = env["PATH"]
    assert bg.install_built_gtopt(env, shim_root=tmp_path) == built.resolve()
    assert env["PATH"] == path_after
    env.pop("GTOPT_BIN")
    assert bg.install_built_gtopt(env, shim_root=tmp_path) is None


def test_default_candidates_point_into_repo() -> None:
    cands = bg.built_candidates()
    assert all(c.name == "gtopt" for c in cands)
    assert cands[0].parts[-3:] == ("build", "standalone", "gtopt")
