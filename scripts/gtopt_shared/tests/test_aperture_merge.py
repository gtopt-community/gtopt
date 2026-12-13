# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Merging repeated apertures / rebuilding the snowmelt block (shared)."""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_shared.aperture_merge import (
    DEFAULT_SNOWMELT_APERTURES,
    PHASE_PROBABILITIES_FIELD,
    SNOWMELT_APERTURE_MODES,
    aperture_probability_factor,
    hydrology_apertures,
    hydrology_weights,
    merged_probabilities,
    rebuild_repeated_block,
    set_phase_apertures,
)


def test_modes() -> None:
    """rebuild is the default; keep is the legacy one."""
    assert SNOWMELT_APERTURE_MODES == ("rebuild", "keep")
    assert DEFAULT_SNOWMELT_APERTURES == "rebuild"
    assert PHASE_PROBABILITIES_FIELD == "aperture_probabilities"


def test_probability_factor_as_gtopt_reads_it() -> None:
    """Missing / non-positive -> 1."""
    assert aperture_probability_factor({}) == 1.0
    assert aperture_probability_factor({"probability_factor": None}) == 1.0
    assert aperture_probability_factor({"probability_factor": 0.0}) == 1.0
    assert aperture_probability_factor({"probability_factor": 0.2}) == 0.2


def test_merge_sums_the_copies() -> None:
    """25 copies of h1 + 2 dry ones: 25/27, 1/27, 1/27."""
    by_uid = {u: {"uid": u, "source_scenario": 1} for u in range(11, 35)}
    by_uid.update({h: {"uid": h, "source_scenario": h} for h in (1, 3, 4)})
    probs, counts = merged_probabilities([1, *range(11, 35), 3, 4], by_uid)
    assert probs == pytest.approx({1: 25 / 27, 3: 1 / 27, 4: 1 / 27})
    assert counts == {1: 25, 3: 1, 4: 1}
    assert sum(probs.values()) == pytest.approx(1.0)


def test_merge_uses_factors_and_unknown_uids() -> None:
    """Non-positive factor counts 1; an unknown uid is its own hydrology."""
    probs, counts = merged_probabilities(
        [7, 7, 8], {7: {"source_scenario": 5, "probability_factor": -1.0}}
    )
    assert probs == pytest.approx({5: 2 / 3, 8: 1 / 3})
    assert counts == {5: 2, 8: 1}


def test_merge_with_phase_weights() -> None:
    """Phase.aperture_probabilities replaces the factors."""
    by_uid = {1: {"source_scenario": 1}, 2: {"source_scenario": 2}}
    probs, counts = merged_probabilities([1, 2, 1], by_uid, [0.5, 0.25, 0.25])
    assert probs == pytest.approx({1: 0.75, 2: 0.25})
    assert counts == {1: 2, 2: 1}
    with pytest.raises(ValueError, match="2 values for 3 apertures"):
        merged_probabilities([1, 2, 1], by_uid, [0.5, 0.5])
    assert merged_probabilities([1], by_uid, [0.0]) == ({}, {1: 1})


def test_rebuild_shares_the_block_mass() -> None:
    """Block mass 25/27 spread uniformly over h1..h4; extras keep theirs."""
    probs = {1: 25 / 27, 3: 1 / 27, 4: 1 / 27}
    counts = {1: 25, 3: 1, 4: 1}
    out = rebuild_repeated_block(probs, counts, [1, 2, 3, 4], {})
    share = 25 / 27 / 4
    assert out == pytest.approx(
        {1: share, 2: share, 3: 1 / 27 + share, 4: 1 / 27 + share}
    )
    assert sum(out.values()) == pytest.approx(1.0)


