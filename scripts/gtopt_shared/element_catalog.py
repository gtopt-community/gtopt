# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Field tables of the element reference (``docs/elements/*.md``).

The element reference has one guide per domain (network, generation,
hydro, ...) and one section per ``System`` element array.  The prose,
the JSON example and the formulation of each section are written by
hand; the field table between the markers ::

    <!-- BEGIN generated-fields bus_array -->
    <!-- END generated-fields bus_array -->

is generated here from the JSON contract snapshot
(``gtopt_shared/data/json_contracts.json``, the field list) and
:mod:`gtopt_shared.field_meta` (type, description, default).  Units
come from the ``[unit]`` tag of the field description, else from the
field's row in ``docs/input-data.md``.

``python -m gtopt_shared.element_catalog --update`` rewrites the tables,
``--check`` (the default) exits 1 when one is stale.  The drift test
``gtopt_shared/tests/test_element_catalog_sync.py`` also checks that
every element array has a section and a valid JSON example.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

from gtopt_shared import field_meta, json_contracts

#: Element guides, relative to the repository root.
ELEMENTS_DIR = ("docs", "elements")
#: Input data reference, relative to the repository root.
INPUT_DATA = ("docs", "input-data.md")


@dataclass(frozen=True)
class Domain:
    """One element guide: ``docs/elements/<slug>.md``."""

    slug: str
    title: str
    arrays: tuple[str, ...]


#: Domain of every ``System`` element array, in guide order.
DOMAINS: tuple[Domain, ...] = (
    Domain(
        "network",
        "Network",
        (
            "bus_array",
            "line_array",
            "line_commitment_array",
            "capacitor_array",
            "contingency_array",
            "flowgate_array",
            "reliability_zone_array",
        ),
    ),
    Domain(
        "generation",
        "Generation",
        (
            "generator_array",
            "generator_profile_array",
            "capacity_profile_array",
            "commitment_array",
            "simple_commitment_array",
            "plant_array",
            "fuel_array",
            "fuel_group_array",
        ),
    ),
    Domain(
        "demand",
        "Demand",
        ("demand_array", "demand_profile_array", "datacenter_array"),
    ),
    Domain("storage", "Storage", ("battery_array", "converter_array")),
    Domain(
        "hydro",
        "Hydro",
        (
            "junction_array",
            "waterway_array",
            "flow_array",
            "reservoir_array",
            "turbine_array",
            "pump_array",
            "reservoir_seepage_array",
            "reservoir_production_factor_array",
            "reservoir_discharge_limit_array",
            "flow_right_array",
            "volume_right_array",
            "operation_table_array",
        ),
    ),
    Domain(
        "reserves",
        "Reserves and inertia",
        (
            "reserve_zone_array",
            "reserve_provision_array",
            "reserve_market_array",
            "inertia_zone_array",
            "inertia_provision_array",
        ),
    ),
    Domain(
        "emissions",
        "Emissions",
        (
            "emission_array",
            "emission_zone_array",
            "emission_source_array",
            "allowance_pool_array",
        ),
    ),
    Domain(
        "gas",
        "Gas network and LNG",
        (
            "gas_node_array",
            "gas_supply_array",
            "gas_demand_array",
            "gas_pipe_array",
            "gas_compressor_array",
            "gas_turbine_array",
            "lng_terminal_array",
        ),
    ),
    Domain(
        "carriers",
        "Energy carriers",
        (
            "thermal_node_array",
            "thermal_storage_array",
            "hydrogen_node_array",
            "hydrogen_storage_array",
            "hydrogen_demand_array",
            "ammonia_node_array",
            "ammonia_storage_array",
            "diesel_node_array",
            "diesel_tank_array",
            "diesel_route_array",
            "diesel_supply_array",
            "diesel_demand_array",
            "diesel_generator_link_array",
            "fuel_oil_node_array",
            "fuel_oil_tank_array",
            "fuel_oil_route_array",
            "fuel_oil_supply_array",
            "fuel_oil_demand_array",
            "fuel_oil_generator_link_array",
            "coal_grade_array",
            "coal_node_array",
            "coal_stockpile_array",
            "coal_route_array",
            "coal_supply_array",
            "coal_demand_array",
            "coal_generator_link_array",
            "firewood_node_array",
            "firewood_supply_array",
            "firewood_demand_array",
            "firewood_generator_link_array",
            "lpg_node_array",
            "lpg_supply_array",
            "lpg_demand_array",
            "kerosene_node_array",
            "kerosene_supply_array",
            "kerosene_demand_array",
            "thermal_demand_array",
            "carrier_converter_array",
            "commodity_node_array",
            "commodity_storage_array",
            "commodity_demand_array",
            "carrier_process_array",
            "operating_map_array",
        ),
    ),
    Domain(
        "constraints",
        "User constraints and coupling",
        (
            "user_param_array",
            "user_set_array",
            "user_table_array",
            "decision_variable_array",
            "user_constraint_array",
            "user_model_array",
            "future_cost_array",
        ),
    ),
)

