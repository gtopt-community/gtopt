// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_fuel_oil_carrier.cpp
 * @brief     Fuel-oil carrier: LP of the chain, duals, carrier separation
 * @date      Mon Dec 15 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Refinery supply → tanker route → plant node (+ heated tank) →
 * generator link, with a non-power demand at the refinery.  Every value
 * is checked by hand (comments).  Cross-carrier references are rejected
 * at compile time (``SameCarrier``) and in ``validate_planning``; a
 * dual-fuel diesel / fuel-oil unit draws through ``fuel_schedule``, and
 * the link synthesizes its ``EmissionSource`` like diesel and coal.
 */

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <type_traits>

#include <doctest/doctest.h>
#include <gtopt/carrier.hpp>
#include <gtopt/diesel_generator_link_lp.hpp>
#include <gtopt/diesel_node.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/fuel_oil_demand_lp.hpp>
#include <gtopt/fuel_oil_generator_link_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/fuel_oil_route_lp.hpp>
#include <gtopt/fuel_oil_supply_lp.hpp>
#include <gtopt/fuel_oil_tank_lp.hpp>
#include <gtopt/gas_node.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

// ── Compile-time carrier separation ──────────────────────────────────
static_assert(SameCarrier<FuelOilRoute, FuelOilNode>);
static_assert(SameCarrier<FuelOilSupply, FuelOilNode>);
static_assert(SameCarrier<FuelOilDemand, FuelOilNode>);
static_assert(SameCarrier<FuelOilGeneratorLink, FuelOilNode>);
// Fuel oil and diesel are distinct carriers: heated tanks, dedicated
// tankers and fuel-specific burners never mix.
static_assert(!SameCarrier<FuelOilRoute, DieselNode>);
static_assert(!SameCarrier<FuelOilSupply, DieselNode>);
static_assert(!SameCarrier<FuelOilGeneratorLink, DieselNode>);
static_assert(!SameCarrier<DieselRoute, FuelOilNode>);
// A gas node carries no carrier tag: never a fuel-oil node.
static_assert(!SameCarrier<FuelOilSupply, GasNode>);
static_assert(!SameCarrier<FuelOilDemand, GasNode>);
static_assert(
    std::is_same_v<transport_law_t<Carrier::FuelOil>, SimpleTransport>);
static_assert(enum_from_name<Carrier>("fuel_oil").value_or(Carrier::Electric)
              == Carrier::FuelOil);

namespace
{

[[nodiscard]] Simulation fo_sim_4h()
{
  return {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 1.0},
              {.uid = Uid {3}, .duration = 1.0},
              {.uid = Uid {4}, .duration = 1.0},
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 4,
                  .chronological = true,
              },
          },
      .scenario_array =
          {
              {.uid = Uid {1}},
          },
  };
}

/// Two stages × two blocks × 1 h (dual-fuel and arrivals shapes).
[[nodiscard]] Simulation fo_sim_2stages()
{
  Simulation sim;
  for (std::size_t t = 0; t < 2; ++t) {
    for (std::size_t b = 0; b < 2; ++b) {
      sim.block_array.push_back({
          .uid = static_cast<Uid>((2 * t) + b + 1),
          .duration = 1.0,
      });
    }
    sim.stage_array.push_back({
        .uid = static_cast<Uid>(t + 1),
        .first_block = 2 * t,
        .count_block = 2,
        .chronological = true,
    });
  }
  sim.scenario_array = {{.uid = Uid {1}}};
  return sim;
}

