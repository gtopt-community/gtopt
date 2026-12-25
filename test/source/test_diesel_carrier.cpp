// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_diesel_carrier.cpp
 * @brief     Diesel carrier: LP of the chain, duals, carrier separation
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Supply → terminal node → truck route → plant node (+ tank) →
 * generator link, with a non-power demand at the terminal.  Every value
 * is checked by hand (comments).  Cross-carrier references are rejected
 * at compile time (``SameCarrier``) and in ``validate_planning``.
 */

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <type_traits>

#include <doctest/doctest.h>
#include <gtopt/ammonia_node.hpp>
#include <gtopt/carrier.hpp>
#include <gtopt/diesel_demand_lp.hpp>
#include <gtopt/diesel_generator_link_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_route_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/diesel_tank_lp.hpp>
#include <gtopt/gas_node.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/hydrogen_node.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

// ── Compile-time carrier separation ──────────────────────────────────
static_assert(SameCarrier<DieselRoute, DieselNode>);
static_assert(SameCarrier<DieselSupply, DieselNode>);
static_assert(SameCarrier<DieselDemand, DieselNode>);
static_assert(SameCarrier<DieselGeneratorLink, DieselNode>);
static_assert(!SameCarrier<DieselRoute, HydrogenNode>);
static_assert(!SameCarrier<DieselSupply, AmmoniaNode>);
// A gas node carries no carrier tag: never a diesel node.
static_assert(!SameCarrier<DieselSupply, GasNode>);
static_assert(!SameCarrier<DieselDemand, GasNode>);
static_assert(
    std::is_same_v<transport_law_t<Carrier::Diesel>, SimpleTransport>);
static_assert(enum_from_name<Carrier>("diesel").value_or(Carrier::Electric)
              == Carrier::Diesel);

namespace
{

[[nodiscard]] Simulation dsl_sim_4h()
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

/// 10 MW load; diesel unit (VOM 5 $/MWh, 0.25 m³/MWh) at the plant,
/// backup at 1000 $/MWh.  Diesel: supply 800 $/m³ (≤ 3 m³/h) at the
/// terminal, truck 20 $/m³ ≤ 1.5 m³/h to the plant, plant tank 2 m³
/// initial, terminal non-power load 0.5 m³/h (shed at 5000 $/m³).
[[nodiscard]] System dsl_system()
{
  System sys;
  sys.name = "diesel_chain";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.demand_array = {
      {.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .capacity = 10.0},
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "g_diesel",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 20.0,
          .gcost = 5.0,
          .capacity = 20.0,
      },
      {
          .uid = Uid {2},
          .name = "g_backup",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 20.0,
          .gcost = 1000.0,
          .capacity = 20.0,
      },
  };
  sys.diesel_node_array = {
      {{.uid = Uid {1}, .name = "terminal"}},
      {{.uid = Uid {2}, .name = "plant"}},
  };
  sys.diesel_supply_array = {
      {
          .uid = Uid {1},
          .name = "ship",
          .diesel_node = Uid {1},
          .fmax = 3.0,
          .cost = 800.0,
      },
  };
  sys.diesel_route_array = {
      {
          .uid = Uid {1},
          .name = "truck",
          .diesel_node_a = Uid {1},
          .diesel_node_b = Uid {2},
          .fmax = 1.5,
          .cost = 20.0,
      },
  };
  sys.diesel_tank_array = {
      {
          .uid = Uid {1},
          .name = "plant_tank",
          .diesel_node = SingleId {Uid {2}},
          .emin = 0.0,
          .emax = 10.0,
          .eini = 2.0,
          .efin = 0.0,
          .capacity = 10.0,
      },
  };
  sys.diesel_demand_array = {
      {
          .uid = Uid {1},
          .name = "transport",
          .diesel_node = Uid {1},
          .load = 0.5,
          .fail_cost = 5000.0,
      },
  };
  sys.diesel_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "g_diesel_link",
          .generator = Uid {1},
          .diesel_node = Uid {2},
          .heat_rate = 0.25,
      },
  };
  return sys;
}

[[nodiscard]] bool dsl_has_error(const ValidationResult& r,
                                 std::string_view a,
                                 std::string_view b)
{
  return std::ranges::any_of(r.errors,
                             [a, b](const std::string& m)
                             { return m.contains(a) && m.contains(b); });
}