#: Input reference of every array: (guide under docs/, heading text).  The
#: heading also scopes the unit lookup in ``docs/input-data.md``.
INPUT_SECTIONS: dict[str, tuple[str, str]] = {
    "bus_array": ("input-data.md", "3.1 Bus"),
    "line_array": ("input-data.md", "3.4 Line"),
    "line_commitment_array": ("input-data.md", "3.31 Line Commitment"),
    "contingency_array": ("input-data.md", "3.37 Contingency"),
    "flowgate_array": ("input-data.md", "3.47 Flowgate"),
    "fuel_group_array": ("input-data.md", "3.48 Fuel Group"),
    "capacitor_array": (
        "input-data.md",
        "Capacitor banks (`capacitor_array`, LinDistFlow)",
    ),
    "generator_array": ("input-data.md", "3.2 Generator"),
    "generator_profile_array": ("input-data.md", "3.15 Generator Profile"),
    "capacity_profile_array": (
        "input-data.md",
        "Capacity Profile (`capacity_profile_array`)",
    ),
    "commitment_array": ("input-data.md", "3.23 Commitment"),
    "simple_commitment_array": ("input-data.md", "3.23 Commitment"),
    "plant_array": ("input-data.md", "3.30 Plant"),
    "fuel_array": ("input-data.md", "3.29 Fuel"),
    "demand_array": ("input-data.md", "3.3 Demand"),
    "demand_profile_array": ("input-data.md", "3.16 Demand Profile"),
    "datacenter_array": ("input-data.md", "3.39 Data Center"),
    "battery_array": ("input-data.md", "3.5 Battery"),
    "converter_array": ("input-data.md", "3.6 Converter"),
    "junction_array": ("input-data.md", "3.7 Junction"),
    "waterway_array": ("input-data.md", "3.8 Waterway"),
    "flow_array": ("input-data.md", "3.11 Flow (Inflow)"),
    "reservoir_array": ("input-data.md", "3.9 Reservoir"),
    "turbine_array": ("input-data.md", "3.10 Turbine"),
    "pump_array": ("input-data.md", "3.33 Pump"),
    "reservoir_seepage_array": (
        "input-data.md",
        "3.12 Reservoir Seepage (formerly Filtration)",
    ),
    "reservoir_production_factor_array": (
        "input-data.md",
        "3.13 Reservoir Production Factor",
    ),
    "reservoir_discharge_limit_array": (
        "input-data.md",
        "3.14 Reservoir Discharge Limit",
    ),
    "flow_right_array": ("input-data.md", "3.20 Flow Right"),
    "volume_right_array": ("input-data.md", "3.21 Volume Right"),
    "operation_table_array": ("input-data.md", "3.46 Operation Table"),
    "reserve_zone_array": ("input-data.md", "3.17 Reserve Zone"),
    "reserve_provision_array": ("input-data.md", "3.18 Reserve Provision"),
    "reserve_market_array": ("input-data.md", "3.36 Reserve Market"),
    "inertia_zone_array": (
        "input-data.md",
        "3.18 bis Inertia Zone (commitment-dependent requirement)",
    ),
    "inertia_provision_array": ("input-data.md", "3.32 Inertia Provision"),
    "reliability_zone_array": ("input-data.md", "3.43 Reliability Zone"),
    "emission_array": ("input-data.md", "3.25 Emissions"),
    "emission_zone_array": ("input-data.md", "3.25 Emissions"),
    "emission_source_array": ("input-data.md", "3.25 Emissions"),
    "allowance_pool_array": ("input-data.md", "3.25 Emissions"),
    "gas_node_array": ("input-data.md", "3.27 Gas Network"),
    "gas_supply_array": ("input-data.md", "3.27 Gas Network"),
    "gas_demand_array": ("input-data.md", "3.27 Gas Network"),
    "gas_pipe_array": ("input-data.md", "3.27 Gas Network"),
    "gas_compressor_array": ("input-data.md", "3.27 Gas Network"),
    "gas_turbine_array": ("input-data.md", "3.27 Gas Network"),
    "lng_terminal_array": ("input-data.md", "3.35 LNG Terminal"),
    "thermal_node_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "thermal_storage_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "hydrogen_node_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "hydrogen_storage_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "commodity_node_array": (
        "input-data.md",
        "3.41 Commodities and carrier processes (OSeMOSYS-style)",
    ),
    "commodity_storage_array": (
        "input-data.md",
        "3.41 Commodities and carrier processes (OSeMOSYS-style)",
    ),
    "commodity_demand_array": (
        "input-data.md",
        "3.41 Commodities and carrier processes (OSeMOSYS-style)",
    ),
    "carrier_process_array": (
        "input-data.md",
        "3.41 Commodities and carrier processes (OSeMOSYS-style)",
    ),
    "hydrogen_demand_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "ammonia_node_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "ammonia_storage_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "diesel_node_array": (
        "input-data.md",
        "3.38 Diesel carrier",
    ),
    "diesel_tank_array": (
        "input-data.md",
        "3.38 Diesel carrier",
    ),
    "diesel_route_array": (
        "input-data.md",
        "3.38 Diesel carrier",
    ),
    "diesel_supply_array": (
        "input-data.md",
        "3.38 Diesel carrier",
    ),
    "diesel_demand_array": (
        "input-data.md",
        "3.38 Diesel carrier",
    ),
    "diesel_generator_link_array": (
        "input-data.md",
        "3.38 Diesel carrier",
    ),
    "fuel_oil_node_array": (
        "input-data.md",
        "3.42 Fuel oil carrier",
    ),
    "fuel_oil_tank_array": (
        "input-data.md",
        "3.42 Fuel oil carrier",
    ),
    "fuel_oil_route_array": (
        "input-data.md",
        "3.42 Fuel oil carrier",
    ),
    "fuel_oil_supply_array": (
        "input-data.md",
        "3.42 Fuel oil carrier",
    ),
    "fuel_oil_demand_array": (
        "input-data.md",
        "3.42 Fuel oil carrier",
    ),
    "fuel_oil_generator_link_array": (
        "input-data.md",
        "3.42 Fuel oil carrier",
    ),
    "coal_grade_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "coal_node_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "coal_stockpile_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "coal_route_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "coal_supply_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "coal_demand_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "coal_generator_link_array": (
        "input-data.md",
        "3.39 Coal carrier",
    ),
    "firewood_node_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "firewood_supply_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "firewood_demand_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "firewood_generator_link_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "lpg_node_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "lpg_supply_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "lpg_demand_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "kerosene_node_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "kerosene_supply_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "kerosene_demand_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "thermal_demand_array": (
        "input-data.md",
        "3.40 Thermal-use fuels and useful heat",
    ),
    "carrier_converter_array": (
        "input-data.md",
        "3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)",
    ),
    "user_param_array": ("input-data.md", "3.22 User Parameter"),
    "user_set_array": ("input-data.md", "3.45 AMPL numeric sets and tables"),
    "user_table_array": ("input-data.md", "3.45 AMPL numeric sets and tables"),
    "operating_map_array": ("input-data.md", "3.44 Operating Map"),
    "decision_variable_array": (
        "input-data.md",
        "3.34 Decision variables and user models",
    ),
    "user_constraint_array": ("input-data.md", "3.19 User Constraint"),
    "user_model_array": (
        "input-data.md",
        "3.34 Decision variables and user models",
    ),
    "future_cost_array": ("input-data.md", "3.26 Future Cost"),
}

