// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_fuel_logistics_rules.cpp
 * @brief     Master-wide rules applied to the diesel / coal carriers
 * @date      Mon Dec 14 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The fuel-logistics carriers follow the rules the rest of the model
 * already obeys:
 *
 * - `energy_equivalent_factor` of a DieselTank / CoalStockpile is filled
 *   at validation from the heat rates of the generator links
 *   (energy_equivalent_factor.hpp); an explicit value wins;
 * - under `objective_mode = emissions` a fuel purchase (supply cost,
 *   cargo price) and the freight of a route are money: 0 tCO2-eq;
 * - `is_built` of a supply / demand / route is false when its node is
 *   out of service (UserConstraint terms read an implicit 0).
 */
#include <format>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/diesel_demand_lp.hpp>
#include <gtopt/diesel_route_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{

/// One 1-h block, single bus; @p mode is "cost" or "emissions".
std::string fuel_rules_planning(std::string_view mode, std::string_view system)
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

double fuel_rules_obj(const std::string& json)
{
  PlanningLP planning_lp(parse_planning_json(json));
  REQUIRE(planning_lp.resolve().has_value());
  return planning_lp.systems()
      .front()
      .front()
      .linear_interface()
      .get_obj_value();
}

/// A 100 MW load served by a diesel unit (0.25 m³/MWh) at node "plant",
/// fed by a ship (800 $/m³) at "port" and a truck route (20 $/m³).
constexpr std::string_view fuel_rules_diesel_system = R"({
    "name": "diesel_rules",
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmin": 100,
                      "lmax": 100}],
    "generator_array": [{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}],
    "diesel_node_array": [{"uid": 1, "name": "port"},
                          {"uid": 2, "name": "plant"}],
    "diesel_supply_array": [{"uid": 1, "name": "ship", "diesel_node": "port",
                             "fmax": 1000, "cost": 800}],
    "diesel_route_array": [{"uid": 1, "name": "truck",
                            "diesel_node_a": "port", "diesel_node_b": "plant",
                            "fmax": 1000, "cost": 20}],
    "diesel_generator_link_array": [{"uid": 1, "name": "G_diesel",
                                     "generator": "G", "diesel_node": "plant",
                                     "heat_rate": 0.25}]
  })";

}  // namespace

TEST_CASE("fuel logistics - diesel purchase and freight in both objectives")
// NOLINT
{
  // 100 MW · 0.25 m³/MWh = 25 m³ at 820 $/m³ (ship + truck) = 20 500 $.
  const double cost =
      fuel_rules_obj(fuel_rules_planning("cost", fuel_rules_diesel_system));
  CHECK(cost == doctest::Approx(20500.0));

  // No EmissionSource: the purchase and the freight emit nothing.
  const double emissions = fuel_rules_obj(
      fuel_rules_planning("emissions", fuel_rules_diesel_system));
  CHECK(emissions == doctest::Approx(0.0));
}

