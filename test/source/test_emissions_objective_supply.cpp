// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_emissions_objective_supply.cpp
 * @brief     Under objective_mode = emissions a carrier purchase / supply
 *            cost is money and contributes 0 tCO2-eq
 * @date      Fri Dec 11 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Gas, diesel and coal emit where they are burnt (EmissionSource of the
 * burning unit), not where they are bought.  Before the fix the emissions
 * objective read GasSupply.cost, CarrierProcess.vcost and
 * CarrierConverter.ocost as tCO2-eq.  Each case is solved in both modes:
 * cost mode keeps the money, emissions mode drops it.
 */
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gas_node.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{

/// One 1-h block, single bus; @p mode is "cost" or "emissions".
std::string planning_json(std::string_view mode, std::string_view system)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1.0e4,
                      "scale_objective": 1.0, "objective_mode": "{}"}}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {}
}})",
      mode,
      system);
}

double solve_obj(const std::string& json)
{
  PlanningLP planning_lp(parse_planning_json(json));
  REQUIRE(planning_lp.resolve().has_value());
  return planning_lp.systems()
      .front()
      .front()
      .linear_interface()
      .get_obj_value();
}

/// Turbine G_T (0.2 km³/MWh) serving 100 MW from node T; supply at
/// 300 $/km³; @p node_extra goes into the node.
std::string gas_system(std::string_view node_extra)
{
  return std::format(R"({{
    "name": "gas_supply_cost",
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 100}}],
    "generator_array": [{{"uid": 1, "name": "G_T", "bus": "B", "pmax": 200,
                          "capacity": 200, "gcost": 0}}],
    "gas_node_array": [{{"uid": 1, "name": "T", "pmin": 30, "pmax": 70{}}}],
    "gas_supply_array": [{{"uid": 1, "name": "S", "gas_node": "T",
                          "fmax": 1000, "cost": 300}}],
    "gas_turbine_array": [{{"uid": 1, "name": "G_T_gas", "generator": "G_T",
                           "gas_node": "T", "heat_rate": 0.2}}]
  }})",
                     node_extra);
}

/// Fuel import (1 $/u) feeding a plant (0.5 $/u, 2 u/MWh) for 10 MW.
constexpr std::string_view process_system = R"({
    "name": "process_cost",
    "bus_array": [{"uid": 1, "name": "ELC"}],
    "demand_array": [{"uid": 1, "name": "load", "bus": "ELC",
                      "lmin": 10, "lmax": 10}],
    "commodity_node_array": [{"uid": 1, "name": "HCO"}],
    "carrier_process_array": [
      {"uid": 1, "name": "IMP", "vcost": 1, "outputs": [{"node": "HCO"}]},
      {"uid": 2, "name": "E01", "vcost": 0.5, "capacity": 20,
       "inputs": [{"node": "HCO", "ratio": 2}],
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]}
    ]
  })";

/// Electrolyser (ocost 5 $/MWh in) serving a fixed 20 MWh H2 offtake;
/// the grid unit (10 $/MWh, no emissions) serves 10 MW + the electrolyser.
constexpr std::string_view converter_system = R"({
    "name": "converter_cost",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmin": 10,
                      "lmax": 10}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "gcost": 10,
                         "capacity": 200}],
    "hydrogen_node_array": [{"uid": 11, "name": "h2"}],
    "carrier_converter_array": [{"uid": 1, "name": "ely",
      "from_carrier": "electric", "to_carrier": "hydrogen",
      "from_node": 1, "to_node": 11, "efficiency": 1, "capacity": 100,
      "ocost": 5}],
    "hydrogen_demand_array": [{"uid": 1, "name": "offtake",
      "hydrogen_node": 11, "lmin": 20, "lmax": 20}]
  })";

}  // namespace

TEST_CASE("Emissions objective: GasSupply cost is 0 tCO2-eq")  // NOLINT
{
  // 100 MWh × 0.2 km³/MWh = 20 km³ bought at 300 $/km³.
  CHECK(solve_obj(planning_json("cost",
                                gas_system(R"(, "combustion_co2_factor": 0)")))
        == doctest::Approx(6'000.0));
  CHECK(solve_obj(planning_json("emissions",
                                gas_system(R"(, "combustion_co2_factor": 0)")))
        == doctest::Approx(0.0).epsilon(1e-9));
  // The gas emits where it is burnt: 20 km³ × 2.113 tCO2/km³.
  CHECK(solve_obj(planning_json("emissions", gas_system("")))
        == doctest::Approx(20.0 * GasNode::default_combustion_co2_factor));
}

TEST_CASE("Emissions objective: CarrierProcess vcost is 0 tCO2-eq")  // NOLINT
{
  // Import 20 u × 1 $ + plant 10 u × 0.5 $ = 25 $ (diesel / coal
  // imports are such processes).
  CHECK(solve_obj(planning_json("cost", process_system))
        == doctest::Approx(25.0));
  CHECK(solve_obj(planning_json("emissions", process_system))
        == doctest::Approx(0.0).epsilon(1e-9));
}

TEST_CASE("Emissions objective: CarrierConverter ocost is 0 tCO2-eq")  // NOLINT
{
  // Grid 30 MWh × 10 $ + electrolyser input 20 MWh × 5 $ = 400 $.
  CHECK(solve_obj(planning_json("cost", converter_system))
        == doctest::Approx(400.0));
  CHECK(solve_obj(planning_json("emissions", converter_system))
        == doctest::Approx(0.0).epsilon(1e-9));
}