#: Field metadata of the arrays that :data:`field_meta.FIELD_META` does not
#: cover.  ``FIELD_META`` is the igtopt worksheet set: these two arrays hold
#: nested blocks that do not flatten into a sheet, so igtopt excludes them
#: (``TEMPLATE_EXCLUDED_ARRAYS``) and ``test_json_contracts_sync`` requires
#: them to stay out of ``FIELD_META``.
#: Same tuple layout: ``(field, json_type, required, description, example)``.
EXTRA_FIELD_META: dict[str, list[tuple[str, str, bool, str, object]]] = {
    "datacenter_array": [
        ("uid", "integer", True, "Unique data-center identifier", 1),
        (
            "name",
            "string",
            True,
            "Site name (cohort demands are <name>_<cohort>)",
            "dc_rm",
        ),
        (
            "active",
            "integer | array | filename",
            False,
            "1 = active, 0 = inactive (default: 1)",
            None,
        ),
        ("type", "string", False, "Optional tag; metadata only", None),
        ("bus", "integer or string (uid or name)", True, "Bus of the site", "b1"),
        (
            "cohort_array",
            "JSON array",
            True,
            "GPU cohorts {uid, name, tokens_per_mwh [Gtok/MWh], capacity, "
            "expcap, expmod, capmax, annual_capcost, overnight_capcost, "
            "economic_life, wacc, fixed_om_cost, lifetime, integer_expmod}",
            None,
        ),
        (
            "token_tranches",
            "JSON array",
            False,
            "Token-demand curve: tranches {price [$/Gtok], quantity [Gtok/h]}",
            None,
        ),
        (
            "firm_share",
            "number",
            False,
            "Share of the built IT capacity served every block [p.u.]; default 0",
            None,
        ),
        (
            "utilization",
            "number",
            False,
            "Nominal utilisation of the IT capacity in the budget row [p.u.]; "
            "default 1",
            None,
        ),
        (
            "curtail_budget",
            "number",
            False,
            "Largest unserved share of the nominal window energy [p.u.]; "
            "unset = no budget row",
            None,
        ),
        (
            "flex_window",
            "string",
            False,
            "Window of the curtailment budget: day (default) or stage",
            None,
        ),
        (
            "shift_array",
            "JSON array",
            False,
            "Spatial shifts {datacenter, cost [$/Gtok], quantity [Gtok/h]}",
            None,
        ),
        (
            "capacity",
            "number | array | filename",
            False,
            "Installed facility (shell + connection) capacity [MW]",
            None,
        ),
        (
            "expcap",
            "number | array | filename",
            False,
            "Facility capacity per module [MW]",
            None,
        ),
        (
            "expmod",
            "number | array | filename",
            False,
            "Maximum facility modules",
            None,
        ),
        (
            "capmax",
            "number | array | filename",
            False,
            "Maximum facility capacity [MW]",
            None,
        ),
        (
            "annual_capcost",
            "number | array | filename",
            False,
            "Annual facility cost [$/MW-year]",
            None,
        ),
        (
            "annual_derating",
            "number | array | filename",
            False,
            "Annual facility derating [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            "boolean (true/false)",
            False,
            "Integer facility modules",
            None,
        ),
        (
            "overnight_capcost",
            "number | array | filename",
            False,
            "Overnight facility cost [$/MW]",
            None,
        ),
        (
            "economic_life",
            "number | array | filename",
            False,
            "Facility annuity life [years]",
            None,
        ),
        ("wacc", "number | array | filename", False, "Private rate [p.u./year]", None),
        (
            "fixed_om_cost",
            "number | array | filename",
            False,
            "Facility fixed O&M [$/MW-year]",
            None,
        ),
        (
            "lifetime",
            "number",
            False,
            "Facility service life [years] (retirement, opt-in)",
            None,
        ),
    ],
    "reserve_market_array": [
        ("uid", "integer", True, "Unique market identifier", 1),
        ("name", "string", True, "Market name", "daily"),
        (
            "active",
            "integer | array | filename",
            False,
            "1 = active (default: 1)",
            None,
        ),
        ("type", "string", False, "Element type tag (free-form metadata)", None),
        ("description", "string", False, "Optional free-text description", None),
        (
            "rules",
            "string",
            False,
            "Operator rule profile: generic or cen (default: generic)",
            None,
        ),
        ("auction_day", "string", False, "Auction day (provenance header)", None),
        (
            "bases_version",
            "string",
            False,
            "Version of the auction rules (provenance header)",
            None,
        ),
        (
            "resolution_ids",
            "JSON array",
            False,
            "Resolution identifiers (provenance header)",
            None,
        ),
        (
            "start_hour",
            "number",
            False,
            "Clock hour of the first block of the horizon [h] (default: 0)",
            None,
        ),
        (
            "block_array",
            "JSON array",
            False,
            "Offer blocks {name, start_hour, end_hour} (generic: one block ALL; cen: five)",
            None,
        ),
        (
            "service_array",
            "JSON array",
            False,
            "Services {name, reserve_zone, direction, gamma, min_mw}: "
            "one direction of one ReserveZone",
            None,
        ),
        (
            "participant_array",
            "JSON array",
            False,
            "Participants {name, group} and their business group",
            None,
        ),
        (
            "configuration_array",
            "JSON array",
            False,
            "Bidding units {name, participant, generator, reserve_provision, "
            "technology, status, nominal_capacity}",
            None,
        ),
        (
            "capacity_array",
            "JSON array",
            False,
            "Offered capacity {configuration, service, enabled, max_mw, "
            "limitation, available, day}",
            None,
        ),
        (
            "theta_array",
            "JSON array",
            False,
            "Caps per technology and service {technology, service, theta}",
            None,
        ),
        (
            "offer_array",
            "JSON array",
            False,
            "Price-only offers {configuration, service, block, price, day}",
            None,
        ),
        (
            "pivotal_array",
            "JSON array",
            False,
            "Optional pivotal flags {service, block, group, day}",
            None,
        ),
        (
            "participant_table",
            "string",
            False,
            "Input table with more participant rows",
            None,
        ),
        (
            "configuration_table",
            "string",
            False,
            "Input table with more configuration rows",
            None,
        ),
        (
            "capacity_table",
            "string",
            False,
            "Input table with more capacity rows",
            None,
        ),
        ("theta_table", "string", False, "Input table with more theta rows", None),
        ("offer_table", "string", False, "Input table with more offer rows", None),
        ("pivotal_table", "string", False, "Input table with more pivotal rows", None),
    ],
    "carrier_process_array": [
        ("uid", "integer", True, "Unique process identifier", 1),
        ("name", "string", True, "Process (technology) name", "SRE"),
        (
            "active",
            "integer | array | filename",
            False,
            "1 = active, 0 = inactive (default: 1)",
            None,
        ),
        ("type", "string", False, "Optional tag; metadata only", None),
        (
            "inputs",
            "JSON array",
            False,
            "Input flows {node_carrier, node, ratio, mode} withdrawn per "
            "unit of activity",
            None,
        ),
        (
            "outputs",
            "JSON array",
            False,
            "Output flows {node_carrier, node, ratio, mode} injected per "
            "unit of activity",
            None,
        ),
        (
            "vcost",
            "number | array | filename",
            False,
            "Variable cost per unit of activity [$/energy]",
            None,
        ),
        (
            "capacity_factor",
            "number | array | filename",
            False,
            "Share of the capacity usable per block [p.u.]; default 1",
            None,
        ),
        (
            "capacity_to_activity",
            "number",
            False,
            "Activity rate of one capacity unit [activity/capacity]; default 1",
            None,
        ),
        (
            "annual_fixed_cost",
            "number | array | filename",
            False,
            "Fixed cost of the installed capacity, residual included [$/capacity-year]",
            None,
        ),
        (
            "capmin",
            "number | array | filename",
            False,
            "Minimum installed capacity per stage [capacity]",
            None,
        ),
        (
            "lifetime",
            "number",
            False,
            "Operational life of each build [years]; unset = never retires",
            None,
        ),
        (
            "capacity",
            "number | array | filename",
            False,
            "Residual (existing) capacity per stage [capacity]",
            None,
        ),
        ("expcap", "number | array | filename", False, "Capacity per module", None),
        (
            "expmod",
            "number | array | filename",
            False,
            "Maximum expansion modules per stage",
            None,
        ),
        (
            "capmax",
            "number | array | filename",
            False,
            "Maximum total installed capacity [capacity]",
            None,
        ),
        (
            "annual_capcost",
            "number | array | filename",
            False,
            "Annuity of a build [$/capacity-year]",
            None,
        ),
        (
            "annual_derating",
            "number | array | filename",
            False,
            "Annual derating factor [p.u./year]",
            None,
        ),
        ("integer_expmod", "boolean", False, "Integer expansion modules", None),
        (
            "overnight_capcost",
            "number | array | filename",
            False,
            "Overnight cost [$/capacity]; annuity when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            "number | array | filename",
            False,
            "Annuity life [years]",
            None,
        ),
        (
            "wacc",
            "number | array | filename",
            False,
            "Discount rate of the annuity [p.u./year]",
            None,
        ),
    ],
    "operating_map_array": [
        ("uid", "integer", True, "Unique map identifier", 1),
        ("name", "string", True, "Map name", "ads_cop"),
        (
            "active",
            "integer | array | filename",
            False,
            "1 = active, 0 = inactive (default: 1)",
            None,
        ),
        ("type", "string", False, "Optional tag; metadata only", None),
        (
            "host",
            "integer | string",
            True,
            "Host element (uid or name): CarrierProcess, Turbine or Pump",
            None,
        ),
        (
            "host_class",
            "string",
            False,
            "carrier_process (default) | turbine | pump",
            None,
        ),
        (
            "axes",
            "JSON array",
            False,
            "State axes {name, source, unit, value, grid, reference, ref}; unit required",
            None,
        ),
        (
            "values",
            "JSON array",
            False,
            "Value columns {name, unit, param}; unit required",
            None,
        ),
        (
            "points",
            "JSON array",
            False,
            "Table rows [axis values..., values...]; or `param` references",
            None,
        ),
        (
            "flows",
            "JSON array",
            False,
            "Bindings {flow, value, factor}: flow ratio (inputs[i]/outputs[i]) or "
            "production_factor / pump_factor = value x factor",
            None,
        ),
        (
            "formulation",
            "string",
            False,
            "fixed | indexed | modes (process); fixed | iterative | taylor "
            "(turbine); fixed | iterative (pump); default by axis sources",
            None,
        ),
        (
            "extrapolate",
            "string",
            False,
            "error (default) | clamp outside the table domain",
            None,
        ),
        (
            "capacity_value",
            "string",
            False,
            "Value column read as the capacity per unit of activity",
            None,
        ),
    ],
    "user_set_array": [
        ("name", "string", True, "Set name (AMPL identifier)", "TGEN"),
        ("elements", "JSON array", False, "Numeric members (axis grid)", None),
        ("unit", "string", False, "Unit of the members; checked on use", None),
    ],
    "user_table_array": [
        ("name", "string", True, "Param name (AMPL identifier)", "cop"),
        ("index_sets", "JSON array", False, "One set name per dimension", None),
        ("keys", "JSON array", False, "One key tuple per entry", None),
        ("values", "JSON array", False, "One value per key", None),
        ("unit", "string", False, "Unit of the values; checked on use", None),
    ],
    "user_model_array": [
        ("uid", "integer", True, "Unique model identifier", 1),
        ("name", "string", True, "Model name", "m1"),
        (
            "active",
            "integer | array | filename",
            False,
            "1 = active (default: 1)",
            None,
        ),
        ("description", "string", False, "Optional free-text description", None),
        (
            "tag",
            "string",
            False,
            "Tag shared by the bundled variables and constraints",
            None,
        ),
        (
            "variable_array",
            "JSON array",
            False,
            "DecisionVariable entries of the model",
            None,
        ),
        (
            "constraint_array",
            "JSON array",
            False,
            "UserConstraint entries of the model",
            None,
        ),
    ],
}

