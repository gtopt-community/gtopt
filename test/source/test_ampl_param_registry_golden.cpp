// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ampl_param_registry_golden.cpp
 * @brief     Golden pin of the AMPL (class, attribute) parameter registry
 * @date      2026-11-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `register_ampl_param_dispatchers` (ampl_dispatch_registry.cpp) fills
 * the `(class, attribute) -> resolver` table read by user constraints.
 * `kGolden` below was dumped from the hand-written shims (one function
 * per pair, before the table-driven rewrite; the commodity / process
 * rows were added with those elements) and pins two contracts:
 *
 *  1. the registered set is EXACTLY the golden set (nothing dropped,
 *     nothing added by accident — adding an attribute means adding a
 *     golden row);
 *  2. every registered resolver resolves: called on a fixture element
 *     of its class it returns the golden value (the fixtures give most
 *     attributes distinct values, so a resolver wired to the wrong
 *     accessor or the wrong class fails).
 *
 * A golden row with `std::nullopt` is an attribute the fixture leaves
 * unset: it still proves the resolver is callable on a real element.
 */

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

struct GoldenParam
{
  std::string_view class_name;
  std::string_view attribute;
  std::optional<double> value;
};

[[nodiscard]] constexpr GoldenParam golden_row(std::string_view class_name,
                                               std::string_view attribute,
                                               std::optional<double> value)
{
  return {
      .class_name = class_name,
      .attribute = attribute,
      .value = value,
  };
}

