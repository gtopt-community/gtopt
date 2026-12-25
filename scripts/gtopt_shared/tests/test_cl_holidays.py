# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Chilean public holidays: rules, committed list, CLI."""

from __future__ import annotations

from datetime import date
from pathlib import Path

import pytest

from gtopt_shared.cl_holidays import (
    FIRST_YEAR,
    LAST_YEAR,
    chile_holiday_rules,
    chile_holidays,
    easter,
    june_solstice_utc,
    load_chile_holidays,
    main,
    write_holiday_file,
)


@pytest.mark.parametrize(
    ("day", "name"),
    [
        (date(2026, 4, 3), "Viernes Santo"),
        (date(2026, 4, 4), "Sábado Santo"),
        (date(2026, 6, 21), "Día Nacional de los Pueblos Indígenas"),
        (date(2024, 6, 20), "Día Nacional de los Pueblos Indígenas"),
        (date(2025, 6, 20), "Día Nacional de los Pueblos Indígenas"),
        (date(2029, 6, 20), "Día Nacional de los Pueblos Indígenas"),
        (date(2027, 6, 28), "San Pedro y San Pablo"),  # Tue 29 -> Monday 28
        (date(2029, 7, 2), "San Pedro y San Pablo"),  # Fri 29 -> next Monday
        (date(2026, 6, 29), "San Pedro y San Pablo"),  # Monday: stays
        (date(2028, 10, 9), "Encuentro de Dos Mundos"),  # Thu 12 -> Monday 9
        (date(2029, 10, 15), "Encuentro de Dos Mundos"),  # Fri 12 -> Monday 15
        (date(2028, 10, 27), "Día de las Iglesias Evangélicas y Protestantes"),
        (date(2029, 11, 2), "Día de las Iglesias Evangélicas y Protestantes"),
        (date(2026, 10, 31), "Día de las Iglesias Evangélicas y Protestantes"),
        (date(2024, 9, 20), "Fiestas Patrias"),  # Friday after the 19th
        (date(2027, 9, 17), "Fiestas Patrias"),  # Friday before the 18th
        (date(2029, 9, 17), "Fiestas Patrias"),  # Monday before the 18th
        (date(2034, 1, 2), "Feriado (2 de enero)"),
        (date(2026, 12, 8), "Inmaculada Concepción"),
    ],
)
def test_known_dates(day: date, name: str) -> None:
    """One date per rule, in the committed list and from the rules."""
    assert load_chile_holidays()[day] == name
    assert (day, name) in [(d, n) for d, n, _ in chile_holiday_rules(day.year)]


def test_moved_days_are_not_holidays() -> None:
    hol = load_chile_holidays()
    for d in (date(2027, 6, 29), date(2028, 10, 12), date(2028, 10, 31)):
        assert d not in hol
    assert date(2023, 10, 27) in {d for d, _, _ in chile_holiday_rules(2023)}


def test_list_matches_rules() -> None:
    """Every rule date is in the committed list, every year it covers."""
    listed = load_chile_holidays()
    assert {d.year for d in listed} == set(range(FIRST_YEAR, LAST_YEAR + 1))
    for y in range(FIRST_YEAR, LAST_YEAR + 1):
        assert {d for d, _, _ in chile_holiday_rules(y)} <= set(listed)


def test_easter_and_solstice() -> None:
    assert easter(2026) == date(2026, 4, 5) and easter(2027) == date(2027, 3, 28)
    s = june_solstice_utc(2024)
    assert (s.month, s.day, s.hour) == (6, 20, 20)  # 20:51 UTC
    assert not [d for d, n, _ in chile_holiday_rules(2020) if "Indígenas" in n]


def test_range_and_outside_years() -> None:
    dec = chile_holidays(date(2026, 12, 1), date(2026, 12, 31))
    assert list(dec) == [date(2026, 12, 8), date(2026, 12, 25)]
    far = chile_holidays(date(2040, 9, 1), date(2040, 9, 30))  # from the rules
    assert date(2040, 9, 18) in far


def test_write_and_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    out = write_holiday_file(tmp_path / "h.csv", years=[2026])
    assert out.name == "h.csv"  # small: kept plain
    assert len(load_chile_holidays(out)) == len(chile_holiday_rules(2026))
    assert main(["--path", str(out)]) == 0
    assert "2026-04-03 Viernes Santo" in capsys.readouterr().out
    assert main(["--write", "--path", str(tmp_path / "w.csv")]) == 0
    assert (tmp_path / "w.csv.zst").exists()
