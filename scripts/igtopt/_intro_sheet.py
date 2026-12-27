# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Introduction-sheet content + the two static-content sheet builders.

Holds:

* ``intro_lines`` / ``SHEET_DESCRIPTIONS`` — the rows of the
  ``.introduction`` worksheet (its Sheet Guide follows the contract).
* ``_EXAMPLES``        — example data rows for a handful of the system sheets.
* ``_build_introduction_sheet`` and ``_build_boundary_cuts_sheet`` — the
  two builders that consume only static content + a ``_WorkbookStyles``
  object (no ``FIELD_META`` dependency, so they live in their own module).

Imported by :mod:`igtopt.template_builder`.  ``_WorkbookStyles`` is passed
in by the caller so this module has no dependency on openpyxl beyond what
the builders themselves import lazily.
"""

from __future__ import annotations

from typing import Any

# ------------------------------------------------------------------
# Introduction sheet content
# ------------------------------------------------------------------
_INTRO_HEAD: list[tuple[str, ...]] = [
    ("gtopt Planning Template", "TITLE"),
    ("", ""),
    (
        "This workbook is a ready-to-use template for building gtopt planning "
        "cases with the igtopt converter.",
        "BODY",
    ),
    (
        "Fill in each sheet with your system data, then run:  igtopt <this_file>.xlsx",
        "BODY",
    ),
    ("", ""),
    ("Sheet Guide", "HEADING"),
    ("", ""),
    ("Sheet name", "Header", "Description", "TABLE_HEADER"),
    ("options", "", "Global solver and I/O options (one row per option key)", "TABLE"),
]

#: One-line description of every ``Simulation`` / ``System`` array sheet.
#: ``igtopt/tests/test_template_cpp_sync.py`` fails when a contract array
#: has no entry, so a new C++ element gets a Sheet-Guide row.
SHEET_DESCRIPTIONS: dict[str, str] = {
    # Simulation
    "block_array": "Operating time blocks (hours)",
    "stage_array": "Planning stages (groups of blocks)",
    "scenario_array": "Probability-weighted scenarios",
    "phase_array": "SDDP phases (groups of stages) — leave empty for monolithic",
    "scene_array": "SDDP scenes (groups of scenarios) — leave empty for monolithic",
    "aperture_array": (
        "SDDP backward-pass apertures (scenario sampling) — leave empty for default"
    ),
    "iteration_array": "SDDP per-iteration control flags — leave empty for defaults",
    # Network
    "bus_array": "Electrical busbars (nodes)",
    "line_array": "Transmission lines, cables and transformers",
    "line_commitment_array": "Transmission switching: binary in-service status of a line",
    "capacitor_array": "Shunt capacitor / reactor banks (reactive power)",
    "contingency_array": "Branch outage sets (N-1 / N-k security)",
    "flowgate_array": "Joint limits on the flows of several lines (interface)",
    "fuel_group_array": "Daily cap on the burn of several fuels",
    # Generation
    "generator_array": "Thermal / renewable / hydro generators",
    "generator_profile_array": "Time-varying capacity-factor profiles for generators",
    "capacity_profile_array": (
        "Kind-tagged capacity-factor profiles (owner_kind = generator | demand)"
    ),
    "commitment_array": "Unit-commitment data of a generator (start-up, min up/down)",
    "simple_commitment_array": "Deprecated simplified commitment (use commitment_array)",
    "plant_array": "Physical plants grouping generator configurations",
    "fuel_array": "Fuels: price schedules, emission factors, offtake limits",
    # Demand
    "demand_array": "Electricity consumers (loads)",
    "demand_profile_array": "Time-varying load-shape profiles for demands",
    "datacenter_array": "AI data centers: GPU cohorts and token market (JSON only)",
    # Storage
    "battery_array": "Energy storage devices (batteries, pumped-hydro, etc.)",
    "converter_array": "Battery charge/discharge converter links",
    # Hydro
    "junction_array": "Hydraulic junctions (nodes)",
    "waterway_array": "Water channels between junctions",
    "flow_array": "Exogenous inflows / outflows at junctions",
    "reservoir_array": "Water reservoirs (lakes, dams)",
    "turbine_array": "Hydro turbines linking waterways to generators",
    "pump_array": "Hydro pumps of pumped-storage schemes",
    "reservoir_seepage_array": "Water seepage (filtration) losses of reservoirs",
    "reservoir_discharge_limit_array": (
        "Volume-dependent discharge limits for reservoirs (Ralco-type constraints)"
    ),
    "reservoir_production_factor_array": "Volume-dependent turbine productivity curves",
    "flow_right_array": "Water rights expressed as flows [m³/s] (irrigation, ecology)",
    "volume_right_array": "Water rights expressed as volumes [hm³] (right ledgers)",
    "operation_table_array": (
        "Values set between stages from the state and the inflows (rights)"
    ),
    # Reserves and inertia
    "reserve_zone_array": "Reserve products and their requirements",
    "reserve_provision_array": "Resource contributions to reserve zones",
    "reserve_market_array": "Day-ahead reserve auction offer books (JSON only)",
    "inertia_zone_array": "Synchronous-inertia requirements [MWs]",
    "reliability_zone_array": "Distribution reliability indices (EENS/SAIDI/SAIFI)",
    "inertia_provision_array": "Generator contributions to inertia zones",
    # Emissions
    "emission_array": "Pollutants (CO₂, CH₄, NOx, ...)",
    "emission_zone_array": "Emission policy scopes (caps, prices)",
    "emission_source_array": "Emission factors of generators per pollutant and zone",
    "allowance_pool_array": "Cap-and-trade allowance banks",
    # Gas network and LNG
    "gas_node_array": "Gas network junctions with a pressure band",
    "gas_supply_array": "Gas sources (fields, imports, regasification)",
    "gas_demand_array": "Gas loads at gas nodes",
    "gas_pipe_array": "Gas pipelines between gas nodes",
    "gas_compressor_array": "Gas compressor stations",
    "gas_turbine_array": "Generator to gas-node fuel links",
    "lng_terminal_array": "LNG storage terminals with generator fuel coupling",
    # Energy carriers
    "thermal_node_array": "Heat balance nodes",
    "thermal_storage_array": "Heat stores on thermal nodes",
    "hydrogen_node_array": "Hydrogen balance nodes",
    "hydrogen_storage_array": "Hydrogen stores (caverns, tanks)",
    "hydrogen_demand_array": "Hydrogen offtakes",
    "ammonia_node_array": "Ammonia balance nodes",
    "ammonia_storage_array": "Ammonia tanks",
    "carrier_converter_array": "Carrier-to-carrier converters (electrolysers, fuel cells)",
    "carrier_process_array": "Multi-input / multi-output carrier processes (JSON only)",
    "operating_map_array": "Operating maps: tabulated ratios of a carrier process (JSON only)",
    "commodity_node_array": "Generic commodity balance nodes (fuels, water, ...)",
    "commodity_storage_array": "Generic commodity stocks",
    "commodity_demand_array": "Generic commodity demands",
    # Fuel logistics: diesel and fuel oil (m³), coal (t), thermal-use fuels
    "diesel_node_array": "Diesel balance nodes (terminals, plant tanks)",
    "diesel_tank_array": "Diesel tanks on diesel nodes [m³]",
    "diesel_route_array": "Diesel transport (pipeline, truck, ship) between nodes",
    "diesel_supply_array": "Diesel sources: refineries, imports with ship arrivals",
    "diesel_demand_array": "Non-power diesel demands (sectors)",
    "diesel_generator_link_array": "Generator to diesel-node fuel links (heat rate)",
    "fuel_oil_node_array": "Fuel oil N°6 balance nodes (terminals, plant tanks)",
    "fuel_oil_tank_array": "Heated fuel oil tanks on fuel oil nodes [m³]",
    "fuel_oil_route_array": "Fuel oil transport (heated truck, ship) between nodes",
    "fuel_oil_supply_array": "Fuel oil sources: refineries, imports with ship arrivals",
    "fuel_oil_demand_array": "Non-power fuel oil demands (industry, marine)",
    "fuel_oil_generator_link_array": "Generator to fuel-oil-node fuel links (heat rate)",
    "coal_node_array": "Coal balance nodes (ports, plant yards)",
    "coal_grade_array": "Coal grades: heating value, sulfur, emission factors",
    "coal_stockpile_array": "Coal stockpiles on coal nodes [t]",
    "coal_route_array": "Coal transport (rail, truck, ship) between nodes",
    "coal_supply_array": "Coal sources: mines, imports with ship arrivals",
    "coal_demand_array": "Non-power coal demands",
    "coal_generator_link_array": "Generator to coal-node fuel links (blend, sulfur)",
    "firewood_node_array": "Firewood balance nodes",
    "firewood_supply_array": "Firewood sources",
    "firewood_demand_array": "Direct firewood demands",
    "firewood_generator_link_array": "Generator to firewood-node fuel links",
    "lpg_node_array": "LPG balance nodes",
    "lpg_supply_array": "LPG sources",
    "lpg_demand_array": "Direct LPG demands",
    "kerosene_node_array": "Kerosene balance nodes",
    "kerosene_supply_array": "Kerosene sources",
    "kerosene_demand_array": "Direct kerosene demands",
    "thermal_demand_array": "Useful-heat demands on thermal nodes (elastic steps)",
    # User modelling
    "user_param_array": "Named parameters for user constraints",
    "user_set_array": "Numeric AMPL sets: operating-map axis grids (JSON / PAMPL only)",
    "user_table_array": "Multi-dimensional AMPL params: operating-map data (JSON / PAMPL only)",
    "decision_variable_array": "User-defined LP columns",
    "user_constraint_array": "User-defined linear constraints (AMPL-inspired syntax)",
    "user_model_array": "Bundles of decision variables and constraints (JSON only)",
    "future_cost_array": "Future-cost function (boundary cuts) beyond the horizon",
}


def sheet_guide_rows(
    simulation_sheets: list[str], system_sheets: list[str]
) -> list[tuple[str, ...]]:
    """Sheet-Guide table rows of every array sheet, in workbook order."""
    rows: list[tuple[str, ...]] = []
    for section, sheets in (
        ("Simulation", simulation_sheets),
        ("System", system_sheets),
    ):
        rows += [
            (sheet, section, SHEET_DESCRIPTIONS.get(sheet, ""), "TABLE")
            for sheet in sheets
        ]
    return rows


_INTRO_TAIL: list[tuple[str, ...]] = [
    ("", ""),
    ("Time-series Sheets (@-sheets)", "HEADING"),
    ("", ""),
    (
        "Sheets named  Element@field  (e.g. 'Demand@lmax', 'GeneratorProfile@profile')",
        "BODY",
    ),
    (
        "are written as Parquet/CSV files to the input directory. Column headers",
        "BODY",
    ),
    (
        "must be: scenario, stage, block, then one column per element (by name).",
        "BODY",
    ),
    ("", ""),
    ("Conventions", "HEADING"),
    ("", ""),
    ("• Sheets / columns whose name starts with '.' are silently skipped.", "BODY"),
    (
        "• Leave cells empty (or use NaN) for optional fields — they are omitted from JSON.",
        "BODY",
    ),
    (
        "• Fields of type  number|array|filename  accept a scalar, an inline array",
        "BODY",
    ),
    ("  (JSON syntax, e.g. [100,90,80]), or a filename stem.", "BODY"),
    (
        "• The 'active' column accepts 1 (active) or 0 (inactive); "
        "leave blank to use the default (1).",
        "BODY",
    ),
    ("", ""),
    (
        "Generated by igtopt --make-template — re-run to refresh after C++ changes.",
        "FOOTER",
    ),
]


def intro_lines(
    simulation_sheets: list[str], system_sheets: list[str]
) -> list[tuple[str, ...]]:
    """Every row of the ``.introduction`` sheet for the given array sheets."""
    return [
        *_INTRO_HEAD,
        *sheet_guide_rows(simulation_sheets, system_sheets),
        *_INTRO_TAIL,
    ]


# ------------------------------------------------------------------
# Example rows for common sheets
# ------------------------------------------------------------------
_EXAMPLES: dict[str, list[dict[str, Any]]] = {
    "block_array": [{"uid": 1, "name": "b1", "duration": 1.0}],
    "stage_array": [{"uid": 1, "name": "s1", "first_block": 0, "count_block": 8760}],
    "scenario_array": [
        {"uid": 1, "name": "sc1", "active": 1, "probability_factor": 1.0}
    ],
    "bus_array": [
        {"uid": 1, "name": "b1", "voltage": 220.0},
        {"uid": 2, "name": "b2", "voltage": 220.0},
    ],
    "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "pmax": 100.0, "gcost": 20.0},
        {"uid": 2, "name": "g2", "bus": "b2", "pmax": 200.0, "gcost": 35.0},
    ],
    "demand_array": [
        {"uid": 1, "name": "d1", "bus": "b1", "lmax": 80.0},
        {"uid": 2, "name": "d2", "bus": "b2", "lmax": 150.0},
    ],
    "line_array": [
        {
            "uid": 1,
            "name": "l1_2",
            "bus_a": "b1",
            "bus_b": "b2",
            "tmax_ab": 200.0,
            "tmax_ba": 200.0,
            "reactance": 0.05,
        }
    ],
    "options": [],  # handled separately — no example rows in data sheet
}


def _build_introduction_sheet(
    ws: Any,
    styles: Any,
    simulation_sheets: list[str],
    system_sheets: list[str],
) -> None:
    """Populate the .introduction worksheet (one guide row per array sheet)."""
    ws.column_dimensions["A"].width = 28
    ws.column_dimensions["B"].width = 14
    ws.column_dimensions["C"].width = 58

    row = 1
    for entry in intro_lines(simulation_sheets, system_sheets):
        kind = entry[-1]
        if kind == "TITLE":
            cell = ws.cell(row=row, column=1, value=entry[0])
            cell.font = styles.title_font
            ws.merge_cells(f"A{row}:C{row}")
        elif kind == "HEADING":
            cell = ws.cell(row=row, column=1, value=entry[0])
            cell.font = styles.heading_font
            ws.merge_cells(f"A{row}:C{row}")
        elif kind == "BODY":
            cell = ws.cell(row=row, column=1, value=entry[0])
            cell.font = styles.body_font
            ws.merge_cells(f"A{row}:C{row}")
        elif kind == "FOOTER":
            cell = ws.cell(row=row, column=1, value=entry[0])
            cell.font = styles.footer_font
            ws.merge_cells(f"A{row}:C{row}")
        elif kind == "TABLE_HEADER":
            for col_idx, val in enumerate(entry[:3], start=1):
                c = ws.cell(row=row, column=col_idx, value=val)
                c.font = styles.table_header_font
                c.fill = styles.table_header_fill
        elif kind == "TABLE":
            for col_idx, val in enumerate(entry[:3], start=1):
                c = ws.cell(row=row, column=col_idx, value=val)
                c.font = styles.body_font
                if row % 2 == 0:
                    c.fill = styles.alt_row_fill
        # blank spacer rows (entry[0] == "") are left empty
        row += 1


def _build_boundary_cuts_sheet(wb: Any, styles: Any) -> None:
    """Create the boundary_cuts example worksheet."""
    ws_bc = wb.create_sheet("boundary_cuts")
    bc_headers = [
        "name",
        "iteration",
        "scene",
        "rhs",
        "Reservoir1",
        "Reservoir2",
    ]
    for col_idx, header in enumerate(bc_headers, start=1):
        cell = ws_bc.cell(row=1, column=col_idx, value=header)
        cell.font = styles.header_font_white
        cell.fill = styles.header_fill
    # Example row
    ws_bc.cell(row=2, column=1, value="bc_1_1")
    ws_bc.cell(row=2, column=2, value=1)
    ws_bc.cell(row=2, column=3, value=1)
    ws_bc.cell(row=2, column=4, value=-5000.0)
    ws_bc.cell(row=2, column=5, value=0.25)
    ws_bc.cell(row=2, column=6, value=0.75)
    ws_bc.freeze_panes = "A2"
    # Add a note explaining the sheet
    ws_bc.cell(
        row=4,
        column=1,
        value="# Columns after 'rhs' are state-variable names",
    )
    ws_bc.cell(
        row=5,
        column=1,
        value="# (reservoir/junction names). Values are gradient coefficients.",
    )
    ws_bc.cell(
        row=6,
        column=1,
        value="# 'iteration' = SDDP iteration (PLP IPDNumIte); "
        "'scene' = scene UID (PLP ISimul maps to scene UID in plp2gtopt).",
    )