// clang-format off
constexpr auto kGolden = std::to_array<GoldenParam>({
    // Dumped from the hand-written shims (origin/master 47aa89eae).
    golden_row("allowance_pool", "auction_cap", 14),
    golden_row("allowance_pool", "auction_price", 13),
    golden_row("demand", "qload", std::nullopt),
    golden_row("emission_source", "fuel_rate", std::nullopt),
    golden_row("emission_source", "upstream_fuel_rate", std::nullopt),
    golden_row("line", "loss_envelope", 180),
    golden_row("line", "lte_rating_ab", 270),
    golden_row("line", "lte_rating_ba", 271),
    golden_row("line", "ste_rating_ab", 260),
    golden_row("line", "ste_rating_ba", 261),
    golden_row("lng_terminal", "delivery_cost", 11),
    golden_row("lng_terminal", "diversion_cost", std::nullopt),
    golden_row("lng_terminal", "diversion_value", std::nullopt),
    golden_row("lng_terminal", "spot_cargo_max", 2),
    golden_row("lng_terminal", "spot_cost", 12),
    golden_row("allowance_pool", "delivery", 60),
    golden_row("allowance_pool", "ecost", 0.050000000000000003),
    golden_row("allowance_pool", "emax", 505),
    golden_row("allowance_pool", "emin", 5),
    golden_row("ammonia_storage", "ecost", 0.29999999999999999),
    golden_row("ammonia_storage", "emax", 303),
    golden_row("ammonia_storage", "emin", 3),
    golden_row("ammonia_storage", "input_efficiency", 0.70999999999999996),
    golden_row("ammonia_storage", "output_efficiency", 0.71999999999999997),
    golden_row("coal_demand", "fail_cost", 500),
    golden_row("coal_demand", "load", 3),
    golden_row("coal_generator_link", "fuel_active", 1),
    golden_row("coal_generator_link", "heat_rate", 9.5),
    golden_row("coal_generator_link", "max_sulfur", 0.0070000000000000001),
    golden_row("coal_generator_link", "min_heating_value", 20),
    golden_row("coal_route", "cost", 2),
    golden_row("coal_route", "efficiency", 0.97999999999999998),
    golden_row("coal_route", "fmax", 8),
    golden_row("coal_route", "fmin", 0.40000000000000002),
    golden_row("coal_stockpile", "ecost", 0.5),
    golden_row("coal_stockpile", "emax", 505),
    golden_row("coal_stockpile", "emin", 5),
    golden_row("coal_stockpile", "input_efficiency", 0.51000000000000001),
    golden_row("coal_stockpile", "output_efficiency", 0.52000000000000002),
    golden_row("coal_supply", "cost", 110),
    golden_row("coal_supply", "fmax", 40),
    golden_row("coal_supply", "fmin", 2),
    golden_row("coal_supply", "volume", 700),
    golden_row("firewood_demand", "fail_cost", 600),
    golden_row("firewood_demand", "load", 1.25),
    golden_row("firewood_generator_link", "fuel_active", 0),
    golden_row("firewood_generator_link", "heat_rate", 1.375),
    golden_row("firewood_supply", "cost", 60),
    golden_row("firewood_supply", "fmax", 15),
    golden_row("firewood_supply", "fmin", 1.5),
    golden_row("firewood_supply", "volume", 150),
    golden_row("kerosene_demand", "fail_cost", 1800),
    golden_row("kerosene_demand", "load", 0.625),
    golden_row("kerosene_supply", "cost", 850),
    golden_row("kerosene_supply", "fmax", 4),
    golden_row("kerosene_supply", "fmin", 0.5),
    golden_row("kerosene_supply", "volume", 40),
    golden_row("lpg_demand", "fail_cost", 2000),
    golden_row("lpg_demand", "load", 0.75),
    golden_row("lpg_supply", "cost", 900),
    golden_row("lpg_supply", "fmax", 3),
    golden_row("lpg_supply", "fmin", 0.25),
    golden_row("lpg_supply", "volume", 30),
    golden_row("thermal_demand", "fail_cost", 150),
    golden_row("thermal_demand", "load", 5.5),
    golden_row("diesel_demand", "fail_cost", 5000),
    golden_row("diesel_demand", "load", 2),
    golden_row("diesel_generator_link", "fuel_active", 0),
    golden_row("diesel_generator_link", "heat_rate", 0.27000000000000002),
    golden_row("diesel_route", "cost", 25),
    golden_row("diesel_route", "efficiency", 0.98999999999999999),
    golden_row("diesel_route", "fmax", 7),
    golden_row("diesel_route", "fmin", 0.5),
    golden_row("diesel_supply", "cost", 800),
    golden_row("diesel_supply", "fmax", 30),
    golden_row("diesel_supply", "fmin", 1),
    golden_row("diesel_supply", "volume", 500),
    golden_row("diesel_tank", "ecost", 0.59999999999999998),
    golden_row("diesel_tank", "emax", 606),
    golden_row("diesel_tank", "emin", 6),
    golden_row("diesel_tank", "input_efficiency", 0.60999999999999999),
    golden_row("diesel_tank", "output_efficiency", 0.62),
    golden_row("battery", "ecost", 0.40000000000000002),
    golden_row("battery", "emax", 404),
    golden_row("battery", "emin", 4),
    golden_row("battery", "input_efficiency", 0.93000000000000005),
    golden_row("battery", "output_efficiency", 0.93999999999999995),
    golden_row("carrier_converter", "efficiency", 0.65000000000000002),
    golden_row("carrier_converter", "ocost", 4),
    golden_row("carrier_process", "annual_fixed_cost", 44),
    golden_row("carrier_process", "capacity_factor", 0.55),
    golden_row("carrier_process", "capacity_to_activity", 31.5),
    golden_row("carrier_process", "capmin", 0.5),
    golden_row("carrier_process", "vcost", 8),
    golden_row("operating_map", "ratio_1", 3),
    golden_row("operating_map", "ratio_2", std::nullopt),
    golden_row("operating_map", "ratio_3", std::nullopt),
    golden_row("operating_map", "ratio_4", std::nullopt),
    golden_row("operating_map", "ratio_5", std::nullopt),
    golden_row("operating_map", "ratio_6", std::nullopt),
    golden_row("operating_map", "ratio_7", std::nullopt),
    golden_row("operating_map", "ratio_8", std::nullopt),
    golden_row("operating_map", "state_1", 25),
    golden_row("operating_map", "state_2", std::nullopt),
    golden_row("operating_map", "state_3", std::nullopt),
    golden_row("operating_map", "state_4", std::nullopt),
    golden_row("operating_map", "capacity_value", 3),
    golden_row("commodity_demand", "lmax", 13),
    golden_row("commodity_demand", "lmin", 3),
    golden_row("commodity_demand", "max_energy", 10),
    golden_row("commodity_demand", "min_energy", 2),
    golden_row("commodity_demand", "min_energy_cost", 70),
    golden_row("commodity_demand", "price", 7),
    golden_row("commodity_storage", "ecost", 0.6),
    golden_row("commodity_storage", "emax", 606),
    golden_row("commodity_storage", "emin", 6),
    golden_row("commodity_storage", "input_efficiency", 0.61),
    golden_row("commodity_storage", "output_efficiency", 0.62),
    golden_row("demand", "fcost", 501),
    golden_row("demand", "lmax", 51),
    golden_row("demand", "lossfactor", 0.021000000000000001),
    golden_row("emission_source", "rate", 0.40000000000000002),
    golden_row("emission_source", "upstream_rate", 0.050000000000000003),
    golden_row("emission_zone", "cap", 1000),
    golden_row("emission_zone", "cap_cost", 50),
    golden_row("emission_zone", "price", 25),
    golden_row("flow_right", "fcost", 3),
    golden_row("flow_right", "fmax", 20),
    golden_row("flow_right", "fmin", 1),
    golden_row("flow_right", "target", 10),
    golden_row("flow_right", "uvalue", 4),
    golden_row("flowgate", "max_flow", 302),
    golden_row("flowgate", "min_flow", -301),
    golden_row("fuel", "combustion_emission_factor", 0.20000000000000001),
    golden_row("fuel", "heat_content", 1.1000000000000001),
    golden_row("fuel", "max_offtake", 1000),
    golden_row("fuel", "max_offtake_cost", 7),
    golden_row("fuel", "max_offtake_day", 304),
    golden_row("fuel", "max_offtake_day_cost", 9),
    golden_row("fuel", "min_offtake", 10),
    golden_row("fuel", "min_offtake_cost", 3),
    golden_row("fuel", "price", 5.5),
    golden_row("fuel", "upstream_emission_factor", 0.01),
    golden_row("fuel_group", "max_offtake_day", 303),
    golden_row("fuel_group", "max_offtake_day_cost", 8),
    golden_row("fuel_oil_demand", "fail_cost", 5000),
    golden_row("fuel_oil_demand", "load", 2),
    golden_row("fuel_oil_generator_link", "fuel_active", 0),
    golden_row("fuel_oil_generator_link", "heat_rate", 0.27000000000000002),
    golden_row("fuel_oil_route", "cost", 25),
    golden_row("fuel_oil_route", "efficiency", 0.98999999999999999),
    golden_row("fuel_oil_route", "fmax", 7),
    golden_row("fuel_oil_route", "fmin", 0.5),
    golden_row("fuel_oil_supply", "cost", 800),
    golden_row("fuel_oil_supply", "fmax", 30),
    golden_row("fuel_oil_supply", "fmin", 1),
    golden_row("fuel_oil_supply", "volume", 500),
    golden_row("fuel_oil_tank", "ecost", 0.59999999999999998),
    golden_row("fuel_oil_tank", "emax", 606),
    golden_row("fuel_oil_tank", "emin", 6),
    golden_row("fuel_oil_tank", "input_efficiency", 0.60999999999999999),
    golden_row("fuel_oil_tank", "output_efficiency", 0.62),
    golden_row("gas_compressor", "fmax", 310),
    golden_row("gas_compressor", "max_ratio", 1.5),
    golden_row("gas_compressor", "power_max", 7),
    golden_row("gas_demand", "fail_cost", 3000),
    golden_row("gas_demand", "load", 50),
    golden_row("gas_node", "pmax", 60),
    golden_row("gas_node", "pmin", 30),
    golden_row("gas_node", "pressure_cost", -0.0001),
    golden_row("gas_pipe", "fmax", 300),
    golden_row("gas_supply", "cost", 300),
    golden_row("gas_supply", "fmax", 1000),
    golden_row("gas_supply", "fmin", 5),
    golden_row("gas_supply", "volume", 5000),
    golden_row("gas_turbine", "heat_rate", 0.20000000000000001),
    golden_row("generator", "emission_rate", 0.40999999999999998),
    golden_row("generator", "gcost", 21),
    golden_row("generator", "heat_rate", 9.0999999999999996),
    golden_row("generator", "initial_generation", 41),
    golden_row("generator", "lossfactor", 0.031),
    golden_row("generator", "pmax", 101),
    golden_row("generator", "pmin", 11),
    golden_row("hydrogen_demand", "lmax", 12),
    golden_row("hydrogen_demand", "lmin", 2),
    golden_row("hydrogen_demand", "max_energy", 9),
    golden_row("hydrogen_demand", "min_energy", 1),
    golden_row("hydrogen_demand", "min_energy_cost", 80),
    golden_row("hydrogen_demand", "price", 6),
    golden_row("hydrogen_storage", "ecost", 0.20000000000000001),
    golden_row("hydrogen_storage", "emax", 202),
    golden_row("hydrogen_storage", "emin", 2),
    golden_row("hydrogen_storage", "input_efficiency", 0.81000000000000005),
    golden_row("hydrogen_storage", "output_efficiency", 0.81999999999999995),
    golden_row("line", "conductor_rating_ab", 230),
    golden_row("line", "conductor_rating_ba", 231),
    golden_row("line", "equipment_rating_ab", 240),
    golden_row("line", "equipment_rating_ba", 241),
    golden_row("line", "lossfactor", 0.012),
    golden_row("line", "max_flow", 201),
    golden_row("line", "max_rating", 210),
    golden_row("line", "min_flow", -202),
    golden_row("line", "min_rating", -209),
    golden_row("line", "outage_max_rating", 180),
    golden_row("line", "outage_min_rating", -179),
    golden_row("line", "overload_max_rating", 220),
    golden_row("line", "overload_min_rating", -219),
    golden_row("line", "phase_shift_deg", 2.5),
    golden_row("line", "reactance", 0.11),
    golden_row("line", "resistance", 0.012999999999999999),
    golden_row("line", "security_limit_ab", 250),
    golden_row("line", "security_limit_ba", 251),
    golden_row("line", "tap_ratio", 1.01),
    golden_row("line", "tcost", 0.69999999999999996),
    golden_row("line", "tmax_ab", 201),
    golden_row("line", "tmax_ba", 202),
    golden_row("line", "units_out", 0),
    golden_row("line", "voltage", 220),
    golden_row("lng_terminal", "delivery", 500),
    golden_row("lng_terminal", "ecost", 0.59999999999999998),
    golden_row("lng_terminal", "emax", 1000),
    golden_row("lng_terminal", "emin", 10),
    golden_row("reservoir", "capacity", 9500),
    golden_row("reservoir", "ecost", 0.5),
    golden_row("reservoir", "emax", 9000),
    golden_row("reservoir", "emin", 100),
    golden_row("thermal_storage", "ecost", 0.10000000000000001),
    golden_row("thermal_storage", "emax", 101),
    golden_row("thermal_storage", "emin", 1),
    golden_row("thermal_storage", "input_efficiency", 0.91000000000000003),
    golden_row("thermal_storage", "output_efficiency", 0.92000000000000004),
    golden_row("turbine", "capacity", 200),
    golden_row("turbine", "efficiency", 0.94999999999999996),
    golden_row("turbine", "production_factor", 2.5),
    golden_row("user_constraint", "rhs", 123),
    golden_row("volume_right", "demand", 100),
    golden_row("volume_right", "emax", 500),
    golden_row("volume_right", "emin", 0),
    golden_row("volume_right", "fail_cost", 1000),
    golden_row("volume_right", "fmax", 30),
    golden_row("volume_right", "saving_rate", 0.5),
    golden_row("waterway", "capacity", 75),
    golden_row("waterway", "fcost", 0.40000000000000002),
    golden_row("waterway", "fmax", 50),
    golden_row("waterway", "fmin", 5),
    golden_row("waterway", "lossfactor", 0.10000000000000001),
});
// clang-format on

