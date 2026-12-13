# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The LEAP expression subset."""

from __future__ import annotations

import pytest

from leap2gtopt.expressions import (
    Evaluation,
    ExpressionError,
    evaluate,
    is_remainder,
    remainder_total,
)


def ev(text: str, year: int = 2025, previous: float | None = None, ref=None) -> float:  # type: ignore[no-untyped-def]
    return evaluate(text, Evaluation(year, 2020, previous, ref))


def test_arithmetic() -> None:
    assert ev("1 + 2 * 3") == 7
    assert ev("(1 + 2) * 3") == 9
    assert ev("2 ^ 3 ^ 2") == 2**9
    assert ev("-4 + +2") == -2
    assert ev("10 / 4 - 1") == 1.5
    assert ev("50%") == 0.5
    assert ev("1e3") == 1000


def test_interp_step_data() -> None:
    assert ev("Interp(2020, 10, 2030, 20)", 2025) == 15
    assert ev("interp(2020; 10; 2030; 20)", 2015) == 10
    assert ev("Interp(2020, 10, 2030, 20)", 2040) == 20
    assert ev("Interp(2020, 10, 2030, 20, 10%)", 2032) == pytest.approx(20 * 1.1**2)
    assert ev("Interp(2020, 10, 2030, 20, 10%)", 2025) == 15
    assert ev("Data(2020, 1, 2022, 3)", 2021) == 2
    assert ev("Step(2020, 1, 2025, 5)", 2024) == 1
    assert ev("Step(2020, 1, 2025, 5)", 2026) == 5


def test_growth_and_refs() -> None:
    assert ev("Growth(2%)", previous=100.0) == pytest.approx(102.0)
    with pytest.raises(ExpressionError, match="previous"):
        ev("Growth(2%)")
    table = {2024: 10.0, 2025: 11.0}

    def ref(path: str, var: str | None, year: int) -> float:
        assert path == "Key\\Macro\\GDP"
        return table[year] * (2.0 if var == "Activity Level" else 1.0)

    assert ev("Key\\Macro\\GDP[Billion USD] * 2", ref=ref) == 22.0
    assert ev("Key\\Macro\\GDP:Activity Level", ref=ref) == 22.0
    assert ev(
        "GrowthAs(Key\\Macro\\GDP; 0.5)", previous=100.0, ref=ref
    ) == pytest.approx(105.0)
    assert ev("GrowthAs(Key\\Macro\\GDP)", previous=100.0, ref=ref) == pytest.approx(
        110.0
    )
    with pytest.raises(ExpressionError, match="without resolver"):
        ev("Key\\Macro\\GDP")


def test_remainder() -> None:
    assert is_remainder(" Remainder(100) ")
    assert not is_remainder("100")
    assert remainder_total("Remainder(90 + 10)") == 100
    with pytest.raises(ExpressionError):
        ev("Remainder(100)")
    with pytest.raises(ExpressionError):
        remainder_total("100")


@pytest.mark.parametrize(
    "text",
    [
        "Foo(1)",
        "bar",
        "1 +",
        "(1",
        "1 2",
        "1 / 0",
        "Growth(1, 2)",
        "Interp(1)",
        "Step(2020, 1, 2021)",
        "GrowthAs(3)",
        "LinForecast(2020, 1)",
        "1 $ 2",
        "Interp()",
    ],
)
def test_errors(text: str) -> None:
    with pytest.raises(ExpressionError):
        ev(text, previous=1.0)


def test_interp_implicit_base_point() -> None:
    def at(text: str, year: int, base: float | None) -> float:
        return evaluate(text, Evaluation(year, 2010, None, None, base))

    # LEAP: Interp(2040, 45) in a scenario starts from the base-year value.
    assert at("Interp(2040, 45)", 2025, 30.0) == pytest.approx(37.5)
    assert at("Interp(2020, 28, 2040, 50)", 2015, 25.0) == pytest.approx(26.5)
    assert at("Interp(2020, 28, 2040, 50)", 2030, 25.0) == pytest.approx(39.0)
    assert at("Step(2020, 5)", 2015, 1.0) == 1.0
    # Without a base value (or a first point at the base year) nothing changes.
    assert at("Interp(2040, 45)", 2025, None) == 45.0
    assert at("Interp(2010, 0, 2040, 30)", 2020, 99.0) == pytest.approx(10.0)