def test_rebuild_weighted_and_edge_cases() -> None:
    """Scenario weights; no block / no hydrologies / zero weights."""
    out = rebuild_repeated_block({2: 1.0}, {2: 2}, [1, 2], {1: 3.0, 2: 1.0})
    assert out == pytest.approx({1: 0.75, 2: 0.25})
    assert rebuild_repeated_block({1: 1.0}, {1: 1}, [1, 2], {}) == {1: 1.0}
    assert rebuild_repeated_block({1: 1.0}, {1: 2}, [], {}) == {1: 1.0}
    assert rebuild_repeated_block({1: 1.0}, {1: 2}, [1, 2], {1: 0.0}) == {
        1: 0.5,
        2: 0.5,
    }


def test_hydrology_weights() -> None:
    """Distinct active sources; scenario weights only when all weighed."""
    aps: list[dict[str, Any]] = [
        {"uid": 1, "source_scenario": 10},
        {"uid": 2, "source_scenario": 20},
        {"uid": 3, "source_scenario": 10},
        {"uid": 4, "source_scenario": 30, "active": False},
    ]
    scen = [
        {"uid": 10, "probability_factor": 3.0},
        {"uid": 20, "probability_factor": 1.0},
    ]
    assert hydrology_weights(aps, scen) == ([10, 20], {10: 3.0, 20: 1.0})
    assert hydrology_weights(aps, scen[:1]) == ([10, 20], {})
    assert hydrology_weights([], scen) == ([], {})


def test_hydrology_apertures_first_active_entry() -> None:
    """Each source maps to its first active aperture uid."""
    aps = [
        {"uid": 5, "source_scenario": 1, "active": 0},
        {"uid": 6, "source_scenario": 1},
        {"uid": 7, "source_scenario": 1},
        {"uid": 8},
    ]
    assert hydrology_apertures(aps) == {1: 6, 8: 8}


def test_set_phase_apertures_writes_only_non_default() -> None:
    """Uniform = gtopt's default: no field; otherwise parallel weights."""
    by_uid = {u: {"uid": u, "probability_factor": 0.5} for u in (1, 2, 3)}
    phase: dict[str, Any] = {PHASE_PROBABILITIES_FIELD: [1.0]}
    assert not set_phase_apertures(phase, [3, 1], {3: 0.5, 1: 0.5}, by_uid)
    assert phase == {"apertures": [3, 1]}
    assert set_phase_apertures(phase, [3, 1], {3: 0.25, 1: 0.75}, by_uid)
    assert phase[PHASE_PROBABILITIES_FIELD] == [0.25, 0.75]
    # non-uniform factors make uniform probabilities a real override
    by_uid[3]["probability_factor"] = 2.0
    assert set_phase_apertures(phase, [3, 1], {3: 0.5, 1: 0.5}, by_uid)
    assert not set_phase_apertures(phase, [], {}, by_uid)
    assert phase == {"apertures": []}


def test_format_ranges() -> None:
    """Consecutive numbers collapse to ranges."""
    from gtopt_shared.aperture_merge import format_ranges

    assert format_ranges([35, 20, 21, 22, 22]) == "20-22, 35"
    assert format_ranges([]) == ""
    assert format_ranges([4]) == "4"


def test_deshielo_warning_modes() -> None:
    """rebuild says CORRECTED, keep says KEPT / INCORRECT; typo raises."""
    from gtopt_shared.aperture_merge import deshielo_warning

    fixed = deshielo_warning("rebuild", stages=[2, 3], num_phases=2)
    assert fixed.startswith(
        "deshielo (snowmelt with a repeated per-scene hydrology) detected: "
        "2 stage(s) in 2 phase(s) (stages 2-3).  CORRECTED (default)"
    )
    kept = deshielo_warning(
        "keep", stages=[2], num_phases=1, evidence=["x"], legacy_option="--opt"
    )
    assert "(stages 2); x.  KEPT as PLP does (--opt)" in kept
    assert "INCORRECT and only for comparison" in kept
    with pytest.raises(ValueError, match="snowmelt apertures"):
        deshielo_warning("markov", stages=[1], num_phases=1)