/// Electric + hydro + emissions + user constraint.
constexpr std::string_view kGoldenElectricHydroJson = R"({
 "name":"ampl_golden_electric_hydro",
 "bus_array":[{"uid":1,"name":"b1"},{"uid":2,"name":"b2"}],
 "generator_array":[
  {"uid":1,"name":"g1","bus":"b1","pmin":11,"pmax":101,"gcost":21,
   "lossfactor":0.031,"heat_rate":9.1,"emission_rate":0.41,
   "initial_generation":41,"fuel":"gas","capacity":101},
  {"uid":2,"name":"g_hydro","bus":"b2","pmax":300,"gcost":0,
   "capacity":300}],
 "demand_array":[{"uid":1,"name":"d1","bus":"b2","lmax":51,"fcost":501,
   "lossfactor":0.021,"capacity":51}],
 "line_array":[{"uid":1,"name":"l1","bus_a":"b1","bus_b":"b2",
   "tmax_ab":201,"tmax_ba":202,"reactance":0.11,"voltage":220,
   "tap_ratio":1.01,"phase_shift_deg":2.5,"lossfactor":0.012,
   "resistance":0.013,"tcost":0.7,"min_flow":-150,"max_rating":210,
   "min_rating":-209,"overload_max_rating":220,"overload_min_rating":-219,
   "outage_max_rating":180,"outage_min_rating":-179,"units_out":0,
   "conductor_rating_ab":230,"conductor_rating_ba":231,
   "equipment_rating_ab":240,"equipment_rating_ba":241,
   "security_limit_ab":250,"security_limit_ba":251,
   "ste_rating_ab":260,"ste_rating_ba":261,"lte_rating_ab":270,
   "lte_rating_ba":271,"loss_envelope":180}],
 "flowgate_array":[{"uid":1,"name":"fg1","lines":["l1"],"min_flow":-301,
   "max_flow":302}],
 "fuel_array":[{"uid":1,"name":"gas","price":5.5,"heat_content":1.1,
   "combustion_emission_factor":0.2,"upstream_emission_factor":0.01,
   "max_offtake":1000,"max_offtake_cost":7,"min_offtake":10,
   "min_offtake_cost":3,"max_offtake_day":304,"max_offtake_day_cost":9}],
 "fuel_group_array":[{"uid":1,"name":"fgr1","fuels":["gas"],
   "max_offtake_day":303,"max_offtake_day_cost":8}],
 "emission_array":[{"uid":1,"name":"co2"}],
 "emission_zone_array":[{"uid":1,"name":"ez1","emissions":[{"emission":1}],
   "cap":1000,"cap_cost":50,"price":25}],
 "emission_source_array":[{"uid":1,"name":"es1","generator":1,"zone":1,
   "emission":1,"rate":0.4,"upstream_rate":0.05}],
 "junction_array":[{"uid":1,"name":"j_up"},
   {"uid":2,"name":"j_down","drain":true}],
 "waterway_array":[{"uid":1,"name":"ww1","junction_a":1,"junction_b":2,
   "capacity":75,"lossfactor":0.1,"fmin":5,"fmax":50,"fcost":0.4}],
 "reservoir_array":[{"uid":1,"name":"rsv1","junction":1,"capacity":9500,
   "emin":100,"emax":9000,"ecost":0.5,"eini":5000}],
 "turbine_array":[{"uid":1,"name":"t1","waterway":1,"generator":2,
   "production_factor":2.5,"efficiency":0.95,"capacity":200}],
 "flow_right_array":[{"uid":1,"name":"fr1","junction_a":1,"fmin":1,
   "fmax":20,"target":10,"fcost":3,"uvalue":4}],
 "volume_right_array":[{"uid":1,"name":"vr1","reservoir":1,"emin":0,
   "emax":500,"eini":0,"demand":100,"fmax":30,"saving_rate":0.5,
   "fail_cost":1000}],
 "user_constraint_array":[{"uid":1,"name":"uc1",
   "expression":"generator(\"g1\").generation <= 150","rhs":123}]})";

