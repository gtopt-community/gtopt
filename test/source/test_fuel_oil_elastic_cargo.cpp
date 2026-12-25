// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_fuel_oil_elastic_cargo.cpp
 * @brief     Fuel-oil carrier: the elastic demand curve and ship cargoes
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The carrier templates (`CarrierFailDemandLP`, `CarrierSupplyLP`) are
 * instantiated per carrier; the fuel-oil instantiations of the elastic
 * steps, the cargo unloading windows and the lost-cargo warning had no
 * test.  Every value is checked by hand (comments).
 */

#include <iterator>

#include <doctest/doctest.h>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/fuel_oil_demand_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/fuel_oil_supply_lp.hpp>
#include <gtopt/fuel_oil_tank_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace fo_elastic_cargo_test
{

/// One chronological stage of two blocks of @p hours each, one scenario.
[[nodiscard]] Simulation fo_cargo_sim(double hours)
{
  return {
      .block_array =
          {
              {.uid = Uid {1}, .duration = hours},
              {.uid = Uid {2}, .duration = hours},
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 2,
                  .chronological = true,
              },
          },
      .scenario_array =
          {
              {.uid = Uid {1}},
          },
  };
}

/// A 4 m³/h fuel-oil demand with a TIMES curve (P0 = 1000 $/m³, E = -1,
/// one 50 % down step at 1000/0.75 $/m³), supplied at @p cost $/m³.
[[nodiscard]] System fo_elastic_system(double cost)
{
  System sys;
  sys.name = "fuel_oil_elastic";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.fuel_oil_node_array = {
      {{.uid = Uid {1}, .name = "n"}},
  };
  sys.fuel_oil_supply_array = {
      {.uid = Uid {1}, .name = "s", .fuel_oil_node = Uid {1}, .cost = cost},
  };
  sys.fuel_oil_demand_array = {
      {
          .uid = Uid {1},
          .name = "d",
          .fuel_oil_node = Uid {1},
          .load = 4.0,
          .elastic =
              ElasticDemand {
                  .reference_price = 1000.0,
                  .elasticity = -1.0,
                  .steps = 1,
                  .max_down = 0.5,
              },
      },
  };
  return sys;
}

}  // namespace fo_elastic_cargo_test

TEST_CASE("Fuel oil: elastic demand serves or cuts its step")  // NOLINT
{
  using namespace fo_elastic_cargo_test;

  const auto simulation = fo_cargo_sim(1.0);
  PlanningOptions popts;
  popts.model_options.scale_objective = 1000.0;
  const PlanningOptionsLP options(popts);

  SUBCASE("supply below the step price: the whole load is served")
  {
    // Step price 1333.3 > 1200: no cut.  2 blocks · 1 h · 4 m³ · 1200.
    const auto sys = fo_elastic_system(1200.0);
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(sys, simulation_lp);
    auto&& li = system_lp.linear_interface();
    REQUIRE(li.resolve().value_or(-1) == 0);
    CHECK(li.get_obj_value() == doctest::Approx(2.0 * 4.0 * 1200.0));
    const auto& d = system_lp.elements<FuelOilDemandLP>().front();
    REQUIRE(d.elastic_steps().down.size() == 1);
    CHECK(d.elastic_steps().down[0].price == doctest::Approx(1000.0 / 0.75));
  }

  SUBCASE("supply above the step price: the step is cut")
  {
    // 1500 > 1333.3: 2 m³/h bought at 1500, 2 m³/h cut at the step price.
    const auto sys = fo_elastic_system(1500.0);
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(sys, simulation_lp);
    auto&& li = system_lp.linear_interface();
    REQUIRE(li.resolve().value_or(-1) == 0);
    CHECK(li.get_obj_value()
          == doctest::Approx(2.0 * ((2.0 * 1500.0) + (2.0 * 1000.0 / 0.75))));
  }
}

TEST_CASE(  // NOLINT
    "Fuel oil: ship cargoes into a tank, the late one is cut short")
{
  using namespace fo_elastic_cargo_test;

  // Two 12 h blocks (horizon 24 h).  One berth: "early" 2000 m³ at
  // 200 m³/h from hour 0 unloads over [0, 10] h; "late" 2000 m³ from
  // hour 20 unloads over [20, 30] h, of which only [20, 24] h = 800 m³
  // falls inside the horizon.  A 15 m³/h hard demand draws from the
  // tank (5000 m³, empty at the start).
  System sys;
  sys.name = "fuel_oil_ships";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.fuel_oil_node_array = {
      {{.uid = Uid {1}, .name = "port"}},
  };
  sys.fuel_oil_supply_array = {
      {
          .uid = Uid {1},
          .name = "ships",
          .fuel_oil_node = Uid {1},
          .cost = 40.0,
          .arrivals =
              {
                  {
                      .name = "early",
                      .cargo = 2000.0,
                      .arrival = 0.0,
                      .unloading_rate = 200.0,
                  },
                  {
                      .name = "late",
                      .cargo = 2000.0,
                      .arrival = 20.0,
                      .unloading_rate = 200.0,
                  },
              },
      },
  };
  sys.fuel_oil_tank_array = {
      {
          .uid = Uid {1},
          .name = "tank",
          .fuel_oil_node = SingleId {Uid {1}},
          .emin = 0.0,
          .emax = 5000.0,
          .eini = 0.0,
          .capacity = 5000.0,
      },
  };
  sys.fuel_oil_demand_array = {
      {.uid = Uid {1},
       .name = "boilers",
       .fuel_oil_node = Uid {1},
       .load = 15.0},
  };

  const gtopt::test::LogCapture logs;
  const auto simulation = fo_cargo_sim(12.0);
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  REQUIRE(li.resolve().value_or(-1) == 0);

  // Only what unloads inside the horizon is bought:
  // (2000 + 800) m³ · 40 $/m³ = 112 000.
  CHECK(li.get_obj_value() == doctest::Approx(112000.0).epsilon(1e-6));
  CHECK(logs.contains("cargo 'late' loses 1200 of 2000"));
  CHECK_FALSE(logs.contains("cargo 'early' loses"));

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto& supplies = system_lp.elements<FuelOilSupplyLP>();
  REQUIRE(supplies.size() == 1);
  const auto& cols = supplies.front().flow_cols_at(scenario, stage);
  REQUIRE(cols.size() == 2);
  // Block 1 [0, 12): 2000 m³ / 12 h; block 2 [12, 24): 800 m³ / 12 h.
  CHECK(sol[cols.begin()->second] == doctest::Approx(2000.0 / 12.0));
  CHECK(sol[std::next(cols.begin())->second] == doctest::Approx(800.0 / 12.0));
}
