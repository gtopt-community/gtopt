// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Tests for the generic-commodity elements (OSeMOSYS-style technologies):
//   * CarrierProcess: multi-input / multi-output flows, modes sharing one
//     capacity, capacity_to_activity × capacity_factor, expansion with
//     annual_fixed_cost and capmin, lifetime retirement of vintages;
//   * CommodityNode / CommodityDemand (fixed rate and annual min_energy);
//   * CommodityStorage feeding a process;
//   * PAMPL references (`carrier_process('X').capainst` / `.activity`);
//   * JSON round trip and validate_planning() reference checks.

#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/build_lifetime.hpp>
#include <gtopt/carrier_process_lp.hpp>
#include <gtopt/commodity_demand_lp.hpp>
#include <gtopt/commodity_storage_lp.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// Options + simulation (`planning_json`) and system (`system_json`),
/// each parsed by the JSON library.
Planning make_planning(std::string_view planning_json,
                       std::string_view system_json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(planning_json);
  planning.system = gtopt::test_json::system_from_json_strict(system_json);
  return planning;
}

/// A planning case with its LP built and solved.
struct SolvedCase
{
  Planning planning;
  PlanningOptionsLP options;
  SimulationLP simulation;
  SystemLP system;
  std::vector<double> sol;
  double obj {0.0};

  explicit SolvedCase(Planning pplanning)
      : planning(std::move(pplanning))
      , options(planning.options)
      , simulation(planning.simulation, options)
      , system(planning.system, simulation)
  {
    auto&& li = system.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    const auto view = li.get_col_sol();
    sol.assign(view.begin(), view.end());
    obj = li.get_obj_value();
  }

  [[nodiscard]] const CarrierProcessLP& process(std::string_view name) const
  {
    for (const auto& p : system.elements<CarrierProcessLP>()) {
      if (p.carrier_process().name == name) {
        return p;
      }
    }
    FAIL("no process " << name);
    return system.elements<CarrierProcessLP>().front();
  }

  /// Activity of @p name, mode @p mode, in stage @p stage_index.
  [[nodiscard]] std::vector<double> activity(std::string_view name,
                                             std::size_t stage_index = 0,
                                             int mode = 1) const
  {
    const auto& scenario = system.scene().scenarios()[0];
    const auto& stage = system.phase().stages()[stage_index];
    std::vector<double> out;
    for (const auto& [buid, col] :
         process(name).activity_cols_at(scenario, stage, mode))
    {
      out.push_back(sol[col]);
    }
    return out;
  }

  [[nodiscard]] double col_value(std::optional<ColIndex> col) const
  {
    REQUIRE(col.has_value());
    return sol[col.value_or(ColIndex {0})];
  }

  [[nodiscard]] double capainst(std::string_view name,
                                std::size_t stage_index) const
  {
    const auto& stage = system.phase().stages()[stage_index];
    return col_value(process(name).capacity_col_at(stage));
  }

  [[nodiscard]] double expmod(std::string_view name,
                              std::size_t stage_index) const
  {
    const auto& stage = system.phase().stages()[stage_index];
    return col_value(process(name).expmod_col_at(stage));
  }
};

/// One stage of one 1-hour block.
constexpr std::string_view one_block = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  }
})";

/// One stage of two 1-hour blocks.
constexpr std::string_view two_blocks = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]
  }
})";

/// One 8760-h stage.
constexpr std::string_view one_year = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 8760}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}],
    "annual_discount_rate": 0
  }
})";

/// Three one-year stages, undiscounted.
constexpr std::string_view three_years = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 8760}, {"uid": 2, "duration": 8760},
                    {"uid": 3, "duration": 8760}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1},
                    {"uid": 3, "first_block": 2, "count_block": 1}],
    "scenario_array": [{"uid": 1}],
    "annual_discount_rate": 0
  }
})";

/// True when an error of @p result contains @p text.
[[nodiscard]] bool cpl_has_error(const ValidationResult& result,
                                 std::string_view text)
{
  return std::ranges::any_of(
      result.errors, [&](const std::string& e) { return e.contains(text); });
}

/// True when a warning of @p result contains @p text.
[[nodiscard]] bool cpl_has_warning(const ValidationResult& result,
                                   std::string_view text)
{
  return std::ranges::any_of(
      result.warnings, [&](const std::string& e) { return e.contains(text); });
}

/// Build the LP of @p planning (no validation); the message of what it
/// throws, or "" when it builds.
[[nodiscard]] std::string cpl_build_error(const Planning& planning)
{
  const PlanningOptionsLP options(planning.options);
  SimulationLP simulation(planning.simulation, options);
  try {
    const SystemLP system(planning.system, simulation);
  } catch (const std::exception& err) {
    return err.what();
  }
  return {};
}

