# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every CLI package under ``scripts/`` is packaged, installed and linted.

A package with a ``__main__.py`` is a command-line tool.  It must be in
``[tool.setuptools.packages.find] include`` (or ``pip install ./scripts``
drops it), have a ``[project.scripts]`` entry (or it is not on PATH), be
in isort's ``known_first_party``, and its ``tests/`` must be in
``testpaths`` (pdftables2gtopt landed with none of them).
"""

from __future__ import annotations

import fnmatch
import tomllib
from pathlib import Path

import pytest

SCRIPTS_DIR = Path(__file__).resolve().parents[1]

#: CLI packages reachable only as ``python -m <pkg>`` on purpose (developer
#: tools / data builders; see tests/test_public_cli.py).  A new entry needs
#: a reason.
NOT_CONSOLE_SCRIPTS = {
    "gtopt_field_extractor": "developer tool, python -m only",
    "model_import": "developer tool, python -m only",
}


def _pyproject() -> dict:
    with (SCRIPTS_DIR / "pyproject.toml").open("rb") as fh:
        return tomllib.load(fh)


def _cli_packages() -> list[str]:
    return sorted(
        p.name
        for p in SCRIPTS_DIR.iterdir()
        if (p / "__init__.py").is_file() and (p / "__main__.py").is_file()
    )


CLI_PACKAGES = _cli_packages()


def test_cli_packages_found() -> None:
    assert "plp2gtopt" in CLI_PACKAGES
    assert "pdftables2gtopt" in CLI_PACKAGES


@pytest.mark.parametrize("pkg", CLI_PACKAGES)
def test_cli_package_is_packaged(pkg: str) -> None:
    include = _pyproject()["tool"]["setuptools"]["packages"]["find"]["include"]
    assert any(fnmatch.fnmatchcase(pkg, pat) for pat in include), (
        f"{pkg} is missing from [tool.setuptools.packages.find] include"
    )


@pytest.mark.parametrize("pkg", CLI_PACKAGES)
def test_cli_package_has_console_script(pkg: str) -> None:
    if pkg in NOT_CONSOLE_SCRIPTS:
        pytest.skip(NOT_CONSOLE_SCRIPTS[pkg])
    targets = {
        v.split(":", 1)[0].split(".", 1)[0]
        for v in _pyproject()["project"]["scripts"].values()
    }
    assert pkg in targets, f"{pkg} has a __main__.py but no [project.scripts] entry"


@pytest.mark.parametrize("pkg", CLI_PACKAGES)
def test_cli_package_is_first_party(pkg: str) -> None:
    if pkg in NOT_CONSOLE_SCRIPTS:
        pytest.skip(NOT_CONSOLE_SCRIPTS[pkg])
    isort = _pyproject()["tool"]["isort"]
    assert pkg in isort["known_first_party"], f"{pkg} not in known_first_party"


@pytest.mark.parametrize("pkg", CLI_PACKAGES)
def test_cli_package_tests_are_collected(pkg: str) -> None:
    tests = SCRIPTS_DIR / pkg / "tests"
    if not tests.is_dir():
        pytest.skip(f"{pkg} has no tests/ directory")
    testpaths = _pyproject()["tool"]["pytest"]["ini_options"]["testpaths"]
    assert f"{pkg}/tests" in testpaths, f"{pkg}/tests is not in testpaths"


def test_not_console_scripts_are_cli_packages() -> None:
    """The exemption list holds no stale names."""
    assert set(NOT_CONSOLE_SCRIPTS) <= set(CLI_PACKAGES)


def test_requires_python_matches_the_dependencies() -> None:
    """[regresión] ``requires-python = ">=3.8"`` let pip pick the package
    on interpreters where pyarrow>=26 (3.11+) and ``zip(strict=)`` (3.10+)
    do not exist."""
    spec = _pyproject()["project"]["requires-python"].replace(" ", "")
    assert spec.startswith(">="), spec
    major, minor = (int(x) for x in spec[2:].split(".")[:2])
    assert (major, minor) >= (3, 11), spec


def test_every_package_is_measured_by_coverage() -> None:
    """[regresión] almeida2gtopt, pdftables2gtopt and model_import were not
    in [tool.coverage.run] source, so the per-package gate never saw them."""
    source = set(_pyproject()["tool"]["coverage"]["run"]["source"])
    packages = {p.name for p in SCRIPTS_DIR.iterdir() if (p / "__init__.py").is_file()}
    assert not sorted(packages - source)
