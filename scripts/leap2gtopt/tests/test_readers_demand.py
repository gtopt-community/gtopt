# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Readers (every layout) and the demand tree walk against hand values."""

from __future__ import annotations

import shutil
from pathlib import Path

import pandas as pd
import pytest

from leap2gtopt.demand import DemandIssues, DemandOptions, compute_final_energy
from leap2gtopt.fuels import load_catalog
from leap2gtopt.model import BASE_SCENARIO, DataRecord, LeapData, canonical_root
from leap2gtopt.readers import read_inputs, read_rows, read_table_file
from leap2gtopt.results import as_number, as_year, parse_results_rows
from leap2gtopt.tests import synthetic

YEARS = list(synthetic.YEARS)


def _by_key(frame: pd.DataFrame) -> dict[tuple[int, str, str], float]:
    grp = frame.groupby(["year", "sector", "fuel"])["value_tj"].sum()
    return {k: float(v) for k, v in grp.items()}  # type: ignore[misc]


def _check(frame: pd.DataFrame, scenario: str) -> None:
    got = _by_key(frame)
    exp = synthetic.expected_tj(scenario)
    assert set(got) == set(exp)
    for key, value in exp.items():
        assert got[key] == pytest.approx(value, rel=1e-12), key


def _final(
    path: Path, scenario: str | None, **kw: object
) -> tuple[pd.DataFrame, DemandIssues]:
    data = read_inputs([path])
    if not data.scenario_parents and "Policy" in data.scenarios():
        data.scenario_parents["Policy"] = "Reference"  # the CSV carries no parents
    issues = DemandIssues()
    frame = compute_final_energy(
        data,
        load_catalog(),
        scenario,
        YEARS,
        DemandOptions(**kw),
        issues,  # type: ignore[arg-type]
    )
    return frame, issues


@pytest.mark.parametrize(
    "name", ["area.xlsx", "area_expr.xlsx", "pelp.xlsx", "area.csv"]
)
@pytest.mark.parametrize("scenario", ["Reference", "Policy"])
def test_layouts_match_hand_values(area_dir: Path, name: str, scenario: str) -> None:
    frame, issues = _final(area_dir / name, scenario)
    _check(frame, scenario)
    assert "no intensity" not in issues.by_kind()


def test_reader_metadata(area_dir: Path) -> None:
    data = read_table_file(area_dir / "area.xlsx")
    assert data.scenarios() == ["Policy", "Reference"]
    assert data.chain("Policy") == ["Policy", "Reference"]
    assert not data.chain(None)
    assert [s.name for s in data.slices][0] == "Summer Day"
    assert data.years() == YEARS
    rec = next(r for r in data.records if r.variable == "final_intensity")
    assert rec.unit == "GJ/Household"
    assert rec.path.startswith("demand\\Residential")
    thousand = next(r for r in data.records if r.branch == ("Residential",))
    assert thousand.unit == "Thousand Household"


def test_base_scenario_only(area_dir: Path) -> None:
    frame, _ = _final(area_dir / "area.xlsx", None)
    assert set(frame["scenario"]) == {BASE_SCENARIO}
    res = frame[(frame["sector"] == "Residential") & (frame["year"] == 2022)]
    # Current Accounts holds 2020 activity: later years keep it.
    assert res["value_tj"].sum() == pytest.approx(12000.0)


def test_results_reader(area_dir: Path) -> None:
    data = read_table_file(area_dir / "results.xlsx")
    assert len(data.results) == 6
    rec = data.results[0]
    assert rec.scenario == "Reference"
    assert rec.dimension == "Branch"
    assert rec.unit == "Terajoule"
    assert rec.filters == "All Regions, All Fuels"