/// Three stages of 8784, 8760 and 8766 h (leap, plain, Julian year).
constexpr std::string_view cpl_unequal_years = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 8784}, {"uid": 2, "duration": 8760},
                    {"uid": 3, "duration": 8766}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1},
                    {"uid": 3, "first_block": 2, "count_block": 1}],
    "scenario_array": [{"uid": 1}],
    "annual_discount_rate": 0
  }
})";

/// Three one-year stages in two phases: {1} and {2, 3}.
constexpr std::string_view cpl_two_phases = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 8760}, {"uid": 2, "duration": 8760},
                    {"uid": 3, "duration": 8760}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1},
                    {"uid": 3, "first_block": 2, "count_block": 1}],
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 2}],
    "scenario_array": [{"uid": 1}],
    "annual_discount_rate": 0
  }
})";

/// A fuel import feeding a plant on the electric bus (10 MW load).
constexpr std::string_view cpl_plant = R"({
  "name": "plant",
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

}  // namespace

TEST_CASE("CarrierProcess: one input, two outputs (refinery)")  // NOLINT
{
  // OIL import (2 $/u) -> refinery (1 $/u activity): OIL 1 -> DSL 0.7 +
  // GSL 0.3.  Fixed DSL 7 and GSL 3 need 10 units of activity.
  constexpr std::string_view system = R"({
    "name": "refinery",
    "commodity_node_array": [
      {"uid": 1, "name": "OIL"}, {"uid": 2, "name": "DSL"},
      {"uid": 3, "name": "GSL"}
    ],
    "commodity_demand_array": [
      {"uid": 1, "name": "dsl", "commodity_node": "DSL", "lmin": 7, "lmax": 7},
      {"uid": 2, "name": "gsl", "commodity_node": "GSL", "lmin": 3, "lmax": 3}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "IMP", "vcost": 2, "outputs": [{"node": "OIL"}]},
      {"uid": 2, "name": "SRE", "vcost": 1,
       "inputs": [{"node": "OIL", "ratio": 1}],
       "outputs": [{"node": "DSL", "ratio": 0.7},
                   {"node_carrier": "commodity", "node": "GSL", "ratio": 0.3}]}
    ]
  })";
  const SolvedCase c(make_planning(one_block, system));
  CHECK(c.activity("SRE").at(0) == doctest::Approx(10.0));
  CHECK(c.activity("IMP").at(0) == doctest::Approx(10.0));
  CHECK(c.obj == doctest::Approx(30.0));
}

TEST_CASE("CarrierProcess: fuel to the electric bus")  // NOLINT
{
  // HCO import (1 $/u) -> plant (HCO 3.125 -> ELC 1, 0.5 $/u) -> 10 MW load.
  constexpr std::string_view system = R"({
    "name": "plant",
    "bus_array": [{"uid": 1, "name": "ELC"}],
    "demand_array": [{"uid": 1, "name": "load", "bus": "ELC",
                      "lmin": 10, "lmax": 10}],
    "commodity_node_array": [{"uid": 1, "name": "HCO"}],
    "carrier_process_array": [
      {"uid": 1, "name": "IMP", "vcost": 1, "outputs": [{"node": "HCO"}]},
      {"uid": 2, "name": "E01", "vcost": 0.5,
       "inputs": [{"node": "HCO", "ratio": 3.125}],
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]}
    ]
  })";
  const SolvedCase c(make_planning(one_block, system));
  CHECK(c.activity("E01").at(0) == doctest::Approx(10.0));
  CHECK(c.activity("IMP").at(0) == doctest::Approx(31.25));
  CHECK(c.obj == doctest::Approx(31.25 + 5.0));
}

TEST_CASE("CarrierProcess: capacity_to_activity and capacity_factor")  // NOLINT
{
  // 1 GW × 31.536 PJ/GW-yr × cf 0.5 = 15.768 PJ/yr; the rest of a fixed
  // 20 PJ/yr demand comes from a costlier unlimited backup.
  constexpr std::string_view system = R"({
    "name": "cta",
    "commodity_node_array": [{"uid": 1, "name": "RH"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "rh", "commodity_node": "RH", "lmin": 20, "lmax": 20}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "MAIN", "vcost": 1, "capacity": 1,
       "capacity_to_activity": 31.536, "capacity_factor": 0.5,
       "outputs": [{"node": "RH"}]},
      {"uid": 2, "name": "BACKUP", "vcost": 10, "outputs": [{"node": "RH"}]}
    ]
  })";
  const SolvedCase c(make_planning(one_block, system));
  CHECK(c.activity("MAIN").at(0) == doctest::Approx(15.768));
  CHECK(c.activity("BACKUP").at(0) == doctest::Approx(20.0 - 15.768));
}

