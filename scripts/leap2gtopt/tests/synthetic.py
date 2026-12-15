# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A small synthetic LEAP-like area, written in every layout the reader takes.

Two demand sectors x three fuels (electricity, natural gas, diesel), one
electricity-generation module, two resources, three scenarios
(Current Accounts 2020 -> Reference -> Policy), years 2020-2022 and four
time slices.  All numbers are invented; the expected final energy is
computed by hand in :data:`EXPECTED_TJ`.

Tree (units in brackets)::

    Key\\Industry Production                AL 500, 550, 600 [Thousand Tonne]
    Demand\\Residential                    AL 1000 x 1.02^t [Thousand Household]
      Cooking                              AL 100 %, FEI 10 [GJ/Household]
        Electricity                        share 40 % (Policy: 60 % in 2022)
        Natural Gas                        share 60 % (Policy: 40 % in 2022)
      Lighting                             AL 100 %, FEI 2 [GJ/Household]
        Electricity                        share 100 %
    Demand\\Industry                        (activity from the key assumption)
      Process Heat                         UEI 4 [GJ/Tonne] (useful method)
        Natural Gas                        AL 70 %, efficiency 90 %
        Diesel                             AL 30 %, efficiency 80 %
      Motors                               Total Energy 1, 1.1, 1.2 [PJ]
        Electricity                        share 100 %
