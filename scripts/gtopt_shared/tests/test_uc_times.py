# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Minimum up time by start type: the one-number readers."""

from __future__ import annotations

import pytest

from gtopt_shared.uc_times import (
    cyclic_min_up_time,
    has_min_up_by_type,
    initial_min_up_time,
    longest_min_up_time,
    min_up_times,
)

U3 = {
    "hot_start_time": 8,
    "cold_start_time": 48,
    "hot_min_up_time": 20,
    "warm_min_up_time": 36,
    "cold_min_up_time": 40,
}


def test_single_time_is_kept() -> None:
    """Without times by type every reader returns min_up_time."""
    uc = {"min_up_time": 5, "initial_start_type": "hot"}
    assert not has_min_up_by_type(uc)
    assert min_up_times(uc) == (5.0, 5.0, 5.0)
    assert longest_min_up_time(uc) == 5.0
    assert initial_min_up_time(uc) == 5.0
    assert cyclic_min_up_time(uc, 24.0) == 5.0


def test_unset_is_zero() -> None:
    """No minimum up time at all; a non-numeric value counts as unset."""
    assert longest_min_up_time({}) == 0.0
    assert initial_min_up_time({"initial_start_type": "warm"}) == 0.0
    assert longest_min_up_time({"min_up_time": True}) == 0.0


def test_times_by_type() -> None:
    """The initial type selects its time; unknown = the longest."""
    assert has_min_up_by_type(U3)
    assert longest_min_up_time(U3) == 40.0
    assert initial_min_up_time(U3) == 40.0
    assert initial_min_up_time({**U3, "initial_start_type": "hot"}) == 20.0
    partial = {"min_up_time": 3, "cold_min_up_time": 9}
    assert min_up_times(partial) == (3.0, 3.0, 9.0)


@pytest.mark.parametrize(
    ("cycle", "hours"), [(168.0, 40.0), (48.0, 36.0), (24.0, 36.0), (8.0, 20.0)]
)
def test_cycle_excludes_types_that_cannot_occur(cycle: float, hours: float) -> None:
    """A cold start needs 48 h offline: impossible in a 48 h cycle."""
    assert cyclic_min_up_time(U3, cycle) == hours


def test_cycle_without_thresholds_takes_the_longest() -> None:
    """Types that cannot be told apart: the longest time."""
    assert cyclic_min_up_time({"cold_min_up_time": 9}, 4.0) == 9.0