TEST_CASE("CarrierProcess: two modes share one capacity")  // NOLINT
{
  // Mode 1 burns A, mode 2 burns B; both produce ELC.  The 10-unit
  // capacity bounds the SUM of the modes: 4 + 6 with A capped at 4.
  constexpr std::string_view system = R"({
    "name": "modes",
    "bus_array": [{"uid": 1, "name": "ELC"}],
    "demand_array": [{"uid": 1, "name": "load", "bus": "ELC",
                      "lmin": 12, "lmax": 12}],
    "commodity_node_array": [{"uid": 1, "name": "A"}, {"uid": 2, "name": "B"}],
    "carrier_process_array": [
      {"uid": 1, "name": "IMPA", "vcost": 1, "capacity": 4,
       "outputs": [{"node": "A"}]},
      {"uid": 2, "name": "IMPB", "vcost": 2, "outputs": [{"node": "B"}]},
      {"uid": 3, "name": "DUAL", "capacity": 10,
       "inputs": [{"node": "A", "mode": 1}, {"node": "B", "mode": 2}],
       "outputs": [{"node_carrier": "electric", "node": "ELC", "mode": 1},
                   {"node_carrier": "electric", "node": "ELC", "mode": 2}]},
      {"uid": 4, "name": "PEAK", "vcost": 50,
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]}
    ]
  })";
  const SolvedCase c(make_planning(one_block, system));
  CHECK(c.process("DUAL").num_modes() == 2U);
  CHECK(c.activity("DUAL", 0, 1).at(0) == doctest::Approx(4.0));
  CHECK(c.activity("DUAL", 0, 2).at(0) == doctest::Approx(6.0));
  CHECK(c.activity("PEAK").at(0) == doctest::Approx(2.0));
  CHECK(c.obj == doctest::Approx(4.0 + 12.0 + 100.0));
}

TEST_CASE("CarrierProcess: capacity dual is >= 0 like a generator's")  // NOLINT
{
  // As "two modes share one capacity": the binding 10-unit capacity
  // displaces PEAK (50) with mode 2 on B (2), so one more unit of
  // capacity is worth 48 — a positive dual, the sign of the Generator /
  // CarrierConverter capacity rows (`cap − Σ act ≥ 0`).
  constexpr std::string_view system = R"({
    "name": "modes",
    "bus_array": [{"uid": 1, "name": "ELC"}],
    "demand_array": [{"uid": 1, "name": "load", "bus": "ELC",
                      "lmin": 12, "lmax": 12}],
    "commodity_node_array": [{"uid": 1, "name": "A"}, {"uid": 2, "name": "B"}],
    "carrier_process_array": [
      {"uid": 1, "name": "IMPA", "vcost": 1, "capacity": 4,
       "outputs": [{"node": "A"}]},
      {"uid": 2, "name": "IMPB", "vcost": 2, "outputs": [{"node": "B"}]},
      {"uid": 3, "name": "DUAL", "capacity": 10,
       "inputs": [{"node": "A", "mode": 1}, {"node": "B", "mode": 2}],
       "outputs": [{"node_carrier": "electric", "node": "ELC", "mode": 1},
                   {"node_carrier": "electric", "node": "ELC", "mode": 2}]},
      {"uid": 4, "name": "PEAK", "vcost": 50,
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]}
    ]
  })";
  SolvedCase c(make_planning(one_block, system));
  const auto& scenario = c.system.scene().scenarios()[0];
  const auto& stage = c.system.phase().stages()[0];
  const auto& rows = c.process("DUAL").capacity_rows_at(scenario, stage);
  REQUIRE(rows.size() == 1);
  const auto duals = c.system.linear_interface().get_row_dual();
  for (const auto& [buid, row] : rows) {
    CHECK(duals[row] == doctest::Approx(48.0));
  }
}