[[nodiscard]] Planning dsl_planning()
{
  Planning p;
  p.simulation = dsl_sim_4h();
  p.system = dsl_system();
  return p;
}

}  // namespace

TEST_CASE("Diesel carrier chain: LP values and duals by hand")  // NOLINT
{
  const auto sys = dsl_system();
  const auto simulation = dsl_sim_4h();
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

  // Diesel at the plant: truck 1.5 m³/h × 4 h + tank 2 m³ = 8 m³ →
  // 32 MWh of diesel generation (0.25 m³/MWh); backup 40 − 32 = 8 MWh.
  // Cost: VOM 32·5 = 160, backup 8·1000 = 8000, supply (1.5 + 0.5)
  // m³/h · 4 h · 800 = 6400, freight 6 · 20 = 120 → 14 680.
  CHECK(li.get_obj_value() == doctest::Approx(14680.0).epsilon(1e-6));

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();

  double diesel_mwh = 0.0;
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    if (gen.uid() == Uid {1}) {
      for (const auto& [buid, col] :
           gen.lookup_generation_cols(scenario, stage))
      {
        diesel_mwh += sol[col];
      }
    }
  }
  CHECK(diesel_mwh == doctest::Approx(32.0));

  const auto& routes = system_lp.elements<DieselRouteLP>();
  REQUIRE(routes.size() == 1);
  for (const auto& [buid, col] : routes.front().flow_cols_at(scenario, stage)) {
    CHECK(sol[col] == doctest::Approx(1.5));
  }

  const auto& supplies = system_lp.elements<DieselSupplyLP>();
  REQUIRE(supplies.size() == 1);
  double supplied = 0.0;
  for (const auto& [buid, col] : supplies.front().flow_cols_at(scenario, stage))
  {
    supplied += sol[col];
  }
  CHECK(supplied == doctest::Approx(8.0));

  // The terminal load is served (no shedding).
  const auto& demands = system_lp.elements<DieselDemandLP>();
  REQUIRE(demands.size() == 1);
  for (const auto& [buid, col] : demands.front().fail_cols_at(scenario, stage))
  {
    CHECK(sol[col] == doctest::Approx(0.0));
  }

  // The link's burn legs reproduce the drawn diesel: Σ 0.25 · P = 8 m³.
  const auto& links = system_lp.elements<DieselGeneratorLinkLP>();
  REQUIRE(links.size() == 1);
  double burned = 0.0;
  for (const auto& [buid, legs] : links.front().fuel_legs_at(scenario, stage)) {
    for (const auto& [col, coef] : legs) {
      burned += coef * sol[col];
    }
  }
  CHECK(burned == doctest::Approx(8.0));

  // Duals [$/m³]: the terminal is priced by the marginal supply (800);
  // at the plant one more m³ replaces 4 MWh of backup net of VOM,
  // 4 · (1000 − 5) = 3980 (the truck limit binds).
  for (const auto& node : system_lp.elements<DieselNodeLP>()) {
    const double expected = node.uid() == Uid {1} ? 800.0 : 3980.0;
    for (const auto& [buid, row] : node.balance_rows_at(scenario, stage)) {
      CHECK(std::abs(dual[row]) == doctest::Approx(expected).epsilon(1e-6));
    }
  }
}

TEST_CASE("Diesel carrier: hard demand without supply is infeasible")  // NOLINT
{
  auto sys = dsl_system();
  sys.diesel_supply_array.clear();
  sys.diesel_tank_array.clear();
  sys.diesel_demand_array.front().fail_cost = OptTRealFieldSched {};
  const auto simulation = dsl_sim_4h();
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  CHECK_FALSE((result.has_value() && result.value() == 0));
}

TEST_CASE("Diesel carrier: soft demand sheds at fail_cost")  // NOLINT
{
  auto sys = dsl_system();
  sys.diesel_supply_array.clear();
  sys.diesel_tank_array.clear();
  sys.diesel_route_array.clear();
  sys.diesel_generator_link_array.clear();
  const auto simulation = dsl_sim_4h();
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
  // Electric: 40 MWh from the free-fuel diesel unit at VOM 5 = 200
  // (no link: the unit draws no diesel).  Diesel: 0.5 m³/h × 4 h shed
  // at 5000 $/m³ = 10 000.
  CHECK(li.get_obj_value() == doctest::Approx(10200.0).epsilon(1e-6));
}