_BEGIN_RE = re.compile(
    r"<!-- BEGIN generated-fields (\w+) -->\n.*?<!-- END generated-fields \1 -->",
    re.DOTALL,
)
#: ``[unit]`` tag of a field description.  A Markdown link label
#: (``[label](target)``, ``[label][ref]``) is not a unit: the closing
#: bracket must not be followed by ``(`` or ``[``.
_UNIT_TAG_RE = re.compile(r"(?<!\])\[([^\]\[{}\"=,]{1,24})\](?![(\[])")
_DEFAULT_RE = re.compile(r"\bdefault[:=]?\s+([^;,)]+)", re.IGNORECASE)
_TICK_RE = re.compile(r"`([a-z_][a-z0-9_]*)`")
_HEADING_RE = re.compile(r"^(#{1,6})\s+(.*?)\s*$")


def github_anchor(heading: str) -> str:
    """GitHub heading anchor of ``heading``."""
    text = heading.strip().lower()
    text = re.sub(r"[^\w\- ]", "", text)
    return text.replace(" ", "-")


def element_type(array: str) -> str:
    """Contract type of the ``System`` array ``array``."""
    return json_contracts.array_types()[array]


def all_arrays() -> list[str]:
    """Every ``*_array`` of the ``System`` contract, in contract order."""
    return list(json_contracts.array_types())