TEST_CASE("CarrierProcess: expansion, fixed cost and capmin")  // NOLINT
{
  // One 8760-h stage: annuity 10 $/unit-yr, fixed O&M 5 $/unit-yr.
  constexpr std::string_view system = R"({
    "name": "expansion",
    "commodity_node_array": [{"uid": 1, "name": "RL"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "rl", "commodity_node": "RL", "lmin": 3, "lmax": 3}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "RL1", "expcap": 1, "expmod": 100,
       "annual_capcost": 10, "annual_fixed_cost": 5,
       "outputs": [{"node": "RL"}]}
    ]
  })";
  SUBCASE("builds what the demand needs")
  {
    const SolvedCase c(make_planning(one_year, system));
    CHECK(c.capainst("RL1", 0) == doctest::Approx(3.0));
    CHECK(c.obj == doctest::Approx(3.0 * (10.0 + 5.0)));
  }
  SUBCASE("capmin forces a larger build")
  {
    auto planning = make_planning(one_year, system);
    planning.system.carrier_process_array.front().capmin = 5.0;
    const SolvedCase c(std::move(planning));
    CHECK(c.capainst("RL1", 0) == doctest::Approx(5.0));
    CHECK(c.obj == doctest::Approx(5.0 * (10.0 + 5.0)));
  }
  SUBCASE("PAMPL: capainst and activity in a user constraint")
  {
    // A reserve-margin row: capainst >= 1.5 × activity -> 4.5 units.
    auto planning = make_planning(one_year, system);
    planning.system.user_constraint_array = {
        {
            .uid = Uid {1},
            .name = "rm",
            .expression = "carrier_process('RL1').capainst"
                          " - 1.5 * carrier_process('RL1').activity >= 0",
        },
    };
    const SolvedCase c(std::move(planning));
    CHECK(c.capainst("RL1", 0) == doctest::Approx(4.5));
  }
}

TEST_CASE("CarrierProcess: lifetime retires each vintage")  // NOLINT
{
  // Three one-year stages, demand 1 each year, life 2 years.  The annuity
  // is 1 $/yr in years 1-2 and 5 $/yr in year 3, so the optimum builds
  // one unit in year 1 (serves 1-2) and one in year 2 (serves 2-3) and
  // pays 1 + (1 + 1) + 1 = 4.  Without retirement, one build costs 3.
  constexpr std::string_view system = R"({
    "name": "vintages",
    "commodity_node_array": [{"uid": 1, "name": "TX"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "tx", "commodity_node": "TX", "lmin": 1, "lmax": 1}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "TXD", "expcap": 1, "expmod": 10,
       "annual_capcost": [1, 1, 5], "outputs": [{"node": "TX"}]}
    ]
  })";
  SUBCASE("with lifetime")
  {
    auto planning = make_planning(three_years, system);
    planning.system.carrier_process_array.front().lifetime = 2.0;
    const SolvedCase c(std::move(planning));
    CHECK(c.expmod("TXD", 0) == doctest::Approx(1.0));
    CHECK(c.expmod("TXD", 1) == doctest::Approx(1.0));
    CHECK(c.expmod("TXD", 2) == doctest::Approx(0.0));
    CHECK(c.capainst("TXD", 1) == doctest::Approx(2.0));
    CHECK(c.capainst("TXD", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(4.0));
  }
  SUBCASE("without lifetime the build never retires")
  {
    const SolvedCase c(make_planning(three_years, system));
    CHECK(c.expmod("TXD", 0) == doctest::Approx(1.0));
    CHECK(c.capainst("TXD", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(3.0));
  }
}

TEST_CASE(
    "CommodityDemand: annual min_energy met in the cheap block")  // NOLINT
{
  // TX-style accumulated demand: 10 energy units over two 1-h blocks; the
  // supply costs 1 in block 1 and 3 in block 2.
  constexpr std::string_view system = R"({
    "name": "annual",
    "commodity_node_array": [{"uid": 1, "name": "TX"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "tx", "commodity_node": "TX", "min_energy": 10}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "TXG", "vcost": [[1, 3]], "outputs": [{"node": "TX"}]}
    ]
  })";
  const SolvedCase c(make_planning(two_blocks, system));
  const auto act = c.activity("TXG");
  REQUIRE(act.size() == 2);
  CHECK(act[0] == doctest::Approx(10.0));
  CHECK(act[1] == doctest::Approx(0.0));
  CHECK(c.obj == doctest::Approx(10.0));
}

