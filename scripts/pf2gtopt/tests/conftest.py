# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared fixtures of the ``pf2gtopt`` tests."""

from __future__ import annotations

import os
from pathlib import Path

import pytest

from pf2gtopt.dgs_reader import DgsFile, read_dgs
from pf2gtopt.network import Network, extract_network

DATA_DIR = Path(__file__).parent / "data"
SYNTHETIC = DATA_DIR / "synthetic.dgs"

#: Public DGS exports (VeraGrid test data, MPL-2.0) kept outside the repo.
EXTERNAL_DIR = Path(
    os.environ.get(
        "PF2GTOPT_DGS_DIR",
        str(Path.home() / "data" / "fuentes" / "powerfactory_dgs" / "veragrid"),
    )
)


@pytest.fixture(scope="session")
def synthetic_path() -> Path:
    """The shipped synthetic DGS file (cp1252)."""
    return SYNTHETIC


@pytest.fixture()
def synthetic_dgs() -> DgsFile:
    """Parsed synthetic DGS file (fresh per test)."""
    return read_dgs(SYNTHETIC)


@pytest.fixture()
def synthetic_net(synthetic_dgs: DgsFile) -> Network:
    """Default extraction of the synthetic case."""
    return extract_network(synthetic_dgs)


def external_dgs(name: str) -> Path:
    """Path of an external DGS export; skips the test when absent."""
    path = EXTERNAL_DIR / name
    if not path.is_file():
        pytest.skip(f"external DGS export not found: {path} (set PF2GTOPT_DGS_DIR)")
    return path
