# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Supply extraction, the gtopt writer and the .leap area inspection."""

from __future__ import annotations

import json
import zipfile
from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow.parquet as pq
import pytest

from leap2gtopt.area import LeapAreaError, inspect_area, require_readable
from leap2gtopt.demand import compute_final_energy
from leap2gtopt.fuels import load_catalog
from leap2gtopt.model import TimeSlice
from leap2gtopt.readers import read_inputs, read_rows
from leap2gtopt.supply import Supply, cost_per_mw, cost_per_mwh, read_supply
from leap2gtopt.tests import synthetic
from leap2gtopt.units import UnitError
from leap2gtopt.writer import WriterOptions, build_planning, national_d0, write_case

YEARS = list(synthetic.YEARS)
SLICES = [TimeSlice(n, h) for n, h in synthetic.SLICES]


@pytest.fixture(name="parts")
def fixture_parts(area_dir: Path) -> tuple[pd.DataFrame, Supply]:
    data = read_inputs([area_dir / "area.xlsx"])
    cat = load_catalog()
    final = compute_final_energy(data, cat, "Reference", YEARS)
    return national_d0(final, YEARS), read_supply(data, cat, "Reference", YEARS)


def test_supply_processes(parts: tuple[pd.DataFrame, Supply]) -> None:
    _, sup = parts
    procs = {p.name: p for p in sup.processes}
    assert set(procs) == {"Gas CC", "Diesel Engine", "Solar PV"}
    gas = procs["Gas CC"]
    assert gas.outputs == ["electricity"]
    assert list(gas.feedstocks) == ["natural_gas"]
    assert gas.efficiency[0] == pytest.approx(0.5)
    assert gas.availability[0] == pytest.approx(0.9)
    assert gas.variable_om_cost == pytest.approx(3.0)
    pv = procs["Solar PV"]
    assert pv.capital_cost == pytest.approx(900e3)
    assert pv.lifetime == 25
    assert sup.resource_cost["natural_gas"][0] == pytest.approx(8000.0)  # $/TJ
    assert sup.resource_cost["diesel"][0] == pytest.approx(20000.0)


def test_cost_units() -> None:
    assert cost_per_mw("USD/kW") == 1000.0
    assert cost_per_mw("U.S. Dollar/Kilowatt") == 1000.0
    assert cost_per_mw(None) == 1.0
    assert cost_per_mwh("USD/GJ") == pytest.approx(3.6)
    assert cost_per_mwh("USD") == 1.0
    with pytest.raises(UnitError):
        cost_per_mw("USD/tonne")


def test_supply_edge_cases() -> None:
    rows = [
        ["Branch", "Variable", "Scenario", "Units", "Year", "Value"],
        [
            "Transformation\\Refinery\\Output Fuels\\Diesel",
            "Output Share",
            "",
            "%",
            2020,
            50,
        ],
        [
            "Transformation\\Refinery\\Output Fuels\\Gasoline",
            "Output Share",
            "",
            "%",
            2020,
            50,
        ],
        [
            "Transformation\\Refinery\\Processes\\Topping",
            "Exogenous Capacity",
            "",
            "MW",
            2020,
            10,
        ],
        [
            "Transformation\\Refinery\\Processes\\Topping",
            "Capital Cost",
            "",
            "USD/tonne",
            2020,
            1,
        ],
        [
            "Transformation\\Lonely\\Processes\\P",
            "Exogenous Capacity",
            "",
            "MW",
            2020,
            1,
        ],
        [
            "Transformation\\Lonely\\Processes\\P\\Feedstock Fuels\\Moon Dust",
            "Feedstock Fuel Share",
            "",
            "%",
            2020,
            100,
        ],
        ["Resources\\Primary\\Natural Gas", "Import Cost", "", "USD/Furlong", 2020, 1],
        ["Resources\\Primary\\Coal", "Import Cost", "", "USD/GJ", 2020, 2],
        ["Resources\\Primary\\Coal", "Indigenous Cost", "", "USD/GJ", 2020, 1],
    ]
    data = read_rows(rows, "t")
    sup = read_supply(data, load_catalog(), None, [2020])
    kinds = sup.issues.by_kind()
    assert "multi-output process (skipped)" in kinds
    assert "process without output fuel" in kinds
    assert "unmapped fuel" in kinds
    assert "cost unit" in kinds
    assert "resource cost unit" in kinds
    assert sup.resource_cost["coal"][0] == pytest.approx(1000.0)
    assert "natural_gas" not in sup.resource_cost