TEST_CASE("CommodityStorage: a stock drained by a process")  // NOLINT
{
  // DAM holds 15; the hydro process turns 1 DAM into 1 ELC (free), the
  // backup costs 20.  10 MW for two 1-h blocks: 15 from the dam, 5 backup.
  constexpr std::string_view system = R"({
    "name": "dam",
    "bus_array": [{"uid": 1, "name": "ELC"}],
    "demand_array": [{"uid": 1, "name": "load", "bus": "ELC",
                      "lmin": 10, "lmax": 10}],
    "commodity_node_array": [{"uid": 1, "name": "DAM"}],
    "commodity_storage_array": [
      {"uid": 1, "name": "DAM", "commodity_node": "DAM",
       "emax": 15, "eini": 15}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "E51", "inputs": [{"node": "DAM"}],
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]},
      {"uid": 2, "name": "BACKUP", "vcost": 20,
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]}
    ]
  })";
  const SolvedCase c(make_planning(two_blocks, system));
  const auto hydro = c.activity("E51");
  REQUIRE(hydro.size() == 2);
  CHECK(hydro[0] + hydro[1] == doctest::Approx(15.0));
  CHECK(c.obj == doctest::Approx(5.0 * 20.0));
}

TEST_CASE("CarrierProcess: JSON round trip")  // NOLINT
{
  constexpr std::string_view json = R"({
    "name": "proc",
    "commodity_node_array": [{"uid": 1, "name": "DAM", "type": "water"}],
    "commodity_storage_array": [{"uid": 1, "name": "DAM",
                                 "commodity_node": "DAM", "emax": 9}],
    "commodity_demand_array": [{"uid": 1, "name": "d",
                                "commodity_node": "DAM", "min_energy": 3}],
    "carrier_process_array": [{
      "uid": 1, "name": "E51", "type": "pumped_hydro",
      "inputs": [{"node_carrier": "commodity", "node": "DAM", "ratio": 1, "mode": 1},
                 {"node_carrier": "electric", "node": "ELC", "ratio": 1.3889,
                  "mode": 2}],
      "outputs": [{"node_carrier": "electric", "node": "ELC", "mode": 1},
                  {"node": "DAM", "mode": 2}],
      "capacity_to_activity": 31.536, "lifetime": 100,
      "annual_fixed_cost": 30, "capmin": 0.1, "capacity": 0.5
    }]
  })";
  const auto sys = gtopt::test_json::system_from_json_strict(json);
  REQUIRE(sys.carrier_process_array.size() == 1);
  const auto& p = sys.carrier_process_array.front();
  CHECK(p.name == "E51");
  REQUIRE(p.inputs.size() == 2);
  CHECK(p.inputs[1].node_carrier == Carrier::Electric);
  CHECK(p.inputs[1].ratio == doctest::Approx(1.3889));
  CHECK(p.inputs[1].mode_or_default() == 2);
  CHECK(p.outputs[1].node_carrier == Carrier::Commodity);
  CHECK(p.outputs[1].ratio == doctest::Approx(1.0));
  CHECK(p.capacity_to_activity.value_or(0.0) == doctest::Approx(31.536));
  CHECK(p.lifetime.value_or(0.0) == doctest::Approx(100.0));
  CHECK(sys.commodity_node_array.front().type.value_or("") == "water");
  CHECK(sys.commodity_storage_array.size() == 1);
  CHECK(sys.commodity_demand_array.size() == 1);

  const auto out = daw::json::to_json(sys);
  CHECK(out.find("carrier_process_array") != std::string::npos);
  CHECK(out.find("capacity_to_activity") != std::string::npos);
  CHECK(out.find("commodity_storage_array") != std::string::npos);

  System merged;
  merged.merge(System {sys});
  CHECK(merged.carrier_process_array.size() == 1);
  CHECK(merged.commodity_node_array.size() == 1);
  CHECK(merged.commodity_storage_array.size() == 1);
  CHECK(merged.commodity_demand_array.size() == 1);
}

TEST_CASE("CarrierProcess: validate_planning reference checks")  // NOLINT
{
  constexpr std::string_view system = R"({
    "name": "bad",
    "commodity_node_array": [{"uid": 1, "name": "OIL"}],
    "commodity_demand_array": [{"uid": 1, "name": "d",
                                "commodity_node": "NOPE"}],
    "carrier_process_array": [
      {"uid": 1, "name": "P", "lifetime": -1,
       "inputs": [{"node": "OIL", "ratio": 0}],
       "outputs": [{"node_carrier": "electric", "node": "ELC"}]}
    ]
  })";
  auto planning = make_planning(one_block, system);
  const auto result = validate_planning(planning);
  const auto has = [&](std::string_view text)
  {
    return std::ranges::any_of(
        result.errors, [&](const std::string& e) { return e.contains(text); });
  };
  CHECK(has("output node 'ELC' is not a electric node"));
  CHECK(has("input ratio 0"));
  CHECK(has("lifetime -1"));
  CHECK(has("commodity_node 'NOPE' not found"));
}

