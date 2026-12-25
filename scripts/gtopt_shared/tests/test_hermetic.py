# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for:mod:`gtopt_shared.testing.hermetic`."""

from __future__ import annotations

import importlib.metadata
import json
import sys
from pathlib import Path

import pytest

from gtopt_shared.testing import hermetic

SCRIPTS = Path(hermetic.__file__).resolve().parents[2]


def _dist(
    site: Path, name: str, version: str = "1.1.0", editable: Path | None = None
) -> importlib.metadata.Distribution:
    info = site / f"{name.replace('-', '_')}-{version}.dist-info"
    info.mkdir(parents=True)
    (info / "METADATA").write_text(
        f"Metadata-Version: 2.1\nName: {name}\nVersion: {version}\n",
        encoding="utf-8",
    )
    if editable is not None:
        (info / "direct_url.json").write_text(
            json.dumps({"url": editable.as_uri(), "dir_info": {"editable": True}}),
            encoding="utf-8",
        )
    return importlib.metadata.PathDistribution(info)


def test_this_session_is_hermetic() -> None:
    assert not hermetic.problems(SCRIPTS)


def test_allowed_values() -> None:
    assert not hermetic.allowed({})
    assert not hermetic.allowed({hermetic.ALLOW_ENV: ""})
    assert not hermetic.allowed({hermetic.ALLOW_ENV: "0"})
    assert hermetic.allowed({hermetic.ALLOW_ENV: "1"})


def test_checkout_packages(tmp_path: Path) -> None:
    for name in ("pkg_a", "not-an-identifier", "no_init"):
        (tmp_path / name).mkdir()
    (tmp_path / "pkg_a" / "__init__.py").write_text("", encoding="utf-8")
    (tmp_path / "not-an-identifier" / "__init__.py").write_text("", encoding="utf-8")
    (tmp_path / "file.py").write_text("", encoding="utf-8")
    assert hermetic.checkout_packages(tmp_path) == ["pkg_a"]
    assert "gtopt_shared" in hermetic.checkout_packages(SCRIPTS)