def test_results_rows_edge_cases() -> None:
    rows = [
        ["Energy Demand Final Units"],
        ["Scenario: Fuel: Electricity"],
        ["Branch: Demand\\Industry"],
        ["Units: GWh"],
        [None],
        ["Region", "2020", 2021.0, "x"],
        ["Region 1", "1,000.5", None, 3],
        [None],
        ["Orphan title"],
        ["Scenario: S"],
    ]
    out = parse_results_rows(rows, "t")
    assert [(r.year, r.value) for r in out] == [(2020, 1000.5)]
    assert out[0].scenario is None and out[0].filters == "Fuel: Electricity"
    assert as_year(True) is None and as_year(1850) is None and as_year("2030.0") == 2030
    assert as_year(2030.5) is None
    assert as_number("abc") is None and as_number(None) is None


def test_read_rows_classification() -> None:
    assert not read_rows([["nothing", "here"]], "x").records
    data = read_rows(
        [
            ["Slice", "Fraction"],
            ["All", 100],
        ],
        "slices",
    )
    assert data.slices[0].hours == pytest.approx(8760.0)
    with pytest.raises(ValueError, match="hours"):
        read_rows([["Slice", "Hours"], ["bad", 0]], "bad")
    data = read_rows(
        [
            ["Branch", "Variable", "Scenario", "Units", "Year", "Value"],
            ["Demand\\A\\Electricity", "Total Energy", "Both", "GJ", 2020, 5],
            ["Demand\\A\\Electricity", "Total Energy", "Both", "GJ", "bad", 5],
            ["Nowhere\\A", "Total Energy", "", "GJ", 2020, 5],
            ["Demand\\A", "Colour", "", "GJ", 2020, 5],
            [None, None],
        ],
        "long",
    )
    assert len(data.records) == 1
    assert data.records[0].scenario is None
    assert data.records[0].values == {2020: 5.0}


def test_read_inputs_dir_and_errors(area_dir: Path, tmp_path: Path) -> None:
    (tmp_path / "~$lock.xlsx").write_bytes(b"not a workbook")
    shutil.copyfile(area_dir / "area.csv", tmp_path / "a.csv")
    data = read_inputs([tmp_path])
    assert len(data.records) == len(synthetic.rows())
    with pytest.raises(ValueError, match="unsupported"):
        read_table_file(tmp_path / "x.txt")
    only = read_table_file(area_dir / "area.xlsx", sheets=["Scenarios"])
    assert not only.records and only.scenario_parents["Policy"] == "Reference"


def test_issues_reported(tmp_path: Path) -> None:
    path = tmp_path / "bad.csv"
    pd.DataFrame(
        [
            ["Demand\\S\\Use", "Activity Level", "", "", 2020, 10],
            ["Demand\\S\\Use", "Final Energy Intensity", "", "", 2020, 1],
            ["Demand\\S\\Use\\Moonbeam", "Fuel Share", "", "%", 2020, 100],
            ["Demand\\T\\Use", "Activity Level", "", "%", 2020, 50],
            ["Demand\\U\\Use", "Final Energy Intensity", "", "GJ/t", 2020, 1],
            ["Demand\\V\\Heat", "Useful Energy Intensity", "", "GJ", 2020, 1],
            ["Demand\\V", "Activity Level", "", "t", 2020, 1],
            ["Demand\\V\\Heat\\Diesel", "Activity Level", "", "%", 2020, 100],
            ["Demand\\W", "Activity Level", "", "m2", 2020, 1],
            ["Demand\\W\\Electricity", "Final Energy Intensity", "", "GJ/t", 2020, 1],
            ["Demand\\X\\Electricity", "Total Energy", "", "Furlong", 2020, 1],
            ["Demand\\Y", "Activity Level", "", "t", 2020, 1],
            ["Demand\\Y\\Electricity", "Final Energy Intensity", "", "Zap/t", 2020, 1],
            ["Demand\\Z", "Activity Level", "", "t", 2020, 1],
            ["Demand\\Z\\Heat", "Useful Energy Intensity", "", "GJ/t", 2020, 1],
            ["Demand\\Z\\Heat\\Diesel", "Activity Level", "", "%", 2020, 100],
            ["Demand\\Z\\Heat\\Diesel", "Efficiency", "", "%", 2020, 0],
        ],
        columns=["Branch", "Variable", "Scenario", "Units", "Year", "Value"],
    ).to_csv(path, index=False)
    frame, issues = _final(path, None, default_energy_unit="GJ")
    kinds = issues.by_kind()
    assert "unmapped fuel" in kinds
    assert "share without activity" in kinds
    assert "intensity without activity" in kinds
    assert "no efficiency (100% used)" in kinds
    assert "activity/intensity units" in kinds
    assert "energy unit" in kinds
    assert "intensity unit" in kinds
    assert "zero efficiency (leaf dropped)" in kinds
    s_row = frame[frame["sector"] == "S"]
    assert s_row["fuel"].iloc[0] == "unmapped:Moonbeam"
    assert s_row["value_tj"].iloc[0] == pytest.approx(10 * 1e-3)
    w_row = frame[frame["sector"] == "W"]
    assert w_row["value_tj"].iloc[0] == pytest.approx(1e-3)


