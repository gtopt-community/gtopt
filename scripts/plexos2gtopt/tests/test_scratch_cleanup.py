# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`plexos2gtopt._scratch` scratch-dir cleanup (issue #1084)."""

from __future__ import annotations

import shutil
import tempfile
from collections.abc import Iterator
from pathlib import Path

import pytest

from plexos2gtopt import _scratch
from plexos2gtopt._scratch import (
    keep_scratch,
    make_private_dirs,
    scratch_dir,
    scratch_root,
)


@pytest.fixture(name="home_tmp")
def _home_tmp(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    """HOME -> ``tmp_path/home``; ``tempfile.tempdir`` must stay empty."""
    guard = tmp_path / "system_tmp"
    guard.mkdir()
    monkeypatch.setenv("HOME", str(tmp_path / "home"))
    monkeypatch.setattr(tempfile, "tempdir", str(guard))
    return guard


@pytest.fixture
def made_dirs() -> Iterator[list[Path]]:
    dirs: list[Path] = []
    yield dirs
    for d in dirs:
        shutil.rmtree(d, ignore_errors=True)


def test_scratch_dir_creates_unique_prefixed_dir(
    made_dirs: list[Path], tmp_path: Path, home_tmp: Path
) -> None:
    d1 = scratch_dir("test_scratch_")
    d2 = scratch_dir("test_scratch_")
    made_dirs.extend([d1, d2])
    assert d1.is_dir() and d2.is_dir()
    assert d1 != d2
    assert d1.name.startswith("test_scratch_")
    # Under ~/tmp/gtopt/plexos2gtopt, never in tempfile.gettempdir().
    assert d1.parent == tmp_path / "home" / "tmp" / "gtopt" / "plexos2gtopt"
    assert not list(home_tmp.iterdir())


def test_scratch_root_private(tmp_path: Path, home_tmp: Path) -> None:
    root = scratch_root()
    assert root == tmp_path / "home" / "tmp" / "gtopt" / "plexos2gtopt"
    for comp in (root.parent.parent, root.parent, root):
        assert comp.stat().st_mode & 0o777 == 0o700
    assert scratch_root() == root  # idempotent
    assert make_private_dirs(root) == root
    assert not list(home_tmp.iterdir())


def test_scratch_dir_registers_atexit_cleanup(
    monkeypatch: pytest.MonkeyPatch, made_dirs: list[Path]
) -> None:
    registered: list[tuple[tuple[object, ...], dict[str, object]]] = []
    monkeypatch.setattr(
        _scratch.atexit, "register", lambda *a, **k: registered.append((a, k))
    )
    d = scratch_dir("test_scratch_")
    made_dirs.append(d)
    assert len(registered) == 1
    args, kwargs = registered[0]
    assert args[0] is shutil.rmtree
    assert args[1] == d
    assert kwargs.get("ignore_errors") is True


def test_keep_scratch_skips_registration(
    monkeypatch: pytest.MonkeyPatch, made_dirs: list[Path]
) -> None:
    registered: list[tuple[tuple[object, ...], dict[str, object]]] = []
    monkeypatch.setattr(
        _scratch.atexit, "register", lambda *a, **k: registered.append((a, k))
    )
    monkeypatch.setenv(_scratch._KEEP_ENV, "1")  # pylint: disable=protected-access
    assert keep_scratch() is True
    d = scratch_dir("test_scratch_")
    made_dirs.append(d)
    assert not registered


@pytest.mark.parametrize("value", ["0", "", "off", "false", "no"])
def test_keep_scratch_disabled_values(
    monkeypatch: pytest.MonkeyPatch, value: str
) -> None:
    monkeypatch.setenv(_scratch._KEEP_ENV, value)  # pylint: disable=protected-access
    assert keep_scratch() is False