TEST_CASE("CarrierProcess: mode range, mode 8 and empty modes")  // NOLINT
{
  SUBCASE("a mode out of [1, 8] is a validation error and an LP error")
  {
    for (const int bad : {0, 9, -1}) {
      CAPTURE(bad);
      auto planning = make_planning(one_block, cpl_plant);
      planning.system.carrier_process_array[1].inputs.front().mode = bad;
      const auto result = validate_planning(planning);
      CHECK(cpl_has_error(result, std::format("input mode {}", bad)));
      CHECK(cpl_has_error(result, "out of range [1, 8]"));
      CHECK(cpl_build_error(planning).contains("out of range [1, 8]"));
    }
  }

  SUBCASE("mode 8 is the last activity column")
  {
    auto planning = make_planning(one_block, cpl_plant);
    auto& plant = planning.system.carrier_process_array[1];
    plant.inputs.front().mode = 8;
    plant.outputs.front().mode = 8;
    const auto result = validate_planning(planning);
    CHECK(result.errors.empty());
    CHECK(cpl_has_warning(result, "mode 7 has no flow"));
    const SolvedCase c(std::move(planning));
    CHECK(c.process("E01").num_modes() == 8U);
    CHECK(c.activity("E01", 0, 8).at(0) == doctest::Approx(10.0));
    CHECK(c.activity("E01", 0, 1).at(0) == doctest::Approx(0.0));
    CHECK(CarrierProcessLP::ModeActivityNames.back() == "activity_8");
  }

  SUBCASE("mode 1 with no flow: free capacity user, idle at a cost")
  {
    auto planning = make_planning(one_block, cpl_plant);
    auto& plant = planning.system.carrier_process_array[1];
    plant.inputs.front().mode = 2;
    plant.outputs.front().mode = 2;
    const auto result = validate_planning(planning);
    CHECK(result.errors.empty());
    CHECK(cpl_has_warning(result, "mode 1 has no flow"));
    const SolvedCase c(std::move(planning));
    CHECK(c.process("E01").num_modes() == 2U);
    CHECK(c.activity("E01", 0, 1).at(0) == doctest::Approx(0.0));
    CHECK(c.activity("E01", 0, 2).at(0) == doctest::Approx(10.0));
    CHECK(c.obj == doctest::Approx(20.0 + 5.0));
  }

  SUBCASE("activity_cols_at: out of range throws, an unused mode is empty")
  {
    const SolvedCase c(make_planning(one_block, cpl_plant));
    const auto& scenario = c.system.scene().scenarios()[0];
    const auto& stage = c.system.phase().stages()[0];
    const auto& e01 = c.process("E01");
    CHECK(e01.activity_cols_at(scenario, stage, 1).size() == 1);
    CHECK(e01.activity_cols_at(scenario, stage, 3).empty());
    CHECK_THROWS_AS((void)e01.activity_cols_at(scenario, stage, 0),
                    std::out_of_range);
    CHECK_THROWS_AS((void)e01.activity_cols_at(scenario, stage, 9),
                    std::out_of_range);
  }
}

TEST_CASE("CarrierProcess: invalid numbers are rejected")  // NOLINT
{
  auto planning = make_planning(one_block, cpl_plant);
  auto& plant = planning.system.carrier_process_array[1];

  SUBCASE("capacity_to_activity <= 0 or NaN")
  {
    for (const double cta : {0.0, -31.536, std::nan("")}) {
      CAPTURE(cta);
      plant.capacity_to_activity = cta;
      CHECK(cpl_has_error(validate_planning(planning), "capacity_to_activity"));
      CHECK(cpl_build_error(planning).contains("capacity_to_activity"));
    }
  }
  SUBCASE("capacity_factor outside [0, 1]")
  {
    plant.capacity_factor = 1.5;
    CHECK(cpl_has_error(validate_planning(planning),
                        "capacity_factor 1.5 must be in [0, 1]"));
    CHECK(cpl_build_error(planning).contains("capacity_factor"));
  }
  SUBCASE("capacity_factor 0 everywhere warns")
  {
    plant.capacity_factor = 0.0;
    const auto result = validate_planning(planning);
    CHECK(result.errors.empty());
    CHECK(cpl_has_warning(result, "can never run"));
  }
  SUBCASE("ratio +inf, vcost and annual_fixed_cost non-finite")
  {
    plant.inputs.front().ratio = std::numeric_limits<double>::infinity();
    plant.vcost = std::numeric_limits<double>::infinity();
    plant.annual_fixed_cost = std::nan("");
    const auto result = validate_planning(planning);
    CHECK(cpl_has_error(result, "input ratio inf"));
    CHECK(cpl_has_error(result, "vcost inf must be finite"));
    CHECK(cpl_has_error(result, "annual_fixed_cost nan must be finite"));
  }
  SUBCASE("capmin > capmax")
  {
    plant.capacity.reset();
    plant.expcap = 1.0;
    plant.expmod = 100.0;
    plant.capmin = 5.0;
    plant.capmax = 4.0;
    CHECK(cpl_has_error(validate_planning(planning),
                        "capmin 5 > capmax 4 in stage uid 1"));
    CHECK(cpl_build_error(planning).contains("capmin"));
  }
  SUBCASE("capmin on an unbounded fixed process is a no-op")
  {
    plant.capacity.reset();
    plant.capmin = 5.0;
    const auto result = validate_planning(planning);
    CHECK(result.errors.empty());
    CHECK(cpl_has_warning(result, "capmin is ignored"));
    const SolvedCase c(Planning {planning});
    CHECK(c.activity("E01").at(0) == doctest::Approx(10.0));
  }
  SUBCASE("capmin above a fixed capacity, relative tolerance")
  {
    plant.capacity = 1e6;
    plant.capmin = 1e6 * (1.0 + 1e-12);
    CHECK(cpl_build_error(planning).empty());
    plant.capmin = 1e6 * (1.0 + 1e-6);
    CHECK(cpl_build_error(planning).contains("capmin"));
  }
}

