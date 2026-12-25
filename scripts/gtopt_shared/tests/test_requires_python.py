# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``requires-python`` agrees with the pinned dependencies (T-PKG-PY, #1214).

The 1.4.0 package declared ``requires-python = ">=3.8"`` while it pinned
``pyarrow>=26`` (Python >= 3.11) and already used ``match``: pip on 3.10
would resolve, then fail to install or import.  Offline and fast: the
floor of ``requires-python`` must reach the Python floor of the lowest release each pin admits
(:data:`KNOWN_FLOORS`).  The ``Requires-Python`` of an installed
dependency is not used: an open pin (``scipy>=1.10``) admits releases
that need a newer Python than ours, and pip then picks an older one.

The wheel itself (installed into a venv without ``PYTHONPATH`` and
imported with ``python -I``) is checked by ``test_wheel_package_data.py``
(``-m wheel``).
"""

from __future__ import annotations

import tomllib
from pathlib import Path

import pytest

packaging_version = pytest.importorskip("packaging.version")
packaging_specifiers = pytest.importorskip("packaging.specifiers")
packaging_requirements = pytest.importorskip("packaging.requirements")

PYPROJECT = Path(__file__).resolve().parents[2] / "pyproject.toml"

#: package -> (first major of the pin that needs it, Python floor).
KNOWN_FLOORS: dict[str, tuple[int, str]] = {
    "pyarrow": (26, "3.11"),  # pyarrow 26 dropped Python 3.10
}


def _project() -> dict:
    with PYPROJECT.open("rb") as fh:
        return tomllib.load(fh)["project"]


def _python_floor() -> object:
    spec = packaging_specifiers.SpecifierSet(_project()["requires-python"])
    floors = [
        packaging_version.Version(s.version)
        for s in spec
        if s.operator in (">=", "==", "~=")
    ]
    assert floors, f"requires-python {spec} has no lower bound"
    return max(floors)


def _pins() -> list:
    return [packaging_requirements.Requirement(d) for d in _project()["dependencies"]]


def test_requires_python_reaches_the_known_dependency_floors() -> None:
    floor = _python_floor()
    for req in _pins():
        known = KNOWN_FLOORS.get(req.name.lower())
        if known is None:
            continue
        major, needs = known
        lows = [
            packaging_version.Version(s.version)
            for s in req.specifier
            if s.operator in (">=", "==", "~=")
        ]
        if lows and max(lows).major >= major:
            assert floor >= packaging_version.Version(needs), (
                f"{req} needs Python >= {needs}; requires-python allows {floor}"
            )