def domain_of(array: str) -> Domain | None:
    """Domain whose guide documents ``array``."""
    return next((d for d in DOMAINS if array in d.arrays), None)


# ── unit lookup in docs/input-data.md ────────────────────────────────────


@dataclass(frozen=True)
class _Row:
    """One field row of an input-data table."""

    fields: tuple[str, ...]
    units: str
    description: str
    context: str  # text since the heading, before the table


def _split_row(line: str) -> list[str]:
    cells = re.split(r"(?<!\\)\|", line.strip())
    return [c.strip() for c in cells[1:-1]]


def _input_rows(text: str) -> dict[str, list[_Row]]:
    """``{level-3 heading: rows}`` of every table with a Units column."""
    out: dict[str, list[_Row]] = {}
    heading = ""
    sub = ""
    context: list[str] = []
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        m = _HEADING_RE.match(line)
        if m:
            if len(m.group(1)) <= 3:
                heading = m.group(2)
            sub = m.group(2)
            context = []
            i += 1
            continue
        if line.startswith("|") and i + 1 < len(lines) and "---" in lines[i + 1]:
            header = [c.lower() for c in _split_row(line)]
            i += 2
            rows: list[list[str]] = []
            while i < len(lines) and lines[i].startswith("|"):
                rows.append(_split_row(lines[i]))
                i += 1
            if "units" in header:
                u_col = header.index("units")
                d_col = header.index("description") if "description" in header else -1
                ctx = sub + "\n" + "\n".join(context[-6:])
                for row in rows:
                    if len(row) <= u_col:
                        continue
                    names = tuple(_TICK_RE.findall(row[0]))
                    desc = row[d_col] if 0 <= d_col < len(row) else ""
                    for key in sorted({heading, sub}):
                        out.setdefault(key, []).append(
                            _Row(names, row[u_col], desc, ctx)
                        )
            context = []
            continue
        if line.strip():
            context.append(line)
        i += 1
    return out