/// 12 MW load; fuel-oil unit (VOM 4 $/MWh, 0.25 m³/MWh) at the plant,
/// backup at 900 $/MWh.  Fuel oil: refinery supply 600 $/m³ (≤ 4 m³/h),
/// tanker 15 $/m³ ≤ 2 m³/h to the plant, plant tank 3 m³ initial,
/// refinery non-power load 0.5 m³/h (shed at 4000 $/m³).
[[nodiscard]] System fo_system()
{
  System sys;
  sys.name = "fuel_oil_chain";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.demand_array = {
      {.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .capacity = 12.0},
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "g_fo",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 24.0,
          .gcost = 4.0,
          .capacity = 24.0,
      },
      {
          .uid = Uid {2},
          .name = "g_backup",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 24.0,
          .gcost = 900.0,
          .capacity = 24.0,
      },
  };
  sys.fuel_oil_node_array = {
      {{.uid = Uid {1}, .name = "refinery"}},
      {{.uid = Uid {2}, .name = "plant"}},
  };
  sys.fuel_oil_supply_array = {
      {
          .uid = Uid {1},
          .name = "refinery_out",
          .fuel_oil_node = Uid {1},
          .fmax = 4.0,
          .cost = 600.0,
      },
  };
  sys.fuel_oil_route_array = {
      {
          .uid = Uid {1},
          .name = "tanker",
          .fuel_oil_node_a = Uid {1},
          .fuel_oil_node_b = Uid {2},
          .fmax = 2.0,
          .cost = 15.0,
      },
  };
  sys.fuel_oil_tank_array = {
      {
          .uid = Uid {1},
          .name = "plant_tank",
          .fuel_oil_node = SingleId {Uid {2}},
          .emin = 0.0,
          .emax = 12.0,
          .eini = 3.0,
          .efin = 0.0,
          .capacity = 12.0,
      },
  };
  sys.fuel_oil_demand_array = {
      {
          .uid = Uid {1},
          .name = "industry",
          .fuel_oil_node = Uid {1},
          .load = 0.5,
          .fail_cost = 4000.0,
      },
  };
  sys.fuel_oil_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "g_fo_link",
          .generator = Uid {1},
          .fuel_oil_node = Uid {2},
          .heat_rate = 0.25,
      },
  };
  return sys;
}

[[nodiscard]] bool fo_has_error(const ValidationResult& r,
                                std::string_view a,
                                std::string_view b)
{
  return std::ranges::any_of(r.errors,
                             [a, b](const std::string& m)
                             { return m.contains(a) && m.contains(b); });
}

[[nodiscard]] Planning fo_planning()
{
  Planning p;
  p.simulation = fo_sim_4h();
  p.system = fo_system();
  return p;
}

}  // namespace

TEST_CASE("Fuel oil carrier chain: LP values and duals by hand")  // NOLINT
{
  const auto sys = fo_system();
  const auto simulation = fo_sim_4h();
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  popts.model_options.scale_objective = 1000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);

  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // Fuel oil at the plant: tanker 2 m³/h × 4 h + tank 3 m³ = 11 m³ →
  // 44 MWh of fuel-oil generation (0.25 m³/MWh); backup 48 − 44 = 4 MWh.
  // Cost: VOM 44·4 = 176, backup 4·900 = 3600, supply (2 + 0.5)
  // m³/h · 4 h · 600 = 6000, freight 8 · 15 = 120 → 9896.
  CHECK(li.get_obj_value() == doctest::Approx(9896.0).epsilon(1e-6));

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();

  double fo_mwh = 0.0;
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    if (gen.uid() == Uid {1}) {
      for (const auto& [buid, col] :
           gen.lookup_generation_cols(scenario, stage))
      {
        fo_mwh += sol[col];
      }
    }
  }
  CHECK(fo_mwh == doctest::Approx(44.0));

  const auto& routes = system_lp.elements<FuelOilRouteLP>();
  REQUIRE(routes.size() == 1);
  for (const auto& [buid, col] : routes.front().flow_cols_at(scenario, stage)) {
    CHECK(sol[col] == doctest::Approx(2.0));
  }

  const auto& supplies = system_lp.elements<FuelOilSupplyLP>();
  REQUIRE(supplies.size() == 1);
  double supplied = 0.0;
  for (const auto& [buid, col] : supplies.front().flow_cols_at(scenario, stage))
  {
    supplied += sol[col];
  }
  // 8 m³ to the plant + 2 m³ to the industry offtake.
  CHECK(supplied == doctest::Approx(10.0));

  // The refinery load is served (no shedding).
  const auto& demands = system_lp.elements<FuelOilDemandLP>();
  REQUIRE(demands.size() == 1);
  for (const auto& [buid, col] : demands.front().fail_cols_at(scenario, stage))
  {
    CHECK(sol[col] == doctest::Approx(0.0));
  }

  // The link's burn legs reproduce the drawn fuel oil: Σ 0.25 · P = 11 m³.
  const auto& links = system_lp.elements<FuelOilGeneratorLinkLP>();
  REQUIRE(links.size() == 1);
  double burned = 0.0;
  for (const auto& [buid, legs] : links.front().fuel_legs_at(scenario, stage)) {
    for (const auto& [col, coef] : legs) {
      burned += coef * sol[col];
    }
  }
  CHECK(burned == doctest::Approx(11.0));

  // Duals [$/m³]: the refinery is priced by the marginal supply (600);
  // at the plant one more m³ replaces 4 MWh of backup net of VOM,
  // 4 · (900 − 4) = 3584 (the tanker limit binds).
  for (const auto& node : system_lp.elements<FuelOilNodeLP>()) {
    const double expected = node.uid() == Uid {1} ? 600.0 : 3584.0;
    for (const auto& [buid, row] : node.balance_rows_at(scenario, stage)) {
      CHECK(std::abs(dual[row]) == doctest::Approx(expected).epsilon(1e-6));
    }
  }
}