def test_foreign_package_is_reported(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    stale = tmp_path / "site" / "gtopt_hermetic_probe_pkg"
    stale.mkdir(parents=True)
    (stale / "__init__.py").write_text("", encoding="utf-8")
    monkeypatch.syspath_prepend(str(tmp_path / "site"))
    out = hermetic.foreign_packages(SCRIPTS, ["gtopt_hermetic_probe_pkg"])
    assert out == [("gtopt_hermetic_probe_pkg", stale / "__init__.py")]


def test_imported_module_outside_checkout(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fake = type(sys)("gtopt_hermetic_probe_mod")
    fake.__file__ = str(tmp_path / "x.py")
    monkeypatch.setitem(sys.modules, "gtopt_hermetic_probe_mod", fake)
    assert hermetic.foreign_packages(SCRIPTS, ["gtopt_hermetic_probe_mod"]) == [
        ("gtopt_hermetic_probe_mod", tmp_path / "x.py")
    ]
    # A module without __file__ (built-in style) is not reported.
    bare = type(sys)("gtopt_hermetic_probe_bare")
    monkeypatch.setitem(sys.modules, "gtopt_hermetic_probe_bare", bare)
    assert not hermetic.foreign_packages(SCRIPTS, ["gtopt_hermetic_probe_bare"])


def test_missing_and_builtin_packages_are_not_foreign() -> None:
    assert not hermetic.foreign_packages(SCRIPTS, ["no_such_pkg_hermetic_xyz"])
    assert not hermetic.foreign_packages(SCRIPTS, ["sys"])
    assert not hermetic.foreign_packages(SCRIPTS, ["gtopt_shared"])


def test_namespace_package_location(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    ns = tmp_path / "site" / "gtopt_hermetic_probe_ns"
    ns.mkdir(parents=True)
    monkeypatch.syspath_prepend(str(tmp_path / "site"))
    out = hermetic.foreign_packages(SCRIPTS, ["gtopt_hermetic_probe_ns"])
    assert out == [("gtopt_hermetic_probe_ns", ns)]


def test_stray_distributions(tmp_path: Path) -> None:
    site = tmp_path / "site"
    stale = _dist(site, "gtopt-scripts")
    other = _dist(site, "numpy", "2.0")
    mine = _dist(site / "e1", "gtopt-guiservice", "1.0", editable=SCRIPTS)
    elsewhere = _dist(
        site / "e2", "gtopt_scripts", "2.0", editable=tmp_path / "other" / "scripts"
    )
    out = hermetic.stray_distributions(SCRIPTS, [stale, other, mine, elsewhere])
    labels = [label for label, _ in out]
    assert labels[0] == "gtopt-scripts 1.1.0"
    assert out[0][1] == site
    assert labels[1].startswith("gtopt_scripts 2.0 (editable: ")
    assert len(out) == 2


def _egg_info(
    where: Path, name: str = "gtopt_scripts"
) -> importlib.metadata.Distribution:
    info = where / f"{name}.egg-info"
    info.mkdir(parents=True)
    (info / "PKG-INFO").write_text(
        "Metadata-Version: 2.1\nName: gtopt-scripts\nVersion: 1.1.0\n",
        encoding="utf-8",
    )
    return importlib.metadata.PathDistribution(info)


def test_in_tree_egg_info_is_not_stray(tmp_path: Path) -> None:
    """``uv pip install -e ./scripts`` leaves ``scripts/*.egg-info``."""
    scripts = tmp_path / "repo" / "scripts"
    in_tree = _egg_info(scripts)
    assert not hermetic.stray_distributions(scripts, [in_tree])


def test_egg_info_outside_checkout_is_stray(tmp_path: Path) -> None:
    scripts = tmp_path / "repo" / "scripts"
    scripts.mkdir(parents=True)
    outside = _egg_info(tmp_path / "elsewhere")
    out = hermetic.stray_distributions(scripts, [outside])
    assert out == [("gtopt-scripts 1.1.0", tmp_path / "elsewhere")]


def test_site_packages_inside_checkout_is_stray(tmp_path: Path) -> None:
    """A non-editable install into ``<checkout>/.venv`` is a copy: stray."""
    scripts = tmp_path / "repo" / "scripts"
    scripts.mkdir(parents=True)
    site = tmp_path / "repo" / ".venv" / "lib" / "python3.12" / "site-packages"
    copy = _dist(site, "gtopt-scripts")
    out = hermetic.stray_distributions(scripts, [copy])
    assert out == [("gtopt-scripts 1.1.0", site)]


def test_editable_target_edge_cases(tmp_path: Path) -> None:
    info = tmp_path / "gtopt_x-1.dist-info"
    info.mkdir()
    (info / "METADATA").write_text("Name: gtopt-x\nVersion: 1\n", encoding="utf-8")
    dist = importlib.metadata.PathDistribution(info)
    assert hermetic._editable_target(dist) is None  # noqa: SLF001
    (info / "direct_url.json").write_text("{not json", encoding="utf-8")
    assert hermetic._editable_target(dist) is None  # noqa: SLF001
    (info / "direct_url.json").write_text(
        json.dumps({"url": "https://x/y", "dir_info": {"editable": True}}),
        encoding="utf-8",
    )
    assert hermetic._editable_target(dist) is None  # noqa: SLF001
    (info / "direct_url.json").write_text(
        json.dumps({"url": "file:///a/b", "dir_info": {}}), encoding="utf-8"
    )
    assert hermetic._editable_target(dist) is None  # noqa: SLF001


def test_problems_and_report(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    stale = _dist(tmp_path / "site", "gtopt-scripts")
    monkeypatch.setattr(
        hermetic.importlib.metadata, "distributions", lambda: iter([stale])
    )
    msgs = hermetic.problems(SCRIPTS)
    assert msgs == [
        f"gtopt distribution gtopt-scripts 1.1.0 is installed at {tmp_path / 'site'}"
    ]
    text = hermetic.report(SCRIPTS, msgs)
    assert "not hermetic" in text
    assert hermetic.ALLOW_ENV in text
    assert "pip uninstall" in text