def test_planning_structure(parts: tuple[pd.DataFrame, Supply]) -> None:
    d0, sup = parts
    opts = WriterOptions(
        years=YEARS, slices=SLICES, load_shape=synthetic.LOAD_SHARE, name="syn"
    )
    planning, manifest, tables = build_planning(d0, sup, opts)
    sim = planning["simulation"]
    assert len(sim["stage_array"]) == 3 and len(sim["block_array"]) == 12
    assert sim["block_array"][4]["name"] == "2021_Summer Day"
    system = planning["system"]
    assert [d["name"] for d in system["demand_array"]] == [
        "elec_Industry",
        "elec_Residential",
    ]
    assert [g["name"] for g in system["gas_demand_array"]] == [
        "gas_Industry",
        "gas_Residential",
    ]
    assert system["gas_turbine_array"][0]["heat_rate"] == pytest.approx(
        3.6 / 0.5 / 37.3
    )
    gens = {g["name"]: g for g in system["generator_array"]}
    assert gens["Electricity_Generation_Diesel_Engine"]["gcost"] == pytest.approx(
        20 * 3.6 / 0.35
    )
    assert gens["Electricity_Generation_Solar_PV"][
        "overnight_capcost"
    ] == pytest.approx(900e3)
    lmax = np.array([r[3] for r in tables[("Demand", "lmax")] if r[2] == 2])
    res_mwh = synthetic.expected_tj()[(2020, "Residential", "electricity")] / 3.6e-3
    assert lmax[0] == pytest.approx(res_mwh * 0.3 / 2190.0)
    energy = sum(v * 2190.0 for v in lmax[:4])
    assert energy == pytest.approx(res_mwh)
    pending = {p["fuel"] for p in manifest["pending"]}
    assert pending == {"diesel"}
    assert not manifest["backstops"]


def test_backstops_and_hydrogen() -> None:
    d0 = pd.DataFrame(
        [
            [2020, "Ind", "natural_gas", "gas", 37.3],
            [2020, "Ind", "hydrogen", "hydrogen", 3.6],
            [2020, "Res", "heat", "heat", 1.0],
        ],
        columns=["year", "sector", "fuel", "route", "value_tj"],
    )
    rows = [
        ["Branch", "Variable", "Scenario", "Units", "Year", "Value"],
        [
            "Transformation\\H2\\Output Fuels\\Hydrogen",
            "Output Share",
            "",
            "%",
            2020,
            100,
        ],
        [
            "Transformation\\H2\\Processes\\Electrolyser",
            "Exogenous Capacity",
            "",
            "MW",
            2020,
            7,
        ],
        [
            "Transformation\\H2\\Processes\\Electrolyser",
            "Process Efficiency",
            "",
            "%",
            2020,
            70,
        ],
        [
            "Transformation\\H2\\Processes\\Electrolyser\\Feedstock Fuels\\Electricity",
            "Feedstock Fuel Share",
            "",
            "%",
            2020,
            100,
        ],
        [
            "Transformation\\Heat\\Output Fuels\\Heat",
            "Output Share",
            "",
            "%",
            2020,
            100,
        ],
        [
            "Transformation\\Heat\\Processes\\Boiler",
            "Exogenous Capacity",
            "",
            "MW",
            2020,
            1,
        ],
    ]
    sup = read_supply(read_rows(rows, "t"), load_catalog(), None, [2020])
    opts = WriterOptions(years=[2020], slices=[TimeSlice("y", 8760.0)], expansion=False)
    planning, manifest, _ = build_planning(d0, sup, opts)
    system = planning["system"]
    assert system["carrier_converter_array"][0]["capacity"] == [pytest.approx(10.0)]
    assert system["hydrogen_demand_array"][0]["name"] == "h2_Ind"
    assert {b["carrier"] for b in manifest["backstops"]} == {"electric", "gas"}
    assert {p["fuel"] for p in manifest["pending"]} == {"heat"}
    assert (
        "process on a carrier gtopt has no node for (skipped)" in sup.issues.by_kind()
    )
    # Without a hydrogen process the hydrogen D0 stays pending.
    planning, manifest, _ = build_planning(d0, Supply(), opts)
    assert "hydrogen_demand_array" not in planning["system"]
    assert {p["fuel"] for p in manifest["pending"]} == {"heat", "hydrogen"}
    with pytest.raises(ValueError, match="load shape"):
        build_planning(
            d0,
            Supply(),
            WriterOptions(
                years=[2020], slices=[TimeSlice("y", 8760.0)], load_shape={"z": 1}
            ),
        )


