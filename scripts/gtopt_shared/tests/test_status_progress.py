# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for the generic ``"progress"`` helpers of :mod:`gtopt_shared.status`."""

from __future__ import annotations

import math

import pytest

from gtopt_shared.status import (
    PROGRESS_KEY,
    format_eta,
    format_progress,
    progress_counters,
    progress_fraction,
    progress_position,
    status_progress,
)

FULL = {
    "kind": "dae",
    "label": "fault bus 7",
    "unit": "s",
    "t_start": 0.0,
    "t": 2.5,
    "t_end": 10.0,
    "done": 1,
    "total": 4,
    "steps": 1500,
    "rejected": 12,
    "iterations": 4200,
    "factorizations": 37,
    "events": 3,
    "step_size": 0.001,
    "eta_s": 126.0,
}


def test_status_progress_presence() -> None:
    assert PROGRESS_KEY == "progress"
    assert status_progress({"progress": {"kind": "dae"}}) == {"kind": "dae"}
    # absent block: every SDDP / monolithic document of today
    assert status_progress({"status": "running", "iteration": 3}) is None
    # malformed blocks are ignored, never raise
    assert status_progress({"progress": None}) is None
    assert status_progress({"progress": [1, 2]}) is None
    assert status_progress({"progress": {"t": 1.0}}) is None
    assert status_progress({"progress": {"kind": 7}}) is None
    assert status_progress(None) is None
    assert status_progress([]) is None


def test_fraction_continuous_wins() -> None:
    assert progress_fraction(FULL) == pytest.approx(0.25)
    assert progress_fraction({"kind": "k", "t": 3.0, "t_end": 4.0}) == pytest.approx(
        0.75
    )
    shifted = {"kind": "k", "t_start": 10.0, "t": 15.0, "t_end": 20.0}
    assert progress_fraction(shifted) == pytest.approx(0.5)


def test_fraction_discrete_fallback() -> None:
    assert progress_fraction({"kind": "k", "done": 3, "total": 4}) == 0.75
    # empty continuous range -> discrete measure
    block = {"kind": "k", "t": 1.0, "t_end": 0.0, "done": 1, "total": 2}
    assert progress_fraction(block) == 0.5


@pytest.mark.parametrize(
    "block",
    [
        {"kind": "k"},
        {"kind": "k", "t": 1.0},
        {"kind": "k", "done": 1},
        {"kind": "k", "done": 1, "total": 0},
        {"kind": "k", "t": math.nan, "t_end": 1.0},
        {"kind": "k", "t": 1.0, "t_end": math.inf},
        {"kind": "k", "done": True, "total": 2},
        {"kind": "k", "done": "1", "total": 2},
    ],
)
def test_fraction_unusable(block: dict) -> None:
    assert progress_fraction(block) is None


def test_fraction_is_clamped() -> None:
    assert progress_fraction({"kind": "k", "t": 12.0, "t_end": 10.0}) == 1.0
    assert progress_fraction({"kind": "k", "t": -1.0, "t_end": 10.0}) == 0.0
    assert progress_fraction({"kind": "k", "done": 9, "total": 4}) == 1.0


def test_position() -> None:
    assert progress_position(FULL) == "t=2.5/10 s"
    assert progress_position({"kind": "k", "t": 0.5}) == "t=0.5"
    assert progress_position({"kind": "k", "done": 3, "total": 8}) == "3/8"
    assert progress_position({"kind": "k", "done": 3}) == "3"
    assert progress_position({"kind": "k"}) is None
    assert progress_position({"kind": "k", "t": 1e-5, "unit": ""}) == "t=1e-05"


def test_counters_in_display_order() -> None:
    assert progress_counters(FULL) == [
        ("steps", 1500),
        ("rejected", 12),
        ("iters", 4200),
        ("factorizations", 37),
        ("events", 3),
    ]
    assert progress_counters({"kind": "k", "events": 2, "steps": None}) == [
        ("events", 2)
    ]


@pytest.mark.parametrize(
    ("seconds", "text"),
    [(0.0, "0s"), (42.4, "42s"), (-3.0, "0s"), (125.0, "2m05s"), (7620.0, "2h07m")],
)
def test_format_eta(seconds: float, text: str) -> None:
    assert format_eta(seconds) == text


def test_format_progress_full_and_minimal() -> None:
    assert format_progress(FULL) == (
        "dae [fault bus 7]  t=2.5/10 s  25.0%  steps=1500  rejected=12  "
        "iters=4200  factorizations=37  events=3  h=0.001  ETA 2m06s"
    )
    assert format_progress({"kind": "sweep"}) == "sweep"
    assert format_progress({"kind": "sweep", "done": 1, "total": 4}) == (
        "sweep  1/4  25.0%"
    )
    assert format_progress({"kind": "x", "label": ""}) == "x"