def test_activity_links(tmp_path: Path) -> None:
    rows = [
        ["Key\\Ind\\Production Steel", "Activity Level", "", "t", 2020, 100],
        ["Key\\Ind\\Steel Scrap", "Activity Level", "", "t", 2020, 7],
        ["Key\\Ind\\Steel Output", "Activity Level", "", "t", 2020, 9],
        ["Demand\\Ind\\Steel", "Final Energy Intensity", "", "GJ/t", 2020, 1],
        ["Demand\\Ind\\Steel\\Electricity", "Fuel Share", "", "%", 2020, 100],
    ]
    path = tmp_path / "links.csv"
    pd.DataFrame(
        rows, columns=["Branch", "Variable", "Scenario", "Units", "Year", "Value"]
    ).to_csv(path, index=False)
    frame, issues = _final(path, None)
    frame = frame[frame["year"] == 2020]
    assert "ambiguous activity link" in issues.by_kind()
    assert frame["value_tj"].sum() == pytest.approx(7e-3)  # shortest name wins
    frame, _ = _final(
        path,
        None,
        activity_links={"Demand\\Ind\\Steel": "Key Assumptions\\Ind\\Production Steel"},
    )
    assert frame[frame["year"] == 2020]["value_tj"].sum() == pytest.approx(0.1)
    frame, _ = _final(path, None, auto_links=False)
    assert frame.empty


def test_remainder_and_expression_failures(tmp_path: Path) -> None:
    rows = [
        ["Demand\\H", "Activity Level", "Current Accounts", "Household", "100"],
        [
            "Demand\\H\\Electricity",
            "Final Energy Intensity",
            "Current Accounts",
            "GJ/Household",
            "1",
        ],
        [
            "Demand\\H\\Natural Gas",
            "Final Energy Intensity",
            "Current Accounts",
            "GJ/Household",
            "1",
        ],
        ["Demand\\H\\Electricity", "Activity Level", "Current Accounts", "%", "30"],
        [
            "Demand\\H\\Natural Gas",
            "Activity Level",
            "Current Accounts",
            "%",
            "Remainder(100)",
        ],
        [
            "Demand\\G",
            "Activity Level",
            "Current Accounts",
            "Household",
            "LinForecast(1)",
        ],
        [
            "Demand\\G\\Diesel",
            "Final Energy Intensity",
            "Current Accounts",
            "GJ/Household",
            "1",
        ],
        ["Demand\\K", "Activity Level", "Current Accounts", "t", "Key\\Missing[t]"],
        [
            "Demand\\K\\Diesel",
            "Final Energy Intensity",
            "Current Accounts",
            "GJ/t",
            "1",
        ],
    ]
    path = tmp_path / "expr.csv"
    pd.DataFrame(
        rows, columns=["Branch", "Variable", "Scenario", "Units", "Expression"]
    ).to_csv(path, index=False)
    frame, issues = _final(path, None)
    got = frame[frame["year"] == 2020].groupby("fuel")["value_tj"].sum()
    assert got["electricity"] == pytest.approx(0.03)
    assert got["natural_gas"] == pytest.approx(0.07)
    assert "expression" in issues.by_kind()