TEST_CASE("CarrierProcess: lifetime at the edges")  // NOLINT
{
  // As "lifetime retires each vintage": annuity 1, 1, 5 $/yr.
  constexpr std::string_view system = R"({
    "name": "vintages",
    "commodity_node_array": [{"uid": 1, "name": "TX"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "tx", "commodity_node": "TX", "lmin": 1, "lmax": 1}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "TXD", "expcap": 1, "expmod": 10,
       "annual_capcost": [1, 1, 5], "outputs": [{"node": "TX"}]}
    ]
  })";

  SUBCASE("a life that ends exactly at the horizon end retires nothing")
  {
    auto planning = make_planning(three_years, system);
    planning.system.carrier_process_array.front().lifetime = 3.0;
    const SolvedCase c(std::move(planning));
    CHECK(c.expmod("TXD", 0) == doctest::Approx(1.0));
    CHECK(c.capainst("TXD", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(3.0));
  }
  SUBCASE("a fractional life (1.5 years) retires at the next stage start")
  {
    auto planning = make_planning(three_years, system);
    planning.system.carrier_process_array.front().lifetime = 1.5;
    const SolvedCase c(std::move(planning));
    CHECK(c.expmod("TXD", 0) == doctest::Approx(1.0));
    CHECK(c.expmod("TXD", 1) == doctest::Approx(1.0));
    CHECK(c.capainst("TXD", 1) == doctest::Approx(2.0));
    CHECK(c.capainst("TXD", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(4.0));
  }
  SUBCASE("unequal stages (8784, 8760, 8766 h): life 2 retires at stage 3")
  {
    auto planning = make_planning(cpl_unequal_years, system);
    planning.system.carrier_process_array.front().lifetime = 2.0;
    const SolvedCase c(std::move(planning));
    CHECK(c.expmod("TXD", 0) == doctest::Approx(1.0));
    CHECK(c.expmod("TXD", 1) == doctest::Approx(1.0));
    CHECK(c.capainst("TXD", 1) == doctest::Approx(2.0));
    CHECK(c.capainst("TXD", 2) == doctest::Approx(1.0));
  }
  SUBCASE("lifetime 0 or NaN set in C++: validation and LP errors")
  {
    for (const double life : {0.0, -2.0, std::nan("")}) {
      CAPTURE(life);
      auto planning = make_planning(three_years, system);
      planning.system.carrier_process_array.front().lifetime = life;
      CHECK(cpl_has_error(validate_planning(planning), "lifetime"));
      CHECK(cpl_build_error(planning).contains("lifetime"));
    }
  }
  SUBCASE("lifetime +inf never retires")
  {
    auto planning = make_planning(three_years, system);
    planning.system.carrier_process_array.front().lifetime =
        std::numeric_limits<double>::infinity();
    // (The fixture has no bus: only the lifetime errors matter here.)
    CHECK_FALSE(cpl_has_error(validate_planning(planning), "lifetime"));
    const SolvedCase c(std::move(planning));
    CHECK(c.obj == doctest::Approx(3.0));
  }
  SUBCASE("lifetime with annual_derating is an error")
  {
    auto planning = make_planning(three_years, system);
    auto& p = planning.system.carrier_process_array.front();
    p.lifetime = 2.0;
    p.annual_derating = 0.01;
    CHECK(cpl_has_error(validate_planning(planning),
                        "lifetime and annual_derating"));
  }
  SUBCASE("a build and its retirement in different phases is an error")
  {
    auto planning = make_planning(cpl_two_phases, system);
    planning.system.carrier_process_array.front().lifetime = 1.0;
    CHECK(cpl_has_error(validate_planning(planning),
                        "retires the build of stage uid 1 (phase 1) in "
                        "stage uid 2 (phase 2)"));
  }
  SUBCASE("a build and its retirement inside phase 2 are fine")
  {
    auto planning = make_planning(cpl_two_phases, system);
    auto& p = planning.system.carrier_process_array.front();
    p.lifetime = 1.0;
    p.expmod = std::vector<Real> {0.0, 10.0, 10.0};
    CHECK_FALSE(cpl_has_error(validate_planning(planning), "same phase"));
  }
  SUBCASE("the age test: relative tolerance, 8760-h years")
  {
    // A summed timeinit a hair below 30 years still retires.
    const double life_h = 30.0 * hours_per_year;
    CHECK(lifetime_reached(life_h * (1.0 - 1e-12), 30.0));
    CHECK_FALSE(lifetime_reached(life_h * (1.0 - 1e-6), 30.0));
    CHECK(lifetime_retires_at(2.0 * 8784.0, 8784.0, 2.0));
    CHECK_FALSE(lifetime_retires_at(3.0 * 8760.0, 2.0 * 8760.0, 2.0));
    CHECK_FALSE(lifetime_reached(1e12, std::nan("")));
    CHECK_FALSE(lifetime_reached(1e12, 0.0));
    CHECK_FALSE(
        lifetime_reached(1e12, std::numeric_limits<double>::infinity()));
  }
}

TEST_CASE("CommodityDemand builds the same LP as HydrogenDemand")  // NOLINT
{
  // One template, two instances: the same demand on a hydrogen node and
  // on a commodity node, fed by the same process, gives the same flat LP
  // (sizes, bounds, costs and every coefficient).
  constexpr std::string_view h2 = R"({
    "name": "h2",
    "hydrogen_node_array": [{"uid": 1, "name": "N"}],
    "hydrogen_demand_array": [
      {"uid": 1, "name": "d", "hydrogen_node": "N", "lmin": 1, "lmax": 8,
       "price": 3, "min_energy": 4, "max_energy": 12,
       "min_energy_cost": 50}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "SRC", "vcost": [[1, 2]], "capacity": 9,
       "outputs": [{"node_carrier": "hydrogen", "node": "N"}]}
    ]
  })";
  constexpr std::string_view commodity = R"({
    "name": "commodity",
    "commodity_node_array": [{"uid": 1, "name": "N"}],
    "commodity_demand_array": [
      {"uid": 1, "name": "d", "commodity_node": "N", "lmin": 1, "lmax": 8,
       "price": 3, "min_energy": 4, "max_energy": 12,
       "min_energy_cost": 50}
    ],
    "carrier_process_array": [
      {"uid": 1, "name": "SRC", "vcost": [[1, 2]], "capacity": 9,
       "outputs": [{"node_carrier": "commodity", "node": "N"}]}
    ]
  })";
  const SolvedCase a(make_planning(two_blocks, h2));
  const SolvedCase b(make_planning(two_blocks, commodity));
  const auto& la = a.system.linear_interface();
  const auto& lb = b.system.linear_interface();
  REQUIRE(la.get_numrows() == lb.get_numrows());
  REQUIRE(la.get_numcols() == lb.get_numcols());
  CHECK(la.get_numcols() > 0);
  const auto same = [](auto x, auto y) { return std::ranges::equal(x, y); };
  CHECK(same(la.get_col_low_raw(), lb.get_col_low_raw()));
  CHECK(same(la.get_col_upp_raw(), lb.get_col_upp_raw()));
  CHECK(same(la.get_obj_coeff(), lb.get_obj_coeff()));
  CHECK(same(la.get_row_low_raw(), lb.get_row_low_raw()));
  CHECK(same(la.get_row_upp_raw(), lb.get_row_upp_raw()));
  for (Index r = 0; r < la.get_numrows(); ++r) {
    for (Index col = 0; col < la.get_numcols(); ++col) {
      CAPTURE(r);
      CAPTURE(col);
      CHECK(la.get_coeff_raw(RowIndex {r}, ColIndex {col})
            == lb.get_coeff_raw(RowIndex {r}, ColIndex {col}));
    }
  }
  CHECK(a.obj == doctest::Approx(b.obj));
}