"""

from __future__ import annotations

import csv
from collections.abc import Iterable
from pathlib import Path
from typing import Any

YEARS = (2020, 2021, 2022)
SLICES = (
    ("Summer Day", 2190.0),
    ("Summer Night", 2190.0),
    ("Winter Day", 2190.0),
    ("Winter Night", 2190.0),
)
LOAD_SHARE = {
    "Summer Day": 0.3,
    "Summer Night": 0.2,
    "Winter Day": 0.3,
    "Winter Night": 0.2,
}

_HH = [1000.0 * 1.02**i for i in range(3)]  # thousand households
_IND = [500.0, 550.0, 600.0]  # thousand tonnes
_EG = "Transformation\\Electricity Generation\\"


def _row(
    path: str, var: str, unit: str | None, scen: str, values: Iterable[float]
) -> dict[str, Any]:
    return {
        "path": path,
        "var": var,
        "unit": unit,
        "scen": scen,
        "values": list(values),
    }


def rows() -> list[dict[str, Any]]:
    """Every data record of the area (yearly values)."""
    ca, ref, pol = "Current Accounts", "Reference", "Policy"
    out = [
        _row("Key\\Industry Production", "Activity Level", "Thousand Tonne", "", _IND),
        _row(
            "Demand\\Residential", "Activity Level", "Thousand Household", ca, _HH[:1]
        ),
        _row("Demand\\Residential", "Activity Level", "Thousand Household", ref, _HH),
        _row("Demand\\Residential\\Cooking", "Activity Level", "%", "", [100] * 3),
        _row(
            "Demand\\Residential\\Cooking",
            "Final Energy Intensity",
            "GJ/Household",
            "",
            [10] * 3,
        ),
        _row(
            "Demand\\Residential\\Cooking\\Electricity", "Fuel Share", "%", "", [40] * 3
        ),
        _row(
            "Demand\\Residential\\Cooking\\Natural Gas", "Fuel Share", "%", "", [60] * 3
        ),
        _row(
            "Demand\\Residential\\Cooking\\Electricity",
            "Fuel Share",
            "%",
            pol,
            [40, 40, 60],
        ),
        _row(
            "Demand\\Residential\\Cooking\\Natural Gas",
            "Fuel Share",
            "%",
            pol,
            [60, 60, 40],
        ),
        _row("Demand\\Residential\\Lighting", "Activity Level", "%", "", [100] * 3),
        _row(
            "Demand\\Residential\\Lighting",
            "Final Energy Intensity",
            "GJ/Household",
            "",
            [2] * 3,
        ),
        _row(
            "Demand\\Residential\\Lighting\\Electricity",
            "Fuel Share",
            "%",
            "",
            [100] * 3,
        ),
        _row(
            "Demand\\Industry\\Process Heat",
            "Useful Energy Intensity",
            "GJ/Tonne",
            "",
            [4] * 3,
        ),
        _row(
            "Demand\\Industry\\Process Heat\\Natural Gas",
            "Activity Level",
            "%",
            "",
            [70] * 3,
        ),
        _row(
            "Demand\\Industry\\Process Heat\\Natural Gas",
            "Efficiency",
            "%",
            "",
            [90] * 3,
        ),
        _row(
            "Demand\\Industry\\Process Heat\\Diesel",
            "Activity Level",
            "%",
            "",
            [30] * 3,
        ),
        _row("Demand\\Industry\\Process Heat\\Diesel", "Efficiency", "%", "", [80] * 3),
        _row("Demand\\Industry\\Motors", "Total Energy", "PJ", "", [1.0, 1.1, 1.2]),
        _row("Demand\\Industry\\Motors\\Electricity", "Fuel Share", "%", "", [100] * 3),
        # supply
        _row(
            "Transformation\\Electricity Generation\\Output Fuels\\Electricity",
            "Output Share",
            "%",
            "",
            [100] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Gas CC",
            "Exogenous Capacity",
            "MW",
            "",
            [400] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Gas CC",
            "Process Efficiency",
            "%",
            "",
            [50] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Gas CC",
            "Maximum Availability",
            "%",
            "",
            [90] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Gas CC",
            "Variable O&M Cost",
            "USD/MWh",
            "",
            [3] * 3,
        ),
        _row(
            _EG + "Processes\\Gas CC\\Feedstock Fuels\\Natural Gas",
            "Feedstock Fuel Share",
            "%",
            "",
            [100] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Diesel Engine",
            "Exogenous Capacity",
            "MW",
            "",
            [300] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Diesel Engine",
            "Process Efficiency",
            "%",
            "",
            [35] * 3,
        ),
        _row(
            _EG + "Processes\\Diesel Engine\\Feedstock Fuels\\Diesel",
            "Feedstock Fuel Share",
            "%",
            "",
            [100] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Solar PV",
            "Exogenous Capacity",
            "MW",
            "",
            [100] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Solar PV",
            "Maximum Availability",
            "%",
            "",
            [25] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Solar PV",
            "Capital Cost",
            "USD/kW",
            "",
            [900] * 3,
        ),
        _row(
            "Transformation\\Electricity Generation\\Processes\\Solar PV",
            "Lifetime",
            None,
            "",
            [25] * 3,
        ),
        _row("Resources\\Primary\\Natural Gas", "Import Cost", "USD/GJ", "", [8] * 3),
        _row("Resources\\Secondary\\Diesel", "Import Cost", "USD/GJ", "", [20] * 3),
    ]
    return out


def expected_tj(scenario: str = "Reference") -> dict[tuple[int, str, str], float]:
    """Hand-computed final energy [TJ] per (year, sector, fuel)."""
    out: dict[tuple[int, str, str], float] = {}
    for i, year in enumerate(YEARS):
        hh = _HH[i] * 1000.0  # households
        e_share = 0.6 if (scenario == "Policy" and year == 2022) else 0.4
        cook = hh * 10.0 * 1e-3  # GJ -> TJ
        out[(year, "Residential", "electricity")] = cook * e_share + hh * 2.0 * 1e-3
        out[(year, "Residential", "natural_gas")] = cook * (1.0 - e_share)
        useful = _IND[i] * 1000.0 * 4.0 * 1e-3
        out[(year, "Industry", "natural_gas")] = useful * 0.7 / 0.9
        out[(year, "Industry", "diesel")] = useful * 0.3 / 0.8
        out[(year, "Industry", "electricity")] = [1000.0, 1100.0, 1200.0][i]
    return out


def write_leap_export(path: Path, expressions: bool = False) -> Path:
    """LEAP's own "Export to Excel" layout (``All Data`` sheet).

    ``expressions=True`` writes an ``Expression`` column (``Interp``,
    ``Growth``, constants and a ``Key\\`` reference) instead of years.
    """
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "All Data"
    ws.append([None, None, None, None, "Area:", "Synthetic", "Ver:", 2])
    ws.append([])
    head = [
        "BranchID",
        "VariableID",
        "ScenarioID",
        "RegionID",
        "Branch Path",
        "Variable",
        "Scenario",
        "Region",
        "Scale",
        "Units",
        "Per...",
    ]
    if expressions:
        ws.append([*head, "Expression", None, "Level 1", "Level 2", "Level 3"])
    else:
        ws.append([*head, "Method", *YEARS])
    for i, rec in enumerate(rows()):
        scen = rec["scen"] or "Current Accounts"
        unit, per = rec["unit"], None
        if unit and "/" in unit:
            unit, per = unit.split("/", 1)
        scale = None
        if unit and unit.startswith("Thousand "):
            scale, unit = "Thousand", unit[len("Thousand ") :]
        base = [i, 1, 1, 1, rec["path"], rec["var"], scen, "Region 1", scale, unit, per]
        if expressions:
            levels = rec["path"].split("\\")[:3]
            ws.append([*base, _expression(rec), None, *levels])
        else:
            ws.append([*base, "Interp", *rec["values"]])
    _scenario_sheet(wb.create_sheet("Scenarios"))
    _slice_sheet(wb.create_sheet("Time Slices"))
    wb.save(path)
    return path


def _expression(rec: dict[str, Any]) -> str:
    vals = rec["values"]
    if rec["path"] == "Demand\\Residential" and rec["scen"] == "Reference":
        return "Growth(2%)"
    if rec["path"] == "Demand\\Industry\\Process Heat":
        return "Key\\Industry Production[Thousand Tonne] * 0 + 4"
    if len(set(vals)) == 1:
        return f"{vals[0]:g}"
    pairs = "; ".join(f"{y}; {v:g}" for y, v in zip(YEARS, vals))
    return f"Interp({pairs})"


def _scenario_sheet(ws: Any) -> None:
    ws.append(["Scenario", "Parent"])
    ws.append(["Reference", "Current Accounts"])
    ws.append(["Policy", "Reference"])


def _slice_sheet(ws: Any) -> None:
    ws.append(["Slice", "Hours"])
    for name, hours in SLICES:
        ws.append([name, hours])


def write_pelp_layout(path: Path) -> Path:
    """The PELP "Datos LEAP" layout (Rama/Rama N/Combustible/Nombre...)."""
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "Datos LEAP"
    ws.append(
        [
            "Rama",
            "Rama 1",
            "Rama 2",
            "Combustible",
            "Nombre",
            "Unidades",
            "Escenario",
            "Región",
            *YEARS,
        ]
    )
    names = {
        "Activity Level": "Nivel de Actividad",
        "Final Energy Intensity": "Intensidad Energética Final",
        "Useful Energy Intensity": "Intensidad de Energía Útil",
        "Fuel Share": "Participación de la Fuente",
        "Efficiency": "Eficiencia",
        "Total Energy": "Total Energy",
    }
    fuels = {
        "Electricity": "Electricidad",
        "Natural Gas": "Gas Natural",
        "Diesel": "Petróleo Diesel",
    }
    roots = {"Key": "Key Assumptions", "Demand": "Demanda"}
    for rec in rows():
        parts = rec["path"].split("\\")
        if parts[0] not in roots:
            continue
        fuel = fuels.get(parts[-1]) if parts[0] == "Demand" else None
        levels = parts[1:-1] if fuel else parts[1:]
        levels = (levels + [None, None])[:2]
        scen = {"": "Ambos", "Current Accounts": "Current Accounts"}.get(
            rec["scen"], rec["scen"]
        )
        ws.append(
            [
                roots[parts[0]],
                *levels,
                fuel,
                names[rec["var"]],
                rec["unit"],
                scen,
                1,
                *rec["values"],
            ]
        )
    _scenario_sheet(wb.create_sheet("Escenarios"))
    wb.save(path)
    return path


def write_csv_layout(path: Path) -> Path:
    """Long CSV: Branch, Variable, Scenario, Units, Year, Value."""
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(
            ["Branch", "Variable", "Scenario", "Region", "Units", "Year", "Value"]
        )
        for rec in rows():
            for year, value in zip(YEARS, rec["values"]):
                writer.writerow(
                    [
                        rec["path"],
                        rec["var"],
                        rec["scen"] or "All",
                        "",
                        rec["unit"] or "",
                        year,
                        value,
                    ]
                )
    return path


def write_results_export(
    path: Path, values: dict[tuple[int, str], float], unit: str = "Terajoule"
) -> Path:
    """A LEAP Results-view export: final demand by sector (rows) x years."""
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "Final Demand"
    ws.append(["Energy Demand Final Units"])
    ws.append(["Scenario: Reference, All Regions, All Fuels"])
    ws.append(["Branch: Demand"])
    ws.append([f"Units: {unit}"])
    ws.append([])
    ws.append(["Branch", *YEARS])
    for sector in ("Residential", "Industry"):
        ws.append([sector, *(values.get((y, sector), 0.0) for y in YEARS)])
    ws.append(
        [
            "Total",
            *(
                sum(values.get((y, s), 0.0) for s in ("Residential", "Industry"))
                for y in YEARS
            ),
        ]
    )
    wb.save(path)
    return path
