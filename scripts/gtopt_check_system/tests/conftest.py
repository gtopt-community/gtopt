# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures of the gtopt_check_system tests (synthetic, offline)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_system._case import SystemCase, load_case
from gtopt_check_system._reference import Reference, load_reference
from gtopt_check_system.tests import _fixtures as fx


@pytest.fixture(name="inputs")
def fixture_inputs(tmp_path: Path) -> dict[str, Path]:
    """Every input file of a full run."""
    case = fx.write_case(tmp_path / "case")
    return {
        "case": case,
        "peer": fx.write_case(tmp_path / "peer", "peer", peer=True),
        "network": fx.write_reference(tmp_path / "net"),
        "cne": fx.write_cne(tmp_path / "cne.xlsx"),
        "substations": fx.write_substations(tmp_path / "api"),
        "centrals": fx.write_centrals(tmp_path / "centrales.json"),
        "turbines": fx.write_turbines(tmp_path / "turb"),
        "verified": fx.write_verified(tmp_path / "verified.csv"),
        "results": fx.write_results(
            tmp_path / "res", json.loads(case.read_text(encoding="utf-8"))
        ),
        "out": tmp_path / "out",
    }


@pytest.fixture(name="case")
def fixture_case(inputs: dict[str, Path]) -> SystemCase:
    return load_case(inputs["case"])


@pytest.fixture(name="peer")
def fixture_peer(inputs: dict[str, Path]) -> SystemCase:
    return load_case(inputs["peer"])


@pytest.fixture(name="ref")
def fixture_ref(inputs: dict[str, Path], monkeypatch: Any) -> Reference:
    """Reference with the fake Infotécnica cache (BESS, series caps, pnet)."""
    import infotec2gtopt._fetch as fetch_mod  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(fetch_mod, "fetch", lambda client, lists: fx.FakeRaw())
    return load_reference(inputs["network"], inputs["network"].parent / "cache")