/// Gas network + LNG terminal.
constexpr std::string_view kGoldenGasJson = R"({
 "name":"ampl_golden_gas","bus_array":[{"uid":1,"name":"B"}],
 "generator_array":[
  {"uid":1,"name":"G_T","bus":"B","pmax":600,"capacity":600,"gcost":0}],
 "demand_array":[{"uid":1,"name":"D","bus":"B","lmax":100}],
 "gas_node_array":[
  {"uid":1,"name":"S","pmin":30,"pmax":60,"pressure_cost":-0.0001},
  {"uid":2,"name":"T","pmin":40,"pmax":70,"pressure_cost":-0.0002}],
 "gas_supply_array":[{"uid":1,"name":"SUPPLY","gas_node":"S","fmin":5,
   "fmax":1000,"cost":300,"volume":5000}],
 "gas_demand_array":[{"uid":1,"name":"CITY","gas_node":"T","load":50,
   "fail_cost":3000}],
 "gas_pipe_array":[{"uid":1,"name":"S_T","gas_node_a":"S",
   "gas_node_b":"T","weymouth_mode":"none","fmax":300}],
 "gas_compressor_array":[{"uid":1,"name":"CS","gas_node_in":"S",
   "gas_node_out":"T","fmax":310,"max_ratio":1.5,"fuel_model":"none",
   "allow_bypass":true,"power_max":7}],
 "gas_turbine_array":[{"uid":1,"name":"G_T_gas","generator":"G_T",
   "gas_node":"T","heat_rate":0.2}],
 "lng_terminal_array":[{"uid":1,"name":"lng1","emin":10,"emax":1000,
   "ecost":0.6,"eini":100,"delivery":500,"delivery_cost":11,
   "spot_cargo_max":2,"spot_cargo_volume":100,"spot_cost":12}]})";

