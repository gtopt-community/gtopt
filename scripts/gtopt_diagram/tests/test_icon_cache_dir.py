# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The PNG icon cache lives in a private, per-process temp directory."""

from __future__ import annotations

import os
import shutil
import stat
import tempfile
from pathlib import Path

import pytest

from gtopt_diagram import _svg_constants as sc


def test_icon_dir_is_private_and_unpredictable() -> None:
    d = Path(sc._icon_cache_dir())
    assert d != Path(tempfile.gettempdir()) / "gtopt_icons"
    assert d.name.startswith("gtopt_icons_")
    assert stat.S_IMODE(d.stat().st_mode) == 0o700
    assert d.stat().st_uid == os.getuid()
    assert sc._icon_cache_dir() == str(d)  # reused within the process


def test_icon_png_recreated_after_dir_removal() -> None:
    pytest.importorskip("cairosvg")
    first = sc._icon_png_path("bus")
    assert first is not None and Path(first).is_file()
    assert Path(first).parent == Path(sc._icon_cache_dir())
    shutil.rmtree(Path(first).parent)
    second = sc._icon_png_path("bus")
    assert second is not None and Path(second).is_file()
    assert Path(second).parent != Path(first).parent
    assert sc._icon_png_path("no-such-icon-kind") is None