def _lookup(rows: list[_Row], array: str, field: str) -> _Row | None:
    """Row of ``field``, preferring a table introduced by ``array``."""
    hits = [r for r in rows if field in r.fields]
    for row in hits:
        if f"`{array}`" in row.context or f"**`{array}`**" in row.context:
            return row
    if not hits or (array in _SHARED_SECTIONS and len(hits) > 1):
        return None
    return hits[0]


#: Arrays whose input-data section documents several elements: a field
#: matches only in the table introduced by the array's own name.
_SHARED_SECTIONS = frozenset(
    a
    for a, (doc, head) in INPUT_SECTIONS.items()
    if sum(1 for v in INPUT_SECTIONS.values() if v == (doc, head)) > 1
)


# ── table rendering ──────────────────────────────────────────────────────


#: Development-tracker references (``(issue #504)``, ``gtopt-dev#12``,
#: ``#741``) carried by some field descriptions: not public text.
_ISSUE_PAREN_RE = re.compile(r"\s*\([^()]*#\d+[^()]*\)")
_ISSUE_RE = re.compile(
    r"\s*(?:\bissue\s+)?(?<![(\w-])[\w-]*#\d+(?![\w-])", re.IGNORECASE
)


def _public(text: str) -> str:
    """``text`` without development-tracker references."""
    return _ISSUE_RE.sub("", _ISSUE_PAREN_RE.sub("", text))