TEST_CASE("Diesel carrier: JSON round trip of the six arrays")  // NOLINT
{
  constexpr std::string_view json = R"({
    "diesel_node_array": [{"uid": 1, "name": "t"}, {"uid": 2, "name": "p"}],
    "diesel_tank_array": [{"uid": 1, "name": "tk", "diesel_node": "p",
                           "emax": 10, "eini": 2}],
    "diesel_route_array": [{"uid": 1, "name": "r", "diesel_node_a": "t",
                            "diesel_node_b": 2, "fmax": 1.5, "cost": 20}],
    "diesel_supply_array": [{"uid": 1, "name": "s", "diesel_node": "t",
                             "fmax": 3, "cost": 800}],
    "diesel_demand_array": [{"uid": 1, "name": "d", "diesel_node": 1,
                             "load": 0.5, "fail_cost": 5000}],
    "diesel_generator_link_array": [{"uid": 1, "name": "l",
                                     "generator": "g", "diesel_node": "p",
                                     "heat_rate": 0.25}]
  })";
  const auto sys = daw::json::from_json<System>(json);
  REQUIRE(sys.diesel_node_array.size() == 2);
  REQUIRE(sys.diesel_tank_array.size() == 1);
  REQUIRE(sys.diesel_route_array.size() == 1);
  REQUIRE(sys.diesel_supply_array.size() == 1);
  REQUIRE(sys.diesel_demand_array.size() == 1);
  REQUIRE(sys.diesel_generator_link_array.size() == 1);
  CHECK(sys.diesel_generator_link_array.front().heat_rate.value_or(0.0)
        == doctest::Approx(0.25));
  CHECK(std::get<Uid>(sys.diesel_route_array.front().diesel_node_b) == Uid {2});

  const auto out = daw::json::to_json(sys);
  const auto back = daw::json::from_json<System>(out);
  CHECK(back.diesel_route_array.front().name == "r");
  CHECK(back.diesel_supply_array.front().volume.has_value() == false);
}

TEST_CASE("Diesel carrier: validation rejects cross-carrier references")
// NOLINT
{
  SUBCASE("the reference case validates")
  {
    auto p = dsl_planning();
    const auto r = validate_planning(p);
    CHECK_FALSE(dsl_has_error(r, "Diesel", ""));
  }

  SUBCASE("a gas-node uid is rejected, naming both networks")
  {
    auto p = dsl_planning();
    p.system.gas_node_array = {
        {.uid = Uid {77}, .name = "quintero", .pmin = 30.0, .pmax = 60.0},
    };
    p.system.diesel_supply_array.front().diesel_node = Uid {77};
    const auto r = validate_planning(p);
    CHECK(dsl_has_error(r, "DieselSupply 'ship'", "GasNode"));
    CHECK(dsl_has_error(r, "carriers never mix", "DieselNode"));
  }

  SUBCASE("a hydrogen-node name on a route end is rejected")
  {
    auto p = dsl_planning();
    p.system.hydrogen_node_array = {
        {{.uid = Uid {88}, .name = "h2"}},
    };
    p.system.diesel_route_array.front().diesel_node_b = Name {"h2"};
    const auto r = validate_planning(p);
    CHECK(dsl_has_error(r, "diesel_node_b", "HydrogenNode"));
  }

  SUBCASE("a bus uid on a generator link is rejected")
  {
    auto p = dsl_planning();
    p.system.diesel_generator_link_array.front().diesel_node = Uid {1000};
    p.system.bus_array.push_back({.uid = Uid {1000}, .name = "b1000"});
    const auto r = validate_planning(p);
    CHECK(dsl_has_error(r, "DieselGeneratorLink", "Bus"));
  }

  SUBCASE("a dangling reference names the DieselNode")
  {
    auto p = dsl_planning();
    p.system.diesel_demand_array.front().diesel_node = Uid {999};
    const auto r = validate_planning(p);
    CHECK(dsl_has_error(r, "non-existent DieselNode", "999"));
  }

  SUBCASE("a link to a missing generator is rejected")
  {
    auto p = dsl_planning();
    p.system.diesel_generator_link_array.front().generator = Name {"nope"};
    const auto r = validate_planning(p);
    CHECK(dsl_has_error(r, "non-existent Generator", "nope"));
  }
}
