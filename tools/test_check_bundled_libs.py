# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The release tarball refuses to bundle a host library below its floor.

package_linux.sh copies libzstd (Arrow/Parquet's codec) and the rest of
the non-system closure from the build host into lib/; a copy never gets
distribution security updates.  An earlier audit assumed the tarball did
not bundle zstd: it does, so the CVE-2026-124851 floor must hold.
"""

from __future__ import annotations

import importlib.util
import shutil
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
REL = REPO / "tools" / "release"

_spec = importlib.util.spec_from_file_location(
    "check_bundled_libs", REL / "check_bundled_libs.py"
)
assert _spec and _spec.loader
cbl = importlib.util.module_from_spec(_spec)
sys.modules["check_bundled_libs"] = cbl
_spec.loader.exec_module(cbl)

FLOORS = cbl.parse_floors((REL / "bundled_lib_floors.txt").read_text(encoding="utf-8"))
ZSTD = [("libzstd.so.1", "/usr/lib/x86_64-linux-gnu/libzstd.so.1")]

needs_dpkg = pytest.mark.skipif(
    shutil.which("dpkg") is None, reason="dpkg --compare-versions not available"
)


def _run(pairs, codename, *, dpkg=None, self_version=None, have_dpkg=True):
    return cbl.check(
        pairs,
        FLOORS,
        codename,
        have_dpkg,
        dpkg_lookup=lambda _path: dpkg,
        self_version=lambda _s, _p: self_version,
    )


def test_floor_file_covers_the_release_runner() -> None:
    rows = {(f.soname_prefix, f.codename) for f in FLOORS}
    # release.yml builds on ubuntu-24.04 (noble); an upstream floor for
    # every other host.
    assert ("libzstd.so", "noble") in rows
    assert ("libzstd.so", "*") in rows


@needs_dpkg
def test_noble_unpatched_zstd_is_refused() -> None:
    _, errors = _run(ZSTD, "noble", dpkg=("libzstd1:amd64", "1.5.5+dfsg2-2build1.1"))
    assert errors and "CVE-2026-124851" in errors[0]


@needs_dpkg
def test_noble_patched_zstd_ships() -> None:
    report, errors = _run(
        ZSTD, "noble", dpkg=("libzstd1:amd64", "1.5.5+dfsg2-2ubuntu0.1")
    )
    assert not errors
    assert report == ["libzstd.so.1\tlibzstd1:amd64\t1.5.5+dfsg2-2ubuntu0.1\tdpkg"]


@needs_dpkg
def test_unsupported_release_falls_back_to_upstream_floor() -> None:
    # Ubuntu 25.10: unpatched 1.5.7, no row of its own.
    _, errors = _run(ZSTD, "questing", dpkg=("libzstd1:amd64", "1.5.7+dfsg-1build2"))
    assert errors and "below 1.6.0" in errors[0]
    _, errors = _run(ZSTD, "questing", dpkg=("libzstd1:amd64", "1.6.0-1"))
    assert not errors


def test_without_dpkg_the_library_reports_its_version() -> None:
    _, errors = _run(ZSTD, "", self_version="1.5.7", have_dpkg=False)
    assert errors and "below 1.6.0" in errors[0]
    _, errors = _run(ZSTD, "", self_version="1.6.0", have_dpkg=False)
    assert not errors


def test_unknown_version_of_a_floored_library_is_refused() -> None:
    _, errors = _run(ZSTD, "noble", dpkg=None, self_version=None)
    assert errors and "cannot establish" in errors[0]


def test_unfloored_library_of_unknown_version_ships() -> None:
    report, errors = _run(
        [("libhighs.so.1", "/opt/highs/lib/libhighs.so.1")], "noble", dpkg=None
    )
    assert not errors
    assert report == ["libhighs.so.1\t-\tunknown\tunknown"]


def test_package_script_runs_the_check_before_archiving() -> None:
    text = (REL / "package_linux.sh").read_text(encoding="utf-8")
    call = text.index("check_bundled_libs.py")
    assert "bundled_lib_floors.txt" in text[call : call + 300]
    assert call < text.index('say "Creating archives"')


def test_release_readme_example_uses_a_private_temp_dir() -> None:
    """The tarball README must not send users to a fixed, shared /tmp path.

    `cp -r ... /tmp/c0 && cd /tmp/c0` copies into (and runs a case from) a
    directory another local user may have created first, with planted
    files such as an auto-discovered solvers/<solver>.prm.
    """
    text = (REL / "README-binary.txt.in").read_text(encoding="utf-8")
    assert "/tmp/" not in text
    assert "mktemp -d" in text


def test_hipo_component_licences_ship() -> None:
    """#1214: AMD (BSD-3), RCM (MIT), METIS and QDLDL (Apache-2.0) are
    compiled into libhighs_extras.so: their licence texts are kept in the
    tree and package_linux.sh copies them into the tarball with HiPO."""
    hipo = REL / "third_party" / "hipo"
    amd = (hipo / "AMD.License.txt").read_text(encoding="utf-8")
    assert "Timothy A. Davis" in amd and "BSD 3-clause" in amd
    assert "Redistributions in binary form must reproduce" in amd
    rcm = (hipo / "RCM.LICENSE").read_text(encoding="utf-8")
    assert "Alan George, Joseph Liu, John Burkardt" in rcm
    assert "Permission is hereby granted" in rcm
    apache = (hipo / "Apache-2.0.txt").read_text(encoding="utf-8")
    assert "Apache License" in apache and "Version 2.0" in apache
    notice = (hipo / "NOTICE.txt").read_text(encoding="utf-8")
    for name in ("AMD", "RCM", "METIS", "QDLDL"):
        assert name in notice, name
    pkg = (REL / "package_linux.sh").read_text(encoding="utf-8")
    assert "tools/release/third_party/hipo" in pkg
    assert "third_party/HiPO/" in pkg
    for f in ("AMD.License.txt", "RCM.LICENSE", "Apache-2.0.txt", "NOTICE.txt"):
        assert f in pkg, f
