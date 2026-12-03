# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared fixtures of the gtopt_opsim tests."""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_opsim.config import Scenario, apply_overrides, scenario_from_dict
from gtopt_opsim.examples import example_scenario


def make_scenario(*overrides: str, **sections: Any) -> Scenario:
    """The example scenario with ``key=value`` overrides / replaced sections."""
    data = example_scenario()
    data.update(sections)
    return scenario_from_dict(apply_overrides(data, list(overrides)))


@pytest.fixture(name="example")
def fixture_example() -> dict[str, Any]:
    """A fresh copy of the example scenario dict."""
    return example_scenario()
