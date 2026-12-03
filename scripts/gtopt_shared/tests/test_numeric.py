# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for :mod:`gtopt_shared.numeric`."""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_shared.numeric import capital_recovery_factor, csv_cell, float_or, int_or


@pytest.mark.parametrize(
    ("value", "default", "expected"),
    [
        ("1.5", 0.0, 1.5),
        (" 2 ", 0.0, 2.0),
        ("", 7.0, 7.0),
        ("   ", 7.0, 7.0),
        ("abc", -1.0, -1.0),
        (None, 3.0, 3.0),
        (4, 0.0, 4.0),
        ([1], 9.0, 9.0),
    ],
)
def test_float_or(value: Any, default: float, expected: float) -> None:
    assert float_or(value, default) == expected


@pytest.mark.parametrize(
    ("value", "expected"),
    [("3", 3), ("3.9", 3), (" -2.0 ", -2), ("x", 7), ("", 7), ("nan", 7), ("inf", 7)],
)
def test_int_or(value: str, expected: int) -> None:
    assert int_or(value, 7) == expected


def test_int_or_default_is_zero() -> None:
    assert int_or(None) == 0


def test_csv_cell() -> None:
    header = {"a": 0, "b": 3}
    assert csv_cell(header, [" x "], "a") == "x"
    assert csv_cell(header, ["x"], "b") == ""
    assert csv_cell(header, ["x"], "zzz") == ""


def test_capital_recovery_factor() -> None:
    assert capital_recovery_factor(0.08, 30) == pytest.approx(0.0888274, rel=1e-6)
    assert capital_recovery_factor(0.0, 20) == pytest.approx(0.05)
    assert capital_recovery_factor(0.05, None) == 0.05
    assert capital_recovery_factor(0.05, 0.0) == 0.05
    assert capital_recovery_factor(-0.5, None) == 0.0
    assert capital_recovery_factor(-1.0, 10) == 0.0
    # r(1+r)^n / ((1+r)^n - 1) at r = 10 %, n = 2: 0.121 / 0.21
    assert capital_recovery_factor(0.1, 2) == pytest.approx(0.121 / 0.21)