TEST_CASE("fuel logistics - energy_equivalent_factor of tanks and piles")
// NOLINT
{
  System sys;
  sys.generator_array = {
      {.uid = Uid {1}, .name = "g1"},
      {.uid = Uid {2}, .name = "g2"},
  };
  sys.diesel_node_array.resize(1);
  sys.diesel_node_array[0].uid = Uid {1};
  sys.diesel_node_array[0].name = "plant";
  sys.diesel_tank_array.resize(2);
  sys.diesel_tank_array[0].uid = Uid {1};
  sys.diesel_tank_array[0].name = "tank";
  sys.diesel_tank_array[0].diesel_node = SingleId {Uid {1}};
  sys.diesel_tank_array[1].uid = Uid {2};
  sys.diesel_tank_array[1].name = "tank_explicit";
  sys.diesel_tank_array[1].diesel_node = SingleId {Uid {1}};
  sys.diesel_tank_array[1].energy_equivalent_factor = 7.0;

  SUBCASE("no diesel link: fallback 1 with a warning")
  {
    const auto summary = fill_energy_equivalent_factors(sys);
    CHECK(sys.diesel_tank_array[0].energy_equivalent_factor.value_or(-1.0)
          == doctest::Approx(1.0));
    CHECK(sys.diesel_tank_array[1].energy_equivalent_factor.value_or(-1.0)
          == doctest::Approx(7.0));
    CHECK(summary.fallback >= 1);
  }

  SUBCASE("mean of 1 / heat_rate over the diesel links")
  {
    sys.diesel_generator_link_array.resize(2);
    sys.diesel_generator_link_array[0].uid = Uid {1};
    sys.diesel_generator_link_array[0].name = "l1";
    sys.diesel_generator_link_array[0].generator = SingleId {Uid {1}};
    sys.diesel_generator_link_array[0].diesel_node = SingleId {Uid {1}};
    sys.diesel_generator_link_array[0].heat_rate = 0.25;
    sys.diesel_generator_link_array[1].uid = Uid {2};
    sys.diesel_generator_link_array[1].name = "l2";
    sys.diesel_generator_link_array[1].generator = SingleId {Uid {2}};
    sys.diesel_generator_link_array[1].diesel_node = SingleId {Uid {1}};
    sys.diesel_generator_link_array[1].heat_rate = 0.5;
    std::ignore = fill_energy_equivalent_factors(sys);
    // (1/0.25 + 1/0.5) / 2 = 3 MWh/m³.
    CHECK(sys.diesel_tank_array[0].energy_equivalent_factor.value_or(-1.0)
          == doctest::Approx(3.0));
    CHECK(sys.diesel_tank_array[1].energy_equivalent_factor.value_or(-1.0)
          == doctest::Approx(7.0));
  }

  SUBCASE("coal: heating value / heat rate of a graded node")
  {
    sys.coal_grade_array.resize(1);
    sys.coal_grade_array[0].uid = Uid {1};
    sys.coal_grade_array[0].name = "bit";
    sys.coal_grade_array[0].heating_value = 25.0;
    sys.coal_node_array.resize(1);
    sys.coal_node_array[0].uid = Uid {1};
    sys.coal_node_array[0].name = "yard";
    sys.coal_node_array[0].grade = SingleId {Uid {1}};
    sys.coal_stockpile_array.resize(1);
    sys.coal_stockpile_array[0].uid = Uid {1};
    sys.coal_stockpile_array[0].name = "pile";
    sys.coal_stockpile_array[0].coal_node = SingleId {Uid {1}};
    sys.coal_generator_link_array.resize(1);
    sys.coal_generator_link_array[0].uid = Uid {1};
    sys.coal_generator_link_array[0].name = "burn";
    sys.coal_generator_link_array[0].generator = SingleId {Uid {1}};
    sys.coal_generator_link_array[0].coal_node = SingleId {Uid {1}};
    sys.coal_generator_link_array[0].heat_rate = 10.0;
    std::ignore = fill_energy_equivalent_factors(sys);
    // 25 GJ/t / 10 GJ/MWh = 2.5 MWh/t.
    CHECK(sys.coal_stockpile_array[0].energy_equivalent_factor.value_or(-1.0)
          == doctest::Approx(2.5));
  }
}

TEST_CASE("fuel logistics - inactive node: supply, route, demand not built")
// NOLINT
{
  // The plant node is out of service: the truck and a plant-side demand
  // are not built; the unit cannot run, so the load is shed.
  const std::string system = R"({
    "name": "diesel_inactive",
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmin": 0,
                      "lmax": 10}],
    "generator_array": [{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}],
    "diesel_node_array": [{"uid": 1, "name": "port"},
                          {"uid": 2, "name": "plant", "active": 0}],
    "diesel_supply_array": [{"uid": 1, "name": "ship", "diesel_node": "port",
                             "fmax": 1000, "cost": 800}],
    "diesel_route_array": [{"uid": 1, "name": "truck",
                            "diesel_node_a": "port", "diesel_node_b": "plant",
                            "fmax": 1000, "cost": 20}],
    "diesel_demand_array": [{"uid": 1, "name": "town", "diesel_node": "plant",
                             "load": 1, "fail_cost": 5000}]
  })";
  PlanningLP planning_lp(
      parse_planning_json(fuel_rules_planning("cost", system)));
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys_lp = planning_lp.systems().front().front();
  const auto& sc = sys_lp.system_context();
  const auto& stage = sys_lp.phase().stages().front();
  CHECK(sc.element<DieselSupplyLP>(DieselSupplyLPSId {Uid {1}})
            .is_built(sc, stage));
  CHECK_FALSE(sc.element<DieselRouteLP>(DieselRouteLPSId {Uid {1}})
                  .is_built(sc, stage));
  CHECK_FALSE(sc.element<DieselDemandLP>(DieselDemandLPSId {Uid {1}})
                  .is_built(sc, stage));
}