/// Multi-carrier storage / conversion + battery + allowance pool.
constexpr std::string_view kGoldenMultiCarrierJson = R"({
 "name":"ampl_golden_multi_carrier",
 "bus_array":[{"uid":1,"name":"b1"}],
 "generator_array":[{"uid":1,"name":"g1","bus":"b1","pmax":100,
   "gcost":10,"capacity":100,
   "fuel_schedule":[{"stage":1,"fuel_carrier":"coal"}]}],
 "demand_array":[{"uid":1,"name":"d1","bus":"b1","capacity":20}],
 "battery_array":[{"uid":1,"name":"bat1","bus":"b1","emin":4,"emax":404,
   "ecost":0.4,"eini":4,"input_efficiency":0.93,"output_efficiency":0.94,
   "capacity":404}],
 "thermal_node_array":[{"uid":31,"name":"th_node"}],
 "thermal_storage_array":[{"uid":1,"name":"tes","thermal_node":31,
   "input_efficiency":0.91,"output_efficiency":0.92,"emin":1,"emax":101,
   "ecost":0.1,"eini":1,"capacity":101}],
 "hydrogen_node_array":[{"uid":11,"name":"h2_node"}],
 "hydrogen_storage_array":[{"uid":1,"name":"h2s","hydrogen_node":11,
   "input_efficiency":0.81,"output_efficiency":0.82,"emin":2,"emax":202,
   "ecost":0.2,"eini":2,"capacity":202}],
 "hydrogen_demand_array":[{"uid":1,"name":"h2d","hydrogen_node":11,
   "lmax":12,"lmin":2,"price":6,"min_energy":1,"max_energy":9,
   "min_energy_cost":80}],
 "ammonia_node_array":[{"uid":22,"name":"nh3_node"}],
 "ammonia_storage_array":[{"uid":1,"name":"nh3s","ammonia_node":22,
   "input_efficiency":0.71,"output_efficiency":0.72,"emin":3,"emax":303,
   "ecost":0.3,"eini":3,"capacity":303}],
 "diesel_node_array":[{"uid":41,"name":"dn_a"},{"uid":42,"name":"dn_b"}],
 "diesel_tank_array":[{"uid":1,"name":"dtank","diesel_node":41,
   "input_efficiency":0.61,"output_efficiency":0.62,"emin":6,"emax":606,
   "ecost":0.6,"eini":6,"capacity":606}],
 "diesel_route_array":[{"uid":1,"name":"truck","diesel_node_a":41,
   "diesel_node_b":42,"fmin":0.5,"fmax":7,"cost":25,"efficiency":0.99}],
 "diesel_supply_array":[{"uid":1,"name":"ship","diesel_node":41,"fmin":1,
   "fmax":30,"cost":800,"volume":500}],
 "diesel_demand_array":[{"uid":1,"name":"dd","diesel_node":41,"load":2,
   "fail_cost":5000}],
 "diesel_generator_link_array":[{"uid":1,"name":"g1_diesel","generator":1,
   "diesel_node":42,"heat_rate":0.27}],
 "fuel_oil_node_array":[{"uid":91,"name":"fo_a"},{"uid":92,"name":"fo_b"}],
 "fuel_oil_tank_array":[{"uid":1,"name":"fotank","fuel_oil_node":91,
   "input_efficiency":0.61,"output_efficiency":0.62,"emin":6,"emax":606,
   "ecost":0.6,"eini":6,"capacity":606}],
 "fuel_oil_route_array":[{"uid":1,"name":"tanker","fuel_oil_node_a":91,
   "fuel_oil_node_b":92,"fmin":0.5,"fmax":7,"cost":25,"efficiency":0.99}],
 "fuel_oil_supply_array":[{"uid":1,"name":"cargo","fuel_oil_node":91,
   "fmin":1,"fmax":30,"cost":800,"volume":500}],
 "fuel_oil_demand_array":[{"uid":1,"name":"marine","fuel_oil_node":91,
   "load":2,"fail_cost":5000}],
 "fuel_oil_generator_link_array":[{"uid":1,"name":"g1_fuel_oil",
   "generator":1,"fuel_oil_node":92,"heat_rate":0.27}],
 "coal_grade_array":[{"uid":1,"name":"bit","heating_value":25,
   "sulfur":0.004}],
 "coal_node_array":[{"uid":51,"name":"cn_a","grade":1},
   {"uid":52,"name":"cn_b","grade":1}],
 "coal_stockpile_array":[{"uid":1,"name":"cyard","coal_node":51,
   "input_efficiency":0.51,"output_efficiency":0.52,"emin":5,"emax":505,
   "ecost":0.5,"eini":5,"capacity":505}],
 "coal_route_array":[{"uid":1,"name":"conveyor","coal_node_a":51,
   "coal_node_b":52,"fmin":0.4,"fmax":8,"cost":2,"efficiency":0.98}],
 "coal_supply_array":[{"uid":1,"name":"bulk","coal_node":51,"fmin":2,
   "fmax":40,"cost":110,"volume":700}],
 "coal_demand_array":[{"uid":1,"name":"cement","coal_node":51,"load":3,
   "fail_cost":500}],
 "coal_generator_link_array":[{"uid":1,"name":"g1_coal","generator":1,
   "coal_node":52,"heat_rate":9.5,"max_sulfur":0.007,
   "min_heating_value":20}],
 "firewood_node_array":[{"uid":61,"name":"fw_node"}],
 "firewood_supply_array":[{"uid":1,"name":"forest","firewood_node":61,
   "fmin":1.5,"fmax":15,"cost":60,"volume":150}],
 "firewood_demand_array":[{"uid":1,"name":"stoves","firewood_node":61,
   "load":1.25,"fail_cost":600}],
 "firewood_generator_link_array":[{"uid":1,"name":"g1_wood","generator":1,
   "firewood_node":61,"heat_rate":1.375}],
 "lpg_node_array":[{"uid":71,"name":"lpg_node"}],
 "lpg_supply_array":[{"uid":1,"name":"lpg_imp","lpg_node":71,"fmin":0.25,
   "fmax":3,"cost":900,"volume":30}],
 "lpg_demand_array":[{"uid":1,"name":"cooking","lpg_node":71,"load":0.75,
   "fail_cost":2000}],
 "kerosene_node_array":[{"uid":81,"name":"ker_node"}],
 "kerosene_supply_array":[{"uid":1,"name":"ker_imp","kerosene_node":81,
   "fmin":0.5,"fmax":4,"cost":850,"volume":40}],
 "kerosene_demand_array":[{"uid":1,"name":"heaters","kerosene_node":81,
   "load":0.625,"fail_cost":1800}],
 "thermal_demand_array":[{"uid":1,"name":"heat_res","thermal_node":31,
   "load":5.5,"fail_cost":150}],
 "carrier_converter_array":[{"uid":1,"name":"electrolyser",
   "from_carrier":"electric","to_carrier":"hydrogen","from_node":1,
   "to_node":11,"efficiency":0.65,"ocost":4,"capacity":50}],
 "commodity_node_array":[{"uid":41,"name":"c_node"}],
 "commodity_storage_array":[{"uid":1,"name":"cs","commodity_node":41,
   "input_efficiency":0.61,"output_efficiency":0.62,"emin":6,"emax":606,
   "ecost":0.6,"eini":6,"capacity":606}],
 "commodity_demand_array":[{"uid":1,"name":"cd","commodity_node":41,
   "lmax":13,"lmin":3,"price":7,"min_energy":2,"max_energy":10,
   "min_energy_cost":70}],
 "carrier_process_array":[{"uid":1,"name":"proc","vcost":8,
   "capacity_factor":0.55,"capacity_to_activity":31.5,
   "annual_fixed_cost":44,"capmin":0.5,"capacity":2,
   "outputs":[{"node":41}]}],
 "operating_map_array":[{"uid":1,"name":"proc_map","host":"proc",
   "axes":[{"name":"t","unit":"degC","value":25}],
   "values":[{"name":"cop","unit":"kW/kW"}],
   "points":[[20,2],[30,4]],
   "flows":[{"flow":"outputs[0]","value":"cop"}],
   "capacity_value":"cop"}],
 "emission_array":[{"uid":1,"name":"co2"}],
 "allowance_pool_array":[{"uid":1,"name":"pool","emission":1,"emin":5,
   "emax":505,"ecost":0.05,"eini":50,"delivery":60,"auction_price":13,
   "auction_cap":14}]})";

