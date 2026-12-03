"""gtopt solves the hand-checkable mini cases to their hand-derived optimum.

``test_cases_library`` checks the reference values themselves; this
tier solves the converted cases with HiGHS and compares the objective.
Skips without a gtopt binary (``GTOPT_BIN``).
"""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from tcheby2gtopt.mini_cases import (
    MINI_CASES,
    build_mini,
    expected_block_objective,
    expected_point_objective,
)

pytestmark = pytest.mark.integration


def _solve(planning: dict, tmp_path: Path) -> float:
    gtopt = gtopt_binary()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    case_json = tmp_path / "case.json"
    case_json.write_text(json.dumps(planning), encoding="utf-8")
    return solve_cost(gtopt, case_json, tmp_path / "out")


@pytest.mark.parametrize("name", sorted(MINI_CASES))
def test_block_mini_case_hits_hand_objective(name: str, tmp_path: Path) -> None:
    cost = _solve(build_mini(name, "block"), tmp_path)
    assert cost == pytest.approx(expected_block_objective(name), rel=1e-6)


@pytest.mark.parametrize(
    "name", sorted(n for n in MINI_CASES if expected_point_objective(n) is not None)
)
def test_point_mini_case_hits_closed_form(name: str, tmp_path: Path) -> None:
    expected = expected_point_objective(name)
    assert expected is not None
    cost = _solve(build_mini(name, "point"), tmp_path)
    assert cost == pytest.approx(expected, rel=1e-6)
