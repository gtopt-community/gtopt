# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The HiGHS pin lives in ONE place, tools/highs_pin.sh.

Every shipped artifact (release tarball, sealed package, install.sh, CI)
builds the gtopt fork gtopt-community/HiGHS-dse at the pinned tag and
commit.  install.sh carries a copy of the pin (it runs before any
checkout); these tests fail when a copy drifts or a shipped-artifact
build goes back to upstream ERGO-Code HiGHS.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
PIN_FILE = REPO / "tools" / "highs_pin.sh"

# Builds whose HiGHS is shipped to users or used by CI.
SHIPPED_BUILDS = (
    "install.sh",
    "tools/build_sealed_deps.sh",
    ".github/actions/install-highs/action.yml",
    ".github/workflows/release.yml",
)


def _pairs(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        hit = re.fullmatch(r"(HIGHS_[A-Z0-9_]+)=(\S+)", line.strip())
        if hit:
            out[hit.group(1)] = hit.group(2)
    return out


@pytest.fixture(name="pin")
def fixture_pin() -> dict[str, str]:
    return _pairs(PIN_FILE.read_text(encoding="utf-8"))


def test_pin_file_is_complete(pin: dict[str, str]) -> None:
    for key in (
        "HIGHS_PIN_VERSION",
        "HIGHS_FORK",
        "HIGHS_FORK_TAG",
        "HIGHS_FORK_COMMIT",
        "HIGHS_FORK_URL",
        "HIGHS_UPSTREAM_TAG",
        "HIGHS_UPSTREAM_COMMIT",
        "HIGHS_UPSTREAM_URL",
        "HIGHS_RECIPE",
        "HIGHS_OPENBLAS_TAG",
        "HIGHS_OPENBLAS_COMMIT",
        "HIGHS_OPENBLAS_URL",
    ):
        assert pin.get(key), key
    assert re.fullmatch(r"[0-9a-f]{40}", pin["HIGHS_OPENBLAS_COMMIT"])
    assert pin["HIGHS_OPENBLAS_URL"] == "https://github.com/OpenMathLib/OpenBLAS.git"
    assert re.fullmatch(r"b[0-9]+", pin["HIGHS_RECIPE"])
    assert (
        pin["HIGHS_FORK_TAG"] == f"gtopt-{pin['HIGHS_PIN_VERSION']}-{pin['HIGHS_FORK']}"
    )
    assert pin["HIGHS_UPSTREAM_TAG"] == f"v{pin['HIGHS_PIN_VERSION']}"
    assert re.fullmatch(r"[0-9a-f]{40}", pin["HIGHS_FORK_COMMIT"])
    assert re.fullmatch(r"[0-9a-f]{40}", pin["HIGHS_UPSTREAM_COMMIT"])
    assert pin["HIGHS_FORK_URL"] == "https://github.com/gtopt-community/HiGHS-dse.git"


def test_pin_file_sources_cleanly(pin: dict[str, str]) -> None:
    out = subprocess.run(
        ["bash", "-c", '. "$0" && echo "$HIGHS_FORK_TAG $HIGHS_FORK_COMMIT"', PIN_FILE],
        check=True,
        capture_output=True,
        text=True,
    ).stdout.split()
    assert out == [pin["HIGHS_FORK_TAG"], pin["HIGHS_FORK_COMMIT"]]


def test_install_sh_copy_matches(pin: dict[str, str]) -> None:
    copy = _pairs((REPO / "install.sh").read_text(encoding="utf-8"))
    keys = {
        "HIGHS_PIN_VERSION",
        "HIGHS_FORK",
        "HIGHS_FORK_TAG",
        "HIGHS_FORK_COMMIT",
        "HIGHS_FORK_URL",
        "HIGHS_OPENBLAS_TAG",
        "HIGHS_OPENBLAS_COMMIT",
        "HIGHS_OPENBLAS_URL",
    }
    assert keys <= copy.keys()
    for key in keys:
        assert copy[key] == pin[key], f"install.sh {key} != tools/highs_pin.sh"


def test_cmake_pin_version_matches(pin: dict[str, str]) -> None:
    text = (REPO / "cmake_local" / "FindHiGHS.cmake").read_text(encoding="utf-8")
    hit = re.search(r'set\(GTOPT_HIGHS_PIN_VERSION\s+"([0-9.]+)"', text)
    assert hit and hit.group(1) == pin["HIGHS_PIN_VERSION"]


def test_build_script_fork_table_matches(pin: dict[str, str]) -> None:
    text = (REPO / "tools" / "build_highs_hipo.sh").read_text(encoding="utf-8")
    hit = re.search(
        rf"^\s*{re.escape(pin['HIGHS_FORK'])}\) echo ([0-9a-f]{{40}})",
        text,
        re.MULTILINE,
    )
    assert hit and hit.group(1) == pin["HIGHS_FORK_COMMIT"]


@pytest.mark.parametrize("rel", SHIPPED_BUILDS)
def test_shipped_builds_never_clone_upstream(rel: str) -> None:
    text = (REPO / rel).read_text(encoding="utf-8")
    assert "ERGO-Code/HiGHS.git" not in text, rel
    assert "ae2dc9ee986af5687dc9c0bf2759f3d5e8b558da" not in text, rel


@pytest.mark.parametrize(
    "rel", (".github/actions/install-highs/action.yml", ".github/workflows/release.yml")
)
def test_ci_cache_keys_name_the_fork_commit(rel: str) -> None:
    text = (REPO / rel).read_text(encoding="utf-8")
    keys = re.findall(r"^\s*key: (highs-.+)$", text, re.MULTILINE)
    assert keys, rel
    for key in keys:
        assert "fork-tag" in key and "fork-commit" in key, key
        # A new build recipe (HIGHS_RECIPE) must never restore an old cache.
        assert "outputs.recipe" in key, key


@pytest.mark.parametrize(
    "rel", (".github/actions/install-highs/action.yml", ".github/workflows/release.yml")
)
def test_ci_checks_the_fork_commit(rel: str) -> None:
    text = (REPO / rel).read_text(encoding="utf-8")
    assert re.search(
        r'build_highs_hipo\.sh"?\s*(\\\s*)?--check\s+\S+\s+--fork pinned\b', text
    )


def test_pinned_fork_prefix_names_the_recipe(pin: dict[str, str]) -> None:
    """Every default prefix of the pinned fork is ~/opt/highs-<pin>-<fork>-<recipe>.

    A recipe change (b2: OpenBLAS linked privately, #1162) must land in a
    new prefix: the old one may be in use and fails --check.
    """
    action = (REPO / ".github/actions/install-highs/action.yml").read_text(
        encoding="utf-8"
    )
    assert "highs-$HIGHS_PIN_VERSION-$HIGHS_FORK-$HIGHS_RECIPE" in action
    sandbox = (REPO / "tools/setup_sandbox.sh").read_text(encoding="utf-8")
    assert "${HIGHS_PIN}-${HIGHS_FORK}-${HIGHS_RECIPE}" in sandbox
    build = (REPO / "tools/build_highs_hipo.sh").read_text(encoding="utf-8")
    assert "highs-$PIN-$fork-$HIGHS_RECIPE" in build
    out = subprocess.run(
        [
            "bash",
            "-c",
            '. "$0" && echo "$HIGHS_PIN_VERSION-$HIGHS_FORK-$HIGHS_RECIPE"',
            PIN_FILE,
        ],
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()
    assert (
        out == f"{pin['HIGHS_PIN_VERSION']}-{pin['HIGHS_FORK']}-{pin['HIGHS_RECIPE']}"
    )


# Builds that compile HiPO's OpenBLAS into a shipped libhighs_extras.so.
OPENBLAS_BUILDS = (
    "install.sh",
    "tools/build_highs_hipo.sh",
    "tools/build_sealed_deps.sh",
)


@pytest.mark.parametrize("rel", OPENBLAS_BUILDS)
def test_openblas_is_commit_pinned(rel: str) -> None:
    """HiGHS's FetchContent clones OpenBLAS tag v0.3.30 unverified.

    Every build that ships it must hand HiGHS a checkout it verified
    against HIGHS_OPENBLAS_COMMIT (a moved upstream tag would otherwise
    put other code into every release's libhighs_extras.so).
    """
    text = (REPO / rel).read_text(encoding="utf-8")
    assert "-DFETCHCONTENT_SOURCE_DIR_OPENBLAS=" in text, rel
    assert re.search(r"HIGHS_OPENBLAS_COMMIT|OPENBLAS_COMMIT", text), rel
    assert "tag moved" in text or "expected $OPENBLAS_COMMIT" in text, rel
    # No second, drifting copy of the commit outside the pin (install.sh's
    # copy is checked by test_install_sh_copy_matches).
    if rel != "install.sh":
        assert "993fad6aebbce34a97d3f8c34d6d79d35b64cc48" not in text, rel


def test_build_script_refuses_a_foreign_openblas(tmp_path: Path) -> None:
    """--openblas-src at another commit stops the build before cmake runs."""
    ob = tmp_path / "OpenBLAS"
    ob.mkdir()
    env = {"PATH": "/usr/bin:/bin", "HOME": str(tmp_path), "TMPDIR": str(tmp_path)}
    subprocess.run(["git", "init", "-q", str(ob)], check=True, env=env)
    subprocess.run(
        [
            "git",
            "-C",
            str(ob),
            "-c",
            "user.name=t",
            "-c",
            "user.email=t@t",
            "commit",
            "-q",
            "--allow-empty",
            "-m",
            "x",
        ],
        check=True,
        env=env,
    )
    src = tmp_path / "HiGHS"  # not a git checkout: the HiGHS commit check is skipped
    src.mkdir()
    res = subprocess.run(
        [
            "bash",
            str(REPO / "tools" / "build_highs_hipo.sh"),
            "--prefix",
            str(tmp_path / "prefix"),
            "--src",
            str(src),
            "--work",
            str(tmp_path / "work"),
            "--openblas-src",
            str(ob),
        ],
        capture_output=True,
        text=True,
        env=env,
        check=False,
    )
    assert res.returncode == 1, res.stderr
    assert "OpenBLAS" in res.stderr and "tag moved" in res.stderr
    assert not (tmp_path / "work" / "build").exists()


def test_install_sh_gtlu_pin_is_the_cmake_pin() -> None:
    """`install.sh --all` compiles the gtopt-lu commit CMakeLists.txt pins."""
    cmake = (REPO / "CMakeLists.txt").read_text(encoding="utf-8")
    hit = re.search(
        r"NAME gtopt_lu\s+GIT_REPOSITORY (\S+)\s+VERSION (\S+)\s+GIT_TAG ([0-9a-f]{40})",
        cmake,
    )
    assert hit
    installer = (REPO / "install.sh").read_text(encoding="utf-8")
    assert f"GTLU_REPO={hit[1]}\n" in installer
    assert f"GTLU_TAG=v{hit[2]}\n" in installer
    assert f"GTLU_COMMIT={hit[3]}\n" in installer