def test_reference_cycle(tmp_path: Path) -> None:
    rows = [
        ["Key\\A", "Activity Level", "Current Accounts", "t", "Key\\B"],
        ["Key\\B", "Activity Level", "Current Accounts", "t", "Key\\A"],
        ["Demand\\A", "Final Energy Intensity", "Current Accounts", "GJ/t", "1"],
        ["Demand\\A\\Diesel", "Fuel Share", "Current Accounts", "%", "100"],
        [
            "Demand\\A",
            "Activity Level",
            "Current Accounts",
            "t",
            "Key\\A + Key\\Nope\\X:Colour",
        ],
    ]
    path = tmp_path / "cycle.csv"
    pd.DataFrame(
        rows, columns=["Branch", "Variable", "Scenario", "Units", "Expression"]
    ).to_csv(path, index=False)
    frame, issues = _final(path, None)
    assert frame.empty
    assert any("cycle" in item for item, _ in issues.by_kind()["expression"])


def test_model_helpers() -> None:
    assert canonical_root("Demanda") == "demand"
    assert canonical_root(None) is None
    data = LeapData(scenario_parents={"A": "B", "B": "A"})
    with pytest.raises(ValueError, match="cycle"):
        data.chain("A")
    other = LeapData(
        records=[DataRecord("demand", ("x",), "total_energy", "Total Energy")]
    )
    data.extend(other)
    assert len(data.records) == 1


def test_uncached_formula_warning(caplog: pytest.LogCaptureFixture) -> None:
    head = ["Rama", "Rama 1", "Nombre", "Unidades", "Escenario", "Región", 2017]
    body = [["Demanda", "S", "Nivel de Actividad", "t", "Ambos", 1, None]] * 30
    with caplog.at_level("WARNING", logger="leap2gtopt.readers"):
        data = read_rows([head, *body], "sheet")
    assert not data.records
    assert "without cached results" in caplog.text


def test_auto_link_rules(tmp_path: Path) -> None:
    rows = [
        # A key named after a branch two levels down, inside another sector,
        # must not drive the sector node.
        ["Key\\Ind\\Water\\Demand_total_Ind", "Activity Level", "", "m3", 2020, 1e6],
        ["Key\\Res\\CASA_OLD", "Activity Level", "", "m2", 2020, 10],
        ["Key\\Res\\FLAT_OLD", "Activity Level", "", "m2", 2020, 20],
        ["Key\\Mine\\Copper Output", "Activity Level", "", "t", 2020, 1e9],
        ["Demand\\Ind\\Heat", "Final Energy Intensity", "", "GJ/m3", 2020, 1],
        ["Demand\\Ind\\Heat\\Diesel", "Fuel Share", "", "%", 2020, 100],
        [
            "Demand\\Res\\Casa\\Heat\\OLD",
            "Final Energy Intensity",
            "",
            "GJ/m2",
            2020,
            1,
        ],
        ["Demand\\Res\\Casa\\Heat\\OLD\\Diesel", "Fuel Share", "", "%", 2020, 100],
        # Copper states its own absolute activity below: no key link.
        ["Demand\\Mine\\Copper\\Pit", "Activity Level", "", "t", 2020, 5],
        ["Demand\\Mine\\Copper\\Pit", "Final Energy Intensity", "", "GJ/t", 2020, 1],
        ["Demand\\Mine\\Copper\\Pit\\Electricity", "Fuel Share", "", "%", 2020, 100],
    ]
    path = tmp_path / "rules.csv"
    pd.DataFrame(
        rows, columns=["Branch", "Variable", "Scenario", "Units", "Year", "Value"]
    ).to_csv(path, index=False)
    frame, issues = _final(path, None)
    got = frame[frame["year"] == 2020].groupby("sector")["value_tj"].sum()
    assert "Ind" not in got
    assert got["Res"] == pytest.approx(10e-3)  # CASA_OLD, not FLAT_OLD
    assert got["Mine"] == pytest.approx(5e-3)
    assert "ambiguous activity link" not in issues.by_kind()


