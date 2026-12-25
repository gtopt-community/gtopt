# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The shared "unrated branch" rule."""

from __future__ import annotations

import logging
import math

import pytest

from gtopt_shared.ratings import (
    LARGE_MW,
    PLACEHOLDERS_MW,
    is_placeholder,
    is_unrated,
    log_ratings,
    rating_mw,
)


@pytest.mark.parametrize(
    "value",
    [None, 0.0, -5.0, math.inf, math.nan, 9900.0, 9999.0, 99999.0, 9900.000001],
)
def test_unrated_values(value: float | None) -> None:
    assert is_unrated(value)
    assert rating_mw(value) is None


@pytest.mark.parametrize("value", [0.1, 250.0, 9899.9, 9900.1, 10000.0, 20784.6])
def test_real_ratings_kept(value: float) -> None:
    assert not is_unrated(value)
    assert rating_mw(value) == value


def test_placeholders() -> None:
    assert PLACEHOLDERS_MW == (9900.0, 9999.0, 99999.0)
    assert LARGE_MW == 9900.0
    assert is_placeholder(9999.0 * (1 + 5e-7))
    assert not is_placeholder(9999.0 * (1 + 5e-6))


def test_log_once_with_counts(caplog: pytest.LogCaptureFixture) -> None:
    log = logging.getLogger("ratings_test")
    with caplog.at_level("INFO", logger="ratings_test"):
        assert log_ratings(log, "conv", [100.0, 200.0]) == (0, 0)
        assert not caplog.records
        assert log_ratings(log, "conv", [None, None, 100.0, 20784.6, None]) == (3, 1)
    infos = [r for r in caplog.records if r.levelno == logging.INFO]
    warns = [r for r in caplog.records if r.levelno == logging.WARNING]
    assert len(infos) == 1 and len(warns) == 1
    assert "conv: 3 of 5 branch(es) unrated" in infos[0].getMessage()
    assert "conv: 1 branch(es) with a suspiciously large rating kept" in (
        warns[0].getMessage()
    )