[[nodiscard]] Simulation golden_one_block_simulation()
{
  return {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
}

[[nodiscard]] std::string golden_format_value(const std::optional<double>& v)
{
  return v ? std::format("{:.17g}", *v) : std::string {"std::nullopt"};
}

}  // namespace

TEST_CASE(  // NOLINT
    "AMPL param registry — registered set equals the golden set")
{
  const PlanningOptionsLP options;
  const auto sim = golden_one_block_simulation();
  SimulationLP simulation_lp(sim, options);
  simulation_lp.set_need_ampl_variables(/*v=*/true);
  const auto system =
      gtopt::test_json::system_from_json(kGoldenMultiCarrierJson);
  const SystemLP system_lp(system, simulation_lp);

  std::vector<std::string> registered;
  for (const auto& [key, fn] : simulation_lp.ampl_params()) {
    CHECK(fn != nullptr);
    registered.push_back(std::format("{}.{}", key.class_name, key.attribute));
  }
  std::vector<std::string> golden;
  golden.reserve(kGolden.size());
  for (const auto& g : kGolden) {
    golden.push_back(std::format("{}.{}", g.class_name, g.attribute));
  }
  std::ranges::sort(registered);
  std::ranges::sort(golden);

  std::vector<std::string> missing;
  std::ranges::set_difference(golden, registered, std::back_inserter(missing));
  std::vector<std::string> extra;
  std::ranges::set_difference(registered, golden, std::back_inserter(extra));
  for (const auto& m : missing) {
    FAIL_CHECK("golden (class, attribute) not registered: " << m);
  }
  for (const auto& e : extra) {
    FAIL_CHECK("registered (class, attribute) missing from kGolden: " << e);
  }
  CHECK(std::ranges::adjacent_find(golden) == golden.end());
  CHECK(registered.size() == kGolden.size());
}