namespace
{

/// @p system with every "diesel" replaced by "fuel_oil" (the FuelOil
/// family has the same fields; names "plant" / "port" are kept).
std::string fuel_rules_as_fuel_oil(std::string_view system)
{
  std::string s {system};
  for (auto pos = s.find("diesel"); pos != std::string::npos;
       pos = s.find("diesel", pos + 8))
  {
    s.replace(pos, 6, "fuel_oil");
  }
  return s;
}

}  // namespace

TEST_CASE("fuel logistics - fuel oil purchase and freight")  // NOLINT
{
  const auto system = fuel_rules_as_fuel_oil(fuel_rules_diesel_system);
  CHECK(fuel_rules_obj(fuel_rules_planning("cost", system))
        == doctest::Approx(20500.0));
  CHECK(fuel_rules_obj(fuel_rules_planning("emissions", system))
        == doctest::Approx(0.0));
}

TEST_CASE("fuel logistics - energy_equivalent_factor of fuel oil tanks")
// NOLINT
{
  System sys;
  sys.generator_array = {{.uid = Uid {1}, .name = "g1"}};
  sys.fuel_oil_node_array.resize(1);
  sys.fuel_oil_node_array[0].uid = Uid {1};
  sys.fuel_oil_node_array[0].name = "plant";
  sys.fuel_oil_tank_array.resize(1);
  sys.fuel_oil_tank_array[0].uid = Uid {1};
  sys.fuel_oil_tank_array[0].name = "tank";
  sys.fuel_oil_tank_array[0].fuel_oil_node = SingleId {Uid {1}};
  sys.fuel_oil_generator_link_array.resize(1);
  sys.fuel_oil_generator_link_array[0].uid = Uid {1};
  sys.fuel_oil_generator_link_array[0].name = "l1";
  sys.fuel_oil_generator_link_array[0].generator = SingleId {Uid {1}};
  sys.fuel_oil_generator_link_array[0].fuel_oil_node = SingleId {Uid {1}};
  sys.fuel_oil_generator_link_array[0].heat_rate = 0.25;
  std::ignore = fill_energy_equivalent_factors(sys);
  CHECK(sys.fuel_oil_tank_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(4.0));
}

TEST_CASE("fuel logistics - inactive plant node with a linked unit")  // NOLINT
{
  // The fixture above has no generator link; with one, the unit on an
  // out-of-service node has no fuel: it is pinned and the 10 MW load is
  // shed (1e5).  Before the fix it ran on free fuel (objective 0).
  for (const bool fuel_oil : {false, true}) {
    CAPTURE(fuel_oil);
    std::string system = R"({
    "name": "diesel_inactive_link",
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmin": 0,
                      "lmax": 10}],
    "generator_array": [{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}],
    "diesel_node_array": [{"uid": 1, "name": "port"},
                          {"uid": 2, "name": "plant", "active": 0}],
    "diesel_supply_array": [{"uid": 1, "name": "ship", "diesel_node": "port",
                             "fmax": 1000, "cost": 800}],
    "diesel_route_array": [{"uid": 1, "name": "truck",
                            "diesel_node_a": "port", "diesel_node_b": "plant",
                            "fmax": 1000, "cost": 20}],
    "diesel_generator_link_array": [{"uid": 1, "name": "G_diesel",
                                     "generator": "G", "diesel_node": "plant",
                                     "heat_rate": 0.25}]
  })";
    if (fuel_oil) {
      system = fuel_rules_as_fuel_oil(system);
    }
    CHECK(fuel_rules_obj(fuel_rules_planning("cost", system))
          == doctest::Approx(1.0e5));
  }
}