def _cell(text: str) -> str:
    text = " ".join(_public(str(text)).split())
    text = text.replace("|", "\\|")
    return re.sub(r"(?<!\\)\$", r"\\$", text)


def _clean_units(units: str) -> str:
    units = units.strip().strip("`")
    return "" if units in {"—", "-", ""} else units


def _default(required: bool, description: str) -> str:
    if required:
        return "required"
    m = _DEFAULT_RE.search(description)
    if not m:
        return "—"
    value = m.group(1).strip().rstrip(".").strip()
    return value if len(value) <= 24 else "—"


def field_rows(array: str, input_rows: dict[str, list[_Row]]) -> list[list[str]]:
    """``[field, type, units, default, meaning]`` of every contract field."""
    contract = element_type(array)
    info = json_contracts.load_snapshot()["types"][contract]
    meta = {
        m[0]: m
        for m in field_meta.FIELD_META.get(array, EXTRA_FIELD_META.get(array, []))
    }
    doc, head = INPUT_SECTIONS[array]
    rows = input_rows.get(head, []) if doc == "input-data.md" else []
    required = set(info.get("required", ()))
    out = []
    for name in info["fields"]:
        entry = meta.get(name)
        row = _lookup(rows, array, name)
        if entry is not None:
            jtype, req, desc = entry[1], entry[2], entry[3]
        else:
            jtype = info["kinds"].get(name, "")
            req = name in required
            desc = row.description if row else ""
        tag = _UNIT_TAG_RE.search(desc)
        units = tag.group(1) if tag else (_clean_units(row.units) if row else "")
        out.append(
            [
                f"`{name}`",
                _cell(jtype),
                _cell(units) or "—",
                _cell(_default(req, desc)),
                _cell(desc) or "—",
            ]
        )
    return out