TEST_CASE(  // NOLINT
    "AMPL param registry — every registered resolver returns its golden "
    "value on a fixture element")
{
  const PlanningOptionsLP options;
  const auto sim = golden_one_block_simulation();
  const auto s1 = make_uid<Stage>(1);
  const auto b1 = make_uid<Block>(1);

  // One SimulationLP per fixture: the AMPL registries live there.
  std::vector<std::string> resolved;
  for (const auto json :
       {kGoldenElectricHydroJson, kGoldenGasJson, kGoldenMultiCarrierJson})
  {
    SimulationLP simulation_lp(sim, options);
    simulation_lp.set_need_ampl_variables(/*v=*/true);
    const auto system = gtopt::test_json::system_from_json(json);
    const SystemLP system_lp(system, simulation_lp);
    const auto& sc = system_lp.system_context();

    for (const auto& [key, fn] : simulation_lp.ampl_params()) {
      const auto name = std::format("{}.{}", key.class_name, key.attribute);
      if (std::ranges::contains(resolved, name)) {
        continue;
      }
      // Every fixture element of a registered class has uid 1; a class
      // absent from this fixture is resolved by another one.
      const auto iter = sc.find_ampl_iter(key.class_name);
      bool present = false;
      if (iter != nullptr) {
        iter(
            sc,
            &present,
            +[](void* state, Uid uid)
            {
              if (uid == Uid {1}) {
                *static_cast<bool*>(state) = true;
              }
            });
      }
      if (!present) {
        continue;
      }
      CAPTURE(name);
      const auto value = fn(sc, Uid {1}, make_uid<Scenario>(1), s1, b1);
      resolved.push_back(name);

      const GoldenParam* golden = nullptr;
      for (const auto& g : kGolden) {
        if (g.class_name == key.class_name && g.attribute == key.attribute) {
          golden = &g;
        }
      }
      if (golden == nullptr) {
        FAIL_CHECK("no golden row; dumped: golden_row(\""
                   << key.class_name << "\", \"" << key.attribute << "\", "
                   << golden_format_value(value) << "),");
        continue;
      }
      CHECK(golden->value.has_value() == value.has_value());
      if (golden->value && value) {
        CHECK(*value == doctest::Approx(*golden->value).epsilon(1e-12));
      }
    }
  }

  // Every golden (class, attribute) was resolved on some fixture.
  for (const auto& g : kGolden) {
    const auto name = std::format("{}.{}", g.class_name, g.attribute);
    CAPTURE(name);
    CHECK(std::ranges::contains(resolved, name));
  }
}
