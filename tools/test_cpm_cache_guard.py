# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""cmake_local/CpmCacheGuard.cmake: entries of the CPM source cache that a
fetch left without a checkout are set aside (renamed, never deleted); every
other entry is left alone, and the guard waits for CPM's lock."""

from __future__ import annotations

import fcntl
import shutil
import subprocess
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]
MODULE = REPO / "cmake_local" / "CpmCacheGuard.cmake"

pytestmark = pytest.mark.skipif(
    shutil.which("cmake") is None or shutil.which("git") is None,
    reason="needs cmake and git",
)


def _git(*args: str, cwd: Path | None = None) -> None:
    subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@t", *args],
        cwd=cwd,
        check=True,
        capture_output=True,
    )


def _origin(tmp_path: Path) -> Path:
    src = tmp_path / "origin"
    _git("init", "-q", str(src))
    (src / "a.txt").write_text("a\n", encoding="utf-8")
    _git("add", "a.txt", cwd=src)
    _git("commit", "-q", "-m", "a", cwd=src)
    return src


def _driver(tmp_path: Path, cache: Path, *names: str) -> Path:
    script = tmp_path / "drive.cmake"
    script.write_text(
        f'set(CPM_SOURCE_CACHE "{cache}")\n'
        f'include("{MODULE}")\n'
        f"gtopt_cpm_cache_guard({' '.join(names)})\n",
        encoding="utf-8",
    )
    return script


def _run(script: Path, *defs: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["cmake", *defs, "-P", str(script)],
        check=True,
        capture_output=True,
        text=True,
    )


def _incomplete_clone(src: Path, dest: Path) -> None:
    """The state of an interrupted FetchContent: cloned, never checked out."""
    _git("clone", "-q", "--no-checkout", str(src), str(dest))
    _git("read-tree", "--empty", cwd=dest)


def test_sets_aside_only_entries_without_checkout(tmp_path: Path) -> None:
    src = _origin(tmp_path)
    pkg = tmp_path / "cache" / "pkg"
    pkg.mkdir(parents=True)
    _git("clone", "-q", str(src), str(pkg / "good"))
    _git("clone", "-q", str(src), str(pkg / "modified"))
    (pkg / "modified" / "a.txt").write_text("local edit\n", encoding="utf-8")
    _incomplete_clone(src, pkg / "nocheckout")
    _git("init", "-q", str(pkg / "nohead"))
    (pkg / "archive").mkdir()  # URL download, not a git checkout
    (pkg / "archive" / "x").write_text("x", encoding="utf-8")

    # NAME is case-insensitive, as in CPM; unknown names are ignored.
    res = _run(_driver(tmp_path, tmp_path / "cache", "Pkg", "absent"))

    names = sorted(p.name for p in pkg.iterdir())
    assert "good" in names and "modified" in names and "archive" in names
    assert "nocheckout" not in names and "nohead" not in names
    aside = [n for n in names if ".incomplete-" in n]
    assert sorted(n.split(".incomplete-")[0] for n in aside) == [
        "nocheckout",
        "nohead",
    ]
    # Set aside, not deleted: the clone is still there under the new name.
    kept = next(pkg.glob("nocheckout.incomplete-*"))
    assert (kept / ".git").exists()
    # Untouched entries keep their content (local edit included).
    assert (pkg / "modified" / "a.txt").read_text(encoding="utf-8") == "local edit\n"
    assert (pkg / "good" / "a.txt").read_text(encoding="utf-8") == "a\n"
    assert "never checked out" in res.stderr

    # Idempotent: a second run finds nothing to do.
    again = _run(_driver(tmp_path, tmp_path / "cache", "pkg"))
    assert "never checked out" not in again.stderr
    assert sorted(p.name for p in pkg.iterdir()) == names


def test_opt_out_leaves_the_cache_alone(tmp_path: Path) -> None:
    src = _origin(tmp_path)
    pkg = tmp_path / "cache" / "pkg"
    pkg.mkdir(parents=True)
    _incomplete_clone(src, pkg / "nocheckout")

    _run(_driver(tmp_path, tmp_path / "cache", "pkg"), "-DGTOPT_CPM_CACHE_GUARD=OFF")

    assert (pkg / "nocheckout").is_dir()
    assert not list(pkg.glob("*.incomplete-*"))


def test_waits_for_cpm_lock_held_by_a_fetch(tmp_path: Path) -> None:
    """A fetch in progress holds <pkg>/cmake.lock: the guard must wait for it
    instead of judging the half-written clone."""
    src = _origin(tmp_path)
    pkg = tmp_path / "cache" / "pkg"
    pkg.mkdir(parents=True)
    _incomplete_clone(src, pkg / "fetching")
    script = _driver(tmp_path, tmp_path / "cache", "pkg")

    with (pkg / "cmake.lock").open("a", encoding="utf-8") as lock:
        fcntl.lockf(lock, fcntl.LOCK_EX)
        proc = subprocess.Popen(  # pylint: disable=consider-using-with
            ["cmake", "-P", str(script)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(1.5)
        assert proc.poll() is None, "guard did not wait for CPM's lock"
        # The "fetch" completes the checkout before releasing the lock.
        _git("checkout", "-q", "--force", "HEAD", "--", ".", cwd=pkg / "fetching")
        fcntl.lockf(lock, fcntl.LOCK_UN)
    _, err = proc.communicate(timeout=60)

    assert proc.returncode == 0, err
    assert (pkg / "fetching" / "a.txt").is_file()
    assert not list(pkg.glob("*.incomplete-*"))