def input_link(array: str, from_dir: str = "elements") -> str:
    """Relative Markdown link of the array's input reference."""
    doc, head = INPUT_SECTIONS[array]
    prefix = "../" if from_dir else ""
    anchor = f"#{github_anchor(head)}" if head else ""
    label = f"§{head.split(' ', 1)[0]}" if head[:1].isdigit() else doc
    if doc == "input-data.md":
        label = f"input data {label}" if head[:1].isdigit() else "input data"
    return f"[{label}]({prefix}{doc}{anchor})"


def render_block(array: str, input_rows: dict[str, list[_Row]]) -> str:
    """Generated block (markers included) of ``array``."""
    lines = [
        f"<!-- BEGIN generated-fields {array} -->",
        "<!-- generated by python -m gtopt_shared.element_catalog --update -->",
        "",
        f"Contract type `{element_type(array)}`;",
        f"input reference: {input_link(array)}.",
        "",
        "| Field | Type | Units | Default | Meaning |",
        "|-------|------|-------|---------|---------|",
    ]
    lines += ["| " + " | ".join(r) + " |" for r in field_rows(array, input_rows)]
    lines += ["", f"<!-- END generated-fields {array} -->"]
    return "\n".join(lines)


def guide_path(root: Path, domain: Domain) -> Path:
    """Path of ``domain``'s guide."""
    return root.joinpath(*ELEMENTS_DIR, f"{domain.slug}.md")


def regenerate(text: str, input_rows: dict[str, list[_Row]]) -> str:
    """``text`` with every generated block refreshed."""
    return _BEGIN_RE.sub(lambda m: render_block(m.group(1), input_rows), text)


def load_input_rows(root: Path) -> dict[str, list[_Row]]:
    """Unit rows of ``docs/input-data.md``."""
    return _input_rows(root.joinpath(*INPUT_DATA).read_text(encoding="utf-8"))


def stale_guides(root: Path, update: bool = False) -> list[Path]:
    """Guides whose generated blocks are out of date (rewritten if ``update``)."""
    rows = load_input_rows(root)
    stale = []
    for domain in DOMAINS:
        path = guide_path(root, domain)
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8")
        fresh = regenerate(text, rows)
        if fresh != text:
            stale.append(path)
            if update:
                path.write_text(fresh, encoding="utf-8")
    return stale


def main(argv: list[str] | None = None) -> int:
    """Regenerate (``--update``) or verify (``--check``) the field tables."""
    parser = argparse.ArgumentParser(
        prog="python -m gtopt_shared.element_catalog",
        description=__doc__.split("\n\n", 1)[0] if __doc__ else None,
    )
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--update", action="store_true", help="rewrite the tables")
    group.add_argument(
        "--check", action="store_true", help="exit 1 when a table is stale (default)"
    )
    parser.add_argument(
        "--repo-root", type=Path, default=None, help="gtopt source checkout"
    )
    args = parser.parse_args(argv)
    root = args.repo_root or json_contracts.find_repo_root()
    if root is None:
        print("error: gtopt source checkout not found", file=sys.stderr)
        return 2
    stale = stale_guides(root, update=args.update)
    for path in stale:
        verb = "updated" if args.update else "stale"
        print(f"{verb}: {path}", file=sys.stderr if not args.update else sys.stdout)
    if stale and not args.update:
        print("run `python -m gtopt_shared.element_catalog --update`", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