TEST_CASE("Fuel oil carrier: hard demand without supply is infeasible")
// NOLINT
{
  auto sys = fo_system();
  sys.fuel_oil_supply_array.clear();
  sys.fuel_oil_tank_array.clear();
  sys.fuel_oil_demand_array.front().fail_cost = OptTRealFieldSched {};
  const auto simulation = fo_sim_4h();
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  CHECK_FALSE((result.has_value() && result.value() == 0));
}

TEST_CASE("Fuel oil carrier: JSON round trip of the six arrays")  // NOLINT
{
  constexpr std::string_view json = R"({
    "fuel_oil_node_array": [{"uid": 1, "name": "r"}, {"uid": 2, "name": "p"}],
    "fuel_oil_tank_array": [{"uid": 1, "name": "tk", "fuel_oil_node": "p",
                             "emax": 12, "eini": 3}],
    "fuel_oil_route_array": [{"uid": 1, "name": "r", "fuel_oil_node_a": "r",
                              "fuel_oil_node_b": 2, "fmax": 2, "cost": 15}],
    "fuel_oil_supply_array": [{"uid": 1, "name": "s", "fuel_oil_node": "r",
                               "fmax": 4, "cost": 600}],
    "fuel_oil_demand_array": [{"uid": 1, "name": "d", "fuel_oil_node": 1,
                               "load": 0.5, "fail_cost": 4000}],
    "fuel_oil_generator_link_array": [{"uid": 1, "name": "l",
                                       "generator": "g",
                                       "fuel_oil_node": "p",
                                       "heat_rate": 0.25}]
  })";
  const auto sys = daw::json::from_json<System>(json);
  REQUIRE(sys.fuel_oil_node_array.size() == 2);
  REQUIRE(sys.fuel_oil_tank_array.size() == 1);
  REQUIRE(sys.fuel_oil_route_array.size() == 1);
  REQUIRE(sys.fuel_oil_supply_array.size() == 1);
  REQUIRE(sys.fuel_oil_demand_array.size() == 1);
  REQUIRE(sys.fuel_oil_generator_link_array.size() == 1);
  CHECK(sys.fuel_oil_generator_link_array.front().heat_rate.value_or(0.0)
        == doctest::Approx(0.25));
  CHECK(std::get<Uid>(sys.fuel_oil_route_array.front().fuel_oil_node_b)
        == Uid {2});

  const auto out = daw::json::to_json(sys);
  const auto back = daw::json::from_json<System>(out);
  CHECK(back.fuel_oil_route_array.front().name == "r");
  CHECK(back.fuel_oil_supply_array.front().volume.has_value() == false);
}

