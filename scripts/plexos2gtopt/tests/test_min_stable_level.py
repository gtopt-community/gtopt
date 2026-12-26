# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--min-stable-level``: minimums the operator drops later in the week."""

from __future__ import annotations

import logging

import pytest

from plexos2gtopt import _min_stable_level as msl
from plexos2gtopt._source_profile import resolve_source_profile
from plexos2gtopt.main import make_parser


def test_carry_fills_whole_days_without_a_minimum() -> None:
    """Hour by hour from the last day with a minimum; 0 and 0.01 MW alike."""
    levels = {"U": [80.0, 87.0, 81.0, 88.0, 0.01, 0.01, 0.0, 0.0]}
    out, filled = msl.carry_dropped_levels(levels, periods=2)
    assert out == {"U": [80.0, 87.0, 81.0, 88.0, 81.0, 88.0, 81.0, 88.0]}
    assert filled == {"U": 2}
    assert levels["U"][4:] == [0.01, 0.01, 0.0, 0.0]


@pytest.mark.parametrize(
    "series",
    [
        [80.0, 80.0, 30.0, 30.0],  # a smaller minimum of its own
        [80.0, 80.0, 0.0, 30.0],  # zero in some hours only
        [0.0, 0.0, 80.0, 80.0],  # nothing before it to carry
        [0.0, 0.0, 0.01, 0.01],  # never has a minimum
        [80.0, 80.0],  # one day
        [],
    ],
)
def test_carry_leaves_the_operator_values(series: list[float]) -> None:
    out, filled = msl.carry_dropped_levels({"U": series}, periods=2)
    assert out == {"U": series}
    assert not filled


def test_a_day_with_its_own_minimum_restarts_the_carry() -> None:
    out, filled = msl.carry_dropped_levels({"U": [80.0, 0.0, 30.0, 0.0]}, periods=1)
    assert out == {"U": [80.0, 80.0, 30.0, 30.0]}
    assert filled == {"U": 2}


def test_modes(caplog: pytest.LogCaptureFixture) -> None:
    levels = {"U": [80.0] * 24 + [0.0] * 24, "V": [5.0] * 48}
    with caplog.at_level(logging.INFO):
        assert msl.apply_min_stable_level_mode(levels, "csv") is levels
        assert not caplog.text
        out = msl.apply_min_stable_level_mode(levels, "carry")
    assert out == {"U": [80.0] * 48, "V": [5.0] * 48}
    assert "1 unit(s)" in caplog.text
    with pytest.raises(ValueError, match="csv, carry"):
        msl.apply_min_stable_level_mode(levels, "other")


@pytest.mark.parametrize(
    ("argv", "want"),
    [
        ([], "csv"),
        (["--source-profile", "cen"], "carry"),
        (["--source-profile", "cen", "--min-stable-level", "csv"], "csv"),
        (["--legacy-profile", "cen"], "csv"),
        (["--min-stable-level", "carry"], "carry"),
    ],
)
def test_default_by_profile(argv: list[str], want: str) -> None:
    args = make_parser().parse_args(argv)
    resolve_source_profile(args, None, argv)
    assert args.min_stable_level == want
