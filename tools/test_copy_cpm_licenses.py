# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""tools/release/copy_cpm_licenses.sh: every compiled-in CPM dependency
ships its licence file, or the packaging fails (gtopt-lu's MIT OR
Apache-2.0 was missing from the 1.4.x tarballs)."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
SCRIPT = REPO / "tools" / "release" / "copy_cpm_licenses.sh"


def _names() -> list[str]:
    out = subprocess.run(
        [
            sys.executable,
            str(REPO / "tools" / "generate_sbom.py"),
            "--required-cpm-names",
        ],
        check=True,
        capture_output=True,
        text=True,
    ).stdout.split()
    assert "gtopt_lu" in out and "spdlog" in out and "xxhash" in out
    return out


def _fake_build(tmp_path: Path, skip: str = "") -> Path:
    build = tmp_path / "build"
    build.mkdir()
    lines = []
    for name in _names():
        src = tmp_path / "cpm" / name
        src.mkdir(parents=True)
        if name == "gtopt_lu":
            (src / "LICENSE-MIT").write_text("MIT\n", encoding="utf-8")
            (src / "LICENSE-APACHE").write_text("Apache\n", encoding="utf-8")
        elif name != skip:
            (src / "LICENSE").write_text(f"{name}\n", encoding="utf-8")
        lines.append(f"CPM_PACKAGE_{name}_SOURCE_DIR:INTERNAL={src}")
    (build / "CMakeCache.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return build


def _run(build: Path, dest: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(SCRIPT), str(build), str(dest)],
        capture_output=True,
        text=True,
        check=False,
    )


def test_every_required_dependency_licence_is_copied(tmp_path: Path) -> None:
    dest = tmp_path / "third_party"
    out = _run(_fake_build(tmp_path), dest)
    assert out.returncode == 0, out.stderr
    got = {p.name for p in dest.iterdir()}
    assert {"gtopt_lu.LICENSE-MIT", "gtopt_lu.LICENSE-APACHE", "spdlog.LICENSE"} <= got
    for name in _names():
        assert any(n.startswith(f"{name}.") for n in got), name


@pytest.mark.parametrize("skip", ["xxhash", "strong_type"])
def test_missing_licence_fails(tmp_path: Path, skip: str) -> None:
    out = _run(_fake_build(tmp_path, skip=skip), tmp_path / "third_party")
    assert out.returncode != 0
    assert skip in out.stderr


def test_package_scripts_use_it() -> None:
    linux = (REPO / "tools" / "release" / "package_linux.sh").read_text(
        encoding="utf-8"
    )
    windows = (REPO / ".github" / "workflows" / "windows.yml").read_text(
        encoding="utf-8"
    )
    assert "copy_cpm_licenses.sh" in linux
    assert "copy_cpm_licenses.sh" in windows