TEST_CASE("Fuel oil carrier: validation rejects cross-carrier references")
// NOLINT
{
  SUBCASE("the reference case validates")
  {
    auto p = fo_planning();
    const auto r = validate_planning(p);
    CHECK_FALSE(fo_has_error(r, "FuelOil", ""));
  }

  SUBCASE("a gas-node uid is rejected, naming both networks")
  {
    auto p = fo_planning();
    p.system.gas_node_array = {
        {.uid = Uid {77}, .name = "quintero", .pmin = 30.0, .pmax = 60.0},
    };
    p.system.fuel_oil_supply_array.front().fuel_oil_node = Uid {77};
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "FuelOilSupply 'refinery_out'", "GasNode"));
    CHECK(fo_has_error(r, "carriers never mix", "FuelOilNode"));
  }

  SUBCASE("a diesel-node name on a route end is rejected")
  {
    auto p = fo_planning();
    p.system.diesel_node_array = {
        {{.uid = Uid {88}, .name = "diesel_terminal"}},
    };
    p.system.fuel_oil_route_array.front().fuel_oil_node_b =
        Name {"diesel_terminal"};
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "fuel_oil_node_b", "DieselNode"));
  }

  SUBCASE("a bus uid on a generator link is rejected")
  {
    auto p = fo_planning();
    p.system.fuel_oil_generator_link_array.front().fuel_oil_node = Uid {1000};
    p.system.bus_array.push_back({.uid = Uid {1000}, .name = "b1000"});
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "FuelOilGeneratorLink", "Bus"));
  }

  SUBCASE("a dangling reference names the FuelOilNode")
  {
    auto p = fo_planning();
    p.system.fuel_oil_demand_array.front().fuel_oil_node = Uid {999};
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "non-existent FuelOilNode", "999"));
  }

  SUBCASE("a link to a missing generator is rejected")
  {
    auto p = fo_planning();
    p.system.fuel_oil_generator_link_array.front().generator = Name {"nope"};
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "non-existent Generator", "nope"));
  }

  SUBCASE("a link to a missing fuel is rejected")
  {
    auto p = fo_planning();
    p.system.fuel_oil_generator_link_array.front().fuel = Name {"nope"};
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "non-existent Fuel", "nope"));
  }
}

TEST_CASE("Fuel oil carrier: fuel_schedule rules of a multi-fuel unit")
// NOLINT
{
  auto sys = fo_system();
  // A diesel link on the same unit: two links, no schedule → error.
  sys.diesel_node_array = {
      {{.uid = Uid {1}, .name = "diesel_tank"}},
  };
  sys.diesel_supply_array = {
      {
          .uid = Uid {1},
          .name = "truck",
          .diesel_node = Uid {1},
          .cost = 800.0,
      },
  };
  sys.diesel_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "g_fo_diesel",
          .generator = Uid {1},
          .diesel_node = Uid {1},
          .heat_rate = 0.25,
      },
  };

  SUBCASE("two links without a fuel_schedule is an error")
  {
    auto p = fo_planning();
    p.system = sys;
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "Generator 'g_fo'", "fuel_schedule"));
  }

  SUBCASE("a schedule declaring a carrier without a link is an error")
  {
    auto p = fo_planning();
    p.system.generator_array.front().fuel_schedule = {
        {.stage = Uid {1}, .fuel_carrier = "coal"},
    };
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "declares 'coal'", "no coal generator link"));
  }

  SUBCASE("an unknown carrier name is an error")
  {
    auto p = fo_planning();
    p.system.generator_array.front().fuel_schedule = {
        {.stage = Uid {1}, .fuel_carrier = "biodiesel"},
    };
    const auto r = validate_planning(p);
    CHECK(fo_has_error(r, "is not a carrier name", "biodiesel"));
  }

  SUBCASE("fuel_oil declared in the schedule validates")
  {
    auto p = fo_planning();
    p.system.generator_array.front().fuel_schedule = {
        {.stage = Uid {1}, .fuel_carrier = "fuel_oil"},
    };
    const auto r = validate_planning(p);
    CHECK_FALSE(fo_has_error(r, "g_fo", "fuel_schedule"));
  }
}