def test_physical_units_at_fuel_leaf(tmp_path: Path) -> None:
    rows = [
        ["Demand\\Ind", "Activity Level", "", "Plant", 2020, 10],
        [
            "Demand\\Ind\\Diesel",
            "Final Energy Intensity",
            "",
            "Thousand Liter/Plant",
            2020,
            2,
        ],
        ["Demand\\Ind\\Diesel", "Activity Level", "", "%", 2020, 50],
        ["Demand\\Ind\\Coal", "Total Energy", "", "Metric Tonne", 2020, 1000],
        ["Demand\\Ind\\Electricity", "Total Energy", "", "Liter", 2020, 1],
        ["Demand\\Ind\\Heat", "Final Energy Intensity", "", "Gallon/Plant", 2020, 1],
        ["Demand\\Ind\\Heat", "Activity Level", "", "%", 2020, 50],
    ]
    path = tmp_path / "phys.csv"
    pd.DataFrame(
        rows, columns=["Branch", "Variable", "Scenario", "Units", "Year", "Value"]
    ).to_csv(path, index=False)
    frame, issues = _final(path, None)
    got = frame[frame["year"] == 2020].groupby("fuel")["value_tj"].sum()
    assert got["diesel"] == pytest.approx(10 * 0.5 * 2 * 0.0361)
    assert got["coal"] == pytest.approx(1000 * 25.8e-3)
    kinds = issues.by_kind()
    assert "energy unit" in kinds and "intensity unit" in kinds


def test_activity_unit_cancellation(tmp_path: Path) -> None:
    rows = [
        ["Demand\\T", "Activity Level", "", "Million Person", 2020, 2],
        ["Demand\\T\\Pass", "Activity Level", "", "Passenger-km/Person", 2020, 100],
        [
            "Demand\\T\\Pass\\Electricity",
            "Final Energy Intensity",
            "",
            "MJ/Passenger-km",
            2020,
            1,
        ],
        ["Demand\\F", "Activity Level", "", "Tonne-km/Person", 2020, 10],
        ["Demand\\F\\Diesel", "Final Energy Intensity", "", "MJ/Tonne-km", 2020, 2],
        ["Demand\\G", "Activity Level", "", "Vehicle", 2020, 5],
        ["Demand\\G\\Km", "Activity Level", "", "km/Person", 2020, 3],
        ["Demand\\G\\Km\\Diesel", "Final Energy Intensity", "", "MJ/km", 2020, 1],
    ]
    path = tmp_path / "cancel.csv"
    pd.DataFrame(
        rows, columns=["Branch", "Variable", "Scenario", "Units", "Year", "Value"]
    ).to_csv(path, index=False)
    frame, issues = _final(path, None)
    got = frame[frame["year"] == 2020].groupby("sector")["value_tj"].sum()
    assert got["T"] == pytest.approx(2e6 * 100 * 1e-6)  # 200e6 pkm x 1 MJ
    assert got["F"] == pytest.approx(10 * 2e-6)
    assert got["G"] == pytest.approx(15 * 1e-6)
    assert "activity/intensity units" in issues.by_kind()  # km/Person below Vehicle


def test_years_before_first_data_are_an_issue(tmp_path: Path) -> None:
    """Years before a variable's first value read as 0: counted (#892)."""
    late = YEARS[1]
    path = tmp_path / "late.csv"
    pd.DataFrame(
        [
            ["Demand\\S\\Use", "Activity Level", "", "t", YEARS[0], 10],
            [
                "Demand\\S\\Use\\Electricity",
                "Final Energy Intensity",
                "",
                "GJ/t",
                late,
                1,
            ],
        ],
        columns=["Branch", "Variable", "Scenario", "Units", "Year", "Value"],
    ).to_csv(path, index=False)
    frame, issues = _final(path, None, default_energy_unit="GJ")
    (item,) = issues.by_kind()["years without data (taken as 0)"]
    assert "final_intensity" in item[0] and "1 year(s)" in item[0]
    first = frame[frame["year"] == YEARS[0]]["value_tj"].sum()
    assert first == pytest.approx(0.0)