def test_write_case(tmp_path: Path, parts: tuple[pd.DataFrame, Supply]) -> None:
    d0, sup = parts
    opts = WriterOptions(years=YEARS, slices=SLICES, name="syn")
    path = write_case(tmp_path / "case", d0, sup, opts, {"extra.parquet": d0})
    assert path.name == "syn.json"
    table = pq.read_table(tmp_path / "case" / "input" / "Demand" / "lmax.parquet")
    assert table.column_names == ["scenario", "stage", "block", "uid", "value"]
    assert table.num_rows == 2 * 12
    manifest = json.loads((tmp_path / "case" / "leap2gtopt_manifest.json").read_text())
    assert manifest["years"] == YEARS
    assert (tmp_path / "case" / "d0.parquet").exists()
    assert (tmp_path / "case" / "extra.parquet").exists()


def test_national_d0_empty() -> None:
    empty = pd.DataFrame(columns=["year", "sector", "fuel", "route", "value_tj"])
    assert national_d0(empty, [2020]).empty


def _zip_with_flags(path: Path, encrypted: bool) -> Path:
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("$SQL$VIEWS.nx1", b"x" * 10)
        zf.writestr("fuels.nx1", b"x")
        zf.writestr("Results-S1R1.bin", b"x")
        zf.writestr("_Backup/old.zip_Safe", b"x")
        zf.writestr("AreaSettings.ini", b"x")
    if encrypted:
        raw = bytearray(path.read_bytes())
        pos = 0
        while (pos := raw.find(b"PK\x01\x02", pos)) >= 0:
            raw[pos + 8] |= 0x1  # general-purpose flag: encrypted
            pos += 4
        path.write_bytes(bytes(raw))
    return path


def test_area_inspection(tmp_path: Path) -> None:
    plain = inspect_area(_zip_with_flags(tmp_path / "a.leap", False))
    assert plain.readable and plain.members == 5
    assert plain.nexusdb_tables == ["$SQL$VIEWS", "fuels"]
    assert plain.results_files == 1 and plain.backups == 1
    assert "NexusDB" in plain.summary()
    enc = _zip_with_flags(tmp_path / "b.leap", True)
    info = inspect_area(enc)
    assert info.encrypted == 5 and not info.readable
    with pytest.raises(LeapAreaError, match="Export to Excel"):
        require_readable(enc)
    assert require_readable(tmp_path / "a.leap").members == 5
    (tmp_path / "c.leap").write_bytes(b"nope")
    with pytest.raises(LeapAreaError, match="not a ZIP"):
        inspect_area(tmp_path / "c.leap")