TEST_CASE("Dual diesel/fuel-oil unit: the declared fuel draws")  // NOLINT
{
  // Two stages × 2 blocks × 1 h.  u1 burns fuel oil (0.25 m³/MWh,
  // 700 $/m³) in stage 1 and diesel (0.25 m³/MWh, 800 $/m³) in stage 2
  // by its fuel_schedule.
  auto sys = fo_system();
  sys.demand_array.front().capacity = 30.0;
  sys.generator_array = {
      sys.generator_array.front(),
  };
  sys.generator_array.front().pmax = 30.0;
  sys.generator_array.front().capacity = 30.0;
  sys.generator_array.front().gcost = 0.0;
  sys.fuel_oil_supply_array.front().cost = 700.0;
  sys.fuel_oil_supply_array.front().fmax = 1000.0;
  // fuel available at the plant node the link draws from (no route cost
  // in the expectation)
  sys.fuel_oil_supply_array.front().fuel_oil_node = Uid {2};
  sys.fuel_oil_route_array.clear();
  sys.fuel_oil_tank_array.clear();
  sys.fuel_oil_demand_array.clear();
  sys.generator_array.front().fuel_schedule = {
      {.stage = Uid {1}, .fuel_carrier = "fuel_oil"},
      {.stage = Uid {2}, .fuel_carrier = "diesel"},
  };
  sys.diesel_node_array = {
      {{.uid = Uid {1}, .name = "diesel_depot"}},
  };
  sys.diesel_supply_array = {
      {
          .uid = Uid {1},
          .name = "truck",
          .diesel_node = Uid {1},
          .fmax = 1000.0,
          .cost = 800.0,
      },
  };
  sys.diesel_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "u_diesel",
          .generator = Uid {1},
          .diesel_node = Uid {1},
          .heat_rate = 0.25,
      },
  };

  Planning p;
  p.simulation = fo_sim_2stages();
  p.system = sys;
  const auto vr = validate_planning(p);
  CHECK(vr.errors.empty());

  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(p.simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // Stage 1: 30 MW · 0.25 m³ · 700 $ = 5250 $ per block → 10 500.
  // Stage 2: 30 · 0.25 m³ · 800 = 6000 $ per block → 12 000.
  CHECK(li.get_obj_value() == doctest::Approx(22500.0).epsilon(1e-6));

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stages = system_lp.phase().stages();
  const auto sol = li.get_col_sol();
  const auto& folink = system_lp.elements<FuelOilGeneratorLinkLP>().front();
  const auto& dlink = system_lp.elements<DieselGeneratorLinkLP>().front();
  for (std::size_t t = 0; t < 2; ++t) {
    const auto& stage = stages[t];
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      const double fo_on = t == 0 ? 1.0 : 0.0;
      CHECK(folink.param_fuel_active(stage.uid(), buid).value_or(-1.0)
            == doctest::Approx(fo_on));
      CHECK(dlink.param_fuel_active(stage.uid(), buid).value_or(-1.0)
            == doctest::Approx(1.0 - fo_on));
      double fo = 0.0;
      for (const auto& leg : folink.emission_legs_at(scenario, stage).at(buid))
      {
        fo += leg.coef * sol[leg.col];
      }
      double dsl = 0.0;
      for (const auto& leg : dlink.emission_legs_at(scenario, stage).at(buid)) {
        dsl += leg.coef * sol[leg.col];
      }
      CHECK(fo == doctest::Approx(t == 0 ? 7.5 : 0.0));
      CHECK(dsl == doctest::Approx(t == 0 ? 0.0 : 7.5));
    }
  }
}

TEST_CASE("Fuel oil link: emissions per draw into a priced zone")  // NOLINT
{
  auto sys = fo_system();
  sys.demand_array.front().capacity = 30.0;
  sys.generator_array = {
      sys.generator_array.front(),
  };
  sys.generator_array.front().pmax = 30.0;
  sys.generator_array.front().capacity = 30.0;
  sys.generator_array.front().gcost = 0.0;
  sys.fuel_oil_supply_array.front().fmax = 1000.0;
  // the link draws at node 2: supply there directly (no route in this test)
  sys.fuel_oil_supply_array.front().fuel_oil_node = Uid {2};
  sys.fuel_oil_route_array.clear();
  sys.fuel_oil_tank_array.clear();
  sys.fuel_oil_demand_array.clear();
  sys.emission_array = {
      {.uid = Uid {1}, .name = "co2"},
  };
  sys.emission_zone_array = {
      {
          .uid = Uid {1},
          .name = "z",
          .emissions = {{.emission = Name {"co2"}}},
          .price = 10.0,
      },
  };
  sys.fuel_array = {
      {
          .uid = Uid {1},
          .name = "fo6",
          .emission_factors = {{.emission = SingleId {Uid {1}},
                                .combustion = 0.8}},
      },
  };
  sys.fuel_oil_generator_link_array.front().fuel = SingleId {Name {"fo6"}};

  sys.expand_link_emission_sources();
  REQUIRE(sys.emission_source_array.size() == 1);
  CHECK(sys.emission_source_array.front().fuel_oil_generator_link.has_value());
  // Idempotent.
  sys.expand_link_emission_sources();
  CHECK(sys.emission_source_array.size() == 1);

  const auto simulation = fo_sim_4h();
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // 30 MW · 0.25 m³/MWh = 7.5 m³/h · 600 $/m³ = 4500 per block; CO₂
  // 7.5 · 0.8 = 6 t per block at 10 $/t = 60 → 4 · 4560 = 18 240.
  CHECK(li.get_obj_value() == doctest::Approx(18240.0).epsilon(1e-6));
}
