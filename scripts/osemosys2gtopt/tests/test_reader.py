# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the GNU MathProg data reader."""

from __future__ import annotations

from osemosys2gtopt import OsemosysData, parse_data

SMALL = """
set YEAR := 2000 2001;
set TECHNOLOGY := A B;
set REGION := R;
set TIMESLICE := D N;
set MODE_OF_OPERATION := 1;
param DiscountRate default 0.1 :=;
param VariableCost default 0.5 :=
[R,*,1,*]: 2000 2001 :=
A 1 2
;
param YearSplit : 2000 2001 :=
D 0.5 0.5
N 0.5 0.5
;
param ResultsPath := "results";
end;
"""


def test_parse_small_sets_and_defaults() -> None:
    data = parse_data(SMALL, source="inline")
    assert data.source == "inline"
    assert data.years == [2000, 2001]
    assert data.sets["TECHNOLOGY"] == ["A", "B"]
    assert data.sets["MODE_OF_OPERATION"] == [1]
    assert data.sets["STORAGE"] == []
    # explicit, then the data-file default, then the model default
    assert data.get("VariableCost", "R", "A", 1, 2001) == 2.0
    assert data.get("VariableCost", "R", "B", 1, 2001) == 0.5
    assert data.get("DiscountRate", "R") == 0.1
    assert data.get("CapacityFactor", "R", "A", "D", 2000) == 1.0
    assert data.get("FixedCost", "R", "A", 2000) == 0.0
    assert data.default("TotalAnnualMaxCapacity") == -1.0
    assert data.entries("VariableCost") == {
        ("R", "A", 1, 2000): 1.0,
        ("R", "A", 1, 2001): 2.0,
    }
    assert data.entries("FixedCost") == {}
    # numeric set elements are normalised (amply reads floats)
    assert data.get("YearSplit", "D", 2000.0) == 0.5


def test_utopia_values(utopia: OsemosysData) -> None:
    assert utopia.years[0] == 1990
    assert utopia.years[-1] == 2010
    assert len(utopia.sets["TECHNOLOGY"]) == 21
    assert utopia.sets["STORAGE"] == ["DAM"]
    assert utopia.get("InputActivityRatio", "UTOPIA", "E51", "ELC", 2, 1990) == (1.3889)
    assert utopia.get("TechnologyFromStorage", "UTOPIA", "E51", "DAM", 1) == 1.0
    assert utopia.get("OperationalLife", "UTOPIA", "TXD") == 15.0
    assert utopia.get("OperationalLife", "UTOPIA", "IMPDSL1") == 1.0
    assert utopia.get("VariableCost", "UTOPIA", "E31", 1, 1990) == 1e-5
    assert utopia.get("ResidualStorageCapacity", "UTOPIA", "DAM", 1990) == 999.0
    split = sum(utopia.get("YearSplit", sl, 2000) for sl in utopia.sets["TIMESLICE"])
    assert abs(split - 1.0) < 1e-9
