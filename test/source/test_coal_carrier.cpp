// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_coal_carrier.cpp
 * @brief     Coal carrier: grade blend at the burner, emissions per grade,
 *            ship-arrival queue, declared fuel of a dual unit, separation
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every value is checked by hand (comments).  Cross-carrier references
 * are rejected at compile time (``SameCarrier``) and in
 * ``validate_planning`` (coal ↔ diesel, gas, LNG, bus).
 */

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/carrier.hpp>
#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/coal_generator_link_lp.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/coal_route_lp.hpp>
#include <gtopt/coal_stockpile_lp.hpp>
#include <gtopt/coal_supply_lp.hpp>
#include <gtopt/diesel_generator_link_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/fuel_period.hpp>
#include <gtopt/gas_node.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

// ── Compile-time carrier separation ──────────────────────────────────
static_assert(SameCarrier<CoalRoute, CoalNode>);
static_assert(SameCarrier<CoalSupply, CoalNode>);
static_assert(SameCarrier<CoalDemand, CoalNode>);
static_assert(SameCarrier<CoalStockpile, CoalNode>);
static_assert(!SameCarrier<CoalRoute, DieselNode>);
static_assert(!SameCarrier<CoalSupply, DieselNode>);
static_assert(!SameCarrier<DieselSupply, CoalNode>);
static_assert(!SameCarrier<DieselRoute, CoalNode>);
static_assert(!SameCarrier<CoalSupply, GasNode>);
static_assert(std::is_same_v<transport_law_t<Carrier::Coal>, SimpleTransport>);
static_assert(enum_from_name<Carrier>("coal").value_or(Carrier::Electric)
              == Carrier::Coal);

// Declared fuel in use: switch points sorted by (stage, block).
static_assert(!fuel_in_use({}, {.stage = 0, .block = 0}).has_value());
static_assert(fuel_in_use(
                  {
                      {.stage = 0, .block = -1, .carrier = Carrier::Coal},
                      {.stage = 1, .block = -1, .carrier = Carrier::Diesel},
                  },
                  {.stage = 0, .block = 1})
                  .value_or(Carrier::Electric)
              == Carrier::Coal);
static_assert(fuel_in_use(
                  {
                      {.stage = 0, .block = -1, .carrier = Carrier::Coal},
                      {.stage = 1, .block = 1, .carrier = Carrier::Diesel},
                  },
                  {.stage = 1, .block = 0})
                  .value_or(Carrier::Electric)
              == Carrier::Coal);
static_assert(fuel_in_use(
                  {
                      {.stage = 0, .block = -1, .carrier = Carrier::Coal},
                      {.stage = 1, .block = 1, .carrier = Carrier::Diesel},
                  },
                  {.stage = 1, .block = 1})
                  .value_or(Carrier::Electric)
              == Carrier::Diesel);
// Before the first switch point the first point's carrier applies.
static_assert(fuel_in_use(
                  {
                      {.stage = 1, .block = -1, .carrier = Carrier::Diesel},
                  },
                  {.stage = 0, .block = 0})
                  .value_or(Carrier::Electric)
              == Carrier::Diesel);

namespace
{

[[nodiscard]] Simulation coal_sim(std::size_t nstages,
                                  std::size_t nscen,
                                  double dur)
{
  Simulation sim;
  for (std::size_t t = 0; t < nstages; ++t) {
    for (std::size_t b = 0; b < 2; ++b) {
      sim.block_array.push_back({
          .uid = static_cast<Uid>((2 * t) + b + 1),
          .duration = dur,
      });
    }
    sim.stage_array.push_back({
        .uid = static_cast<Uid>(t + 1),
        .first_block = 2 * t,
        .count_block = 2,
        .chronological = true,
    });
  }
  for (std::size_t s = 0; s < nscen; ++s) {
    sim.scenario_array.push_back({
        .uid = static_cast<Uid>(s + 1),
        .probability_factor = 1.0 / static_cast<double>(nscen),
    });
  }
  return sim;
}

/// Grades: sub-bituminous 20 GJ/t, 1.0 % S, 1.9 tCO₂/t; bituminous
/// 25 GJ/t, 0.4 % S, 2.4 tCO₂/t.
[[nodiscard]] Array<CoalGrade> coal_grades()
{
  return {
      {
          .uid = Uid {1},
          .name = "sub",
          .heating_value = 20.0,
          .sulfur = 0.010,
          .emission_factors = {{.emission = Name {"co2"}, .combustion = 1.9}},
      },
      {
          .uid = Uid {2},
          .name = "bit",
          .heating_value = 25.0,
          .sulfur = 0.004,
          .emission_factors = {{.emission = Name {"co2"}, .combustion = 2.4}},
      },
  };
}

/// One 30 MW load served by a blend unit (VOM 2, 10 GJ/MWh, S ≤ 0.7 %)
/// burning sub (40 $/t) and bit (75 $/t) supplied at their plant nodes.
[[nodiscard]] System blend_system()
{
  System sys;
  sys.name = "coal_blend";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.demand_array = {
      {.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .capacity = 30.0},
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "u1",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 40.0,
          .gcost = 2.0,
          .capacity = 40.0,
      },
  };
  sys.coal_grade_array = coal_grades();
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "plant_sub"}, SingleId {Name {"sub"}}},
      {{.uid = Uid {2}, .name = "plant_bit"}, SingleId {Name {"bit"}}},
  };
  sys.coal_supply_array = {
      {
          .uid = Uid {1},
          .name = "s_sub",
          .coal_node = Uid {1},
          .cost = 40.0,
      },
      {
          .uid = Uid {2},
          .name = "s_bit",
          .coal_node = Uid {2},
          .cost = 75.0,
      },
  };
  sys.coal_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "u1_burn",
          .generator = Uid {1},
          .blend =
              {
                  {.coal_node = Name {"plant_sub"}},
                  {.coal_node = Name {"plant_bit"}},
              },
          .heat_rate = 10.0,
          .max_sulfur = 0.007,
      },
  };
  return sys;
}

[[nodiscard]] bool coal_has_error(const ValidationResult& r,
                                  std::string_view a,
                                  std::string_view b)
{
  return std::ranges::any_of(r.errors,
                             [a, b](const std::string& m)
                             { return m.contains(a) && m.contains(b); });
}

[[nodiscard]] Planning coal_planning()
{
  Planning p;
  p.simulation = coal_sim(1, 1, 1.0);
  p.system = blend_system();
  return p;
}

}  // namespace

TEST_CASE("Coal blend: sulfur limit binds, shares and duals by hand")  // NOLINT
{
  const auto sys = blend_system();
  const auto simulation = coal_sim(1, 1, 1.0);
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

  // Heat 10·30 = 300 GJ/h.  All-sub would cost 300/20·40 = 600 $/h but
  // carries 1.0 % S > 0.7 %; the sulfur row (0.010−0.007) t_sub +
  // (0.004−0.007) t_bit ≤ 0 binds at t_sub = t_bit = t, 45 t = 300 →
  // t = 6.667 t/h.  Cost per block (1 h): VOM 60 + 6.667·(40 + 75) =
  // 826.67; two blocks → 1653.33.
  CHECK(li.get_obj_value() == doctest::Approx(1653.3333).epsilon(1e-6));

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto& links = system_lp.elements<CoalGeneratorLinkLP>();
  REQUIRE(links.size() == 1);
  for (const auto& [buid, legs] :
       links.front().emission_legs_at(scenario, stage))
  {
    REQUIRE(legs.size() == 2);
    CHECK(sol[legs[0].col] == doctest::Approx(300.0 / 45.0));
    CHECK(sol[legs[1].col] == doctest::Approx(300.0 / 45.0));
    // Each draw leg carries its grade's emission factors.
    REQUIRE(legs[0].factors != nullptr);
    REQUIRE(legs[1].factors != nullptr);
    CHECK(legs[0].factors->size() == 1);
  }

  // Duals: plant_sub = 40, plant_bit = 75 [$/t] (marginal supplies).
  const auto dual = li.get_row_dual();
  for (const auto& node : system_lp.elements<CoalNodeLP>()) {
    const double expected = node.uid() == Uid {1} ? 40.0 : 75.0;
    for (const auto& [buid, row] : node.balance_rows_at(scenario, stage)) {
      CHECK(std::abs(dual[row]) == doctest::Approx(expected).epsilon(1e-6));
    }
  }
}

TEST_CASE("Coal blend: emissions per grade into a priced zone")  // NOLINT
{
  auto sys = blend_system();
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
  sys.expand_link_emission_sources();
  REQUIRE(sys.emission_source_array.size() == 1);
  CHECK(sys.emission_source_array.front().coal_generator_link.has_value());
  // Idempotent.
  sys.expand_link_emission_sources();
  CHECK(sys.emission_source_array.size() == 1);

  const auto simulation = coal_sim(1, 1, 1.0);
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

  // With 10 $/tCO₂ sub costs 40 + 19 = 59 $/t (2.95 $/GJ), bit 75 + 24
  // = 99 $/t (3.96 $/GJ): sub still cheaper, the sulfur row still
  // binds at t = 6.667 t/h of each.  CO₂ per block: 6.667·(1.9 + 2.4)
  // = 28.667 t → +286.67 $; two blocks: 1653.33 + 573.33 = 2226.67.
  CHECK(li.get_obj_value() == doctest::Approx(2226.6667).epsilon(1e-6));
}

TEST_CASE("Coal link: one ungraded node draws heat_rate · P tonnes")  // NOLINT
{
  auto sys = blend_system();
  sys.coal_grade_array.clear();
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "plant"}},
  };
  sys.coal_supply_array.resize(1);
  auto& link = sys.coal_generator_link_array.front();
  link.blend.clear();
  link.coal_node = SingleId {Uid {1}};
  link.heat_rate = 0.5;  // t/MWh
  link.max_sulfur = {};
  const auto simulation = coal_sim(1, 1, 1.0);
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);
  // 30 MW · 0.5 t/MWh = 15 t/h at 40 $/t = 600 + VOM 60 per block.
  CHECK(li.get_obj_value() == doctest::Approx(1320.0).epsilon(1e-6));
}

TEST_CASE("Ship arrivals: berth queue, delay and cancellation")  // NOLINT
{
  CargoArrival ship1 {
      .name = "ship1",
      .cargo = 2000.0,
      .arrival = 0.0,
      .unloading_rate = 200.0,
      .delay = {{.scenario = Uid {2}, .hours = 24.0}},
  };
  CargoArrival ship2 {
      .name = "ship2",
      .cargo = 1000.0,
      .arrival = 6.0,
      .unloading_rate = 200.0,
      .cancelled = {Uid {2}},
  };
  const std::vector<BerthCargo> berth {
      {.cargo = &ship1, .own = true},
      {.cargo = &ship2, .own = false},
  };

  SUBCASE("on time: ship2 waits for ship1 (one ship per berth)")
  {
    const auto w = queue_berth(berth, Uid {1});
    REQUIRE(w.size() == 2);
    CHECK(w[0].cargo == &ship1);
    CHECK(w[0].start == doctest::Approx(0.0));
    CHECK(w[0].end == doctest::Approx(10.0));
    CHECK(w[1].cargo == &ship2);
    CHECK(w[1].start == doctest::Approx(10.0));  // not 6: berth busy
    CHECK(w[1].end == doctest::Approx(15.0));
    CHECK(w[0].own);
    CHECK_FALSE(w[1].own);
  }

  SUBCASE("late scenario: ship1 24 h late, ship2 cancelled")
  {
    const auto w = queue_berth(berth, Uid {2});
    REQUIRE(w.size() == 1);
    CHECK(w[0].cargo == &ship1);
    CHECK(w[0].start == doctest::Approx(24.0));
    CHECK(w[0].end == doctest::Approx(34.0));
  }

  SUBCASE("a late ship lets the next one unload first")
  {
    ship1.delay = {{.scenario = Uid {3}, .hours = 8.0}};
    ship2.cancelled.clear();
    const auto w = queue_berth(berth, Uid {3});
    REQUIRE(w.size() == 2);
    CHECK(w[0].cargo == &ship2);  // realised 6 < 8
    CHECK(w[0].start == doctest::Approx(6.0));
    CHECK(w[0].end == doctest::Approx(11.0));
    CHECK(w[1].start == doctest::Approx(11.0));
    CHECK(w[1].end == doctest::Approx(21.0));
  }

  SUBCASE("no unloading rate: skipped")
  {
    ship1.unloading_rate = {};
    const auto w = queue_berth(berth, Uid {1});
    REQUIRE(w.size() == 1);
    CHECK(w[0].cargo == &ship2);
    CHECK(w[0].start == doctest::Approx(6.0));
  }
}

TEST_CASE("Ship arrivals: fixed injection per block in the LP")  // NOLINT
{
  // A plain-coal chain: ship (2000 t at 200 t/h from hour 0) into a
  // port yard; 12 h blocks; a 30 MW unit at 0.5 t/MWh.
  auto sys = blend_system();
  sys.coal_grade_array.clear();
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "port"}},
  };
  sys.coal_supply_array = {
      {
          .uid = Uid {1},
          .name = "ships",
          .coal_node = Uid {1},
          .cost = 40.0,
          .arrivals =
              {
                  {.name = "ship1",
                   .cargo = 2000.0,
                   .arrival = 0.0,
                   .unloading_rate = 200.0},
              },
      },
  };
  sys.coal_stockpile_array = {
      {
          .uid = Uid {1},
          .name = "yard",
          .coal_node = SingleId {Uid {1}},
          .emin = 0.0,
          .emax = 5000.0,
          .eini = 0.0,
          .capacity = 5000.0,
      },
  };
  auto& link = sys.coal_generator_link_array.front();
  link.blend.clear();
  link.coal_node = SingleId {Uid {1}};
  link.heat_rate = 0.5;
  link.max_sulfur = {};

  const auto simulation = coal_sim(1, 1, 12.0);
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  CHECK(result.value() == 0);

  // Block 1 [0, 12): 2000 t unloaded over 10 h → 166.67 t/h mean; block
  // 2: nothing (fmax defaults to 0 with arrivals).  Burn 15 t/h · 24 h
  // = 360 t from the yard.  Cost: cargo 2000·40 = 80 000 + VOM
  // 30 MW · 24 h · 2 $/MWh = 1440.
  CHECK(li.get_obj_value() == doctest::Approx(81440.0).epsilon(1e-6));
  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto& supplies = system_lp.elements<CoalSupplyLP>();
  REQUIRE(supplies.size() == 1);
  const auto& cols = supplies.front().flow_cols_at(scenario, stage);
  REQUIRE(cols.size() == 2);
  CHECK(sol[cols.begin()->second] == doctest::Approx(2000.0 / 12.0));
  CHECK(sol[std::next(cols.begin())->second] == doctest::Approx(0.0));
}

TEST_CASE("Dual coal/diesel unit: the declared fuel draws")  // NOLINT
{
  // Two stages × 2 blocks × 1 h.  u2 burns plain coal (0.5 t/MWh) in
  // stage 1 and diesel (0.25 m³/MWh) in stage 2 by its fuel_schedule.
  auto sys = blend_system();
  sys.coal_grade_array.clear();
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "plant"}},
  };
  sys.coal_supply_array.resize(1);
  sys.coal_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "u_coal",
          .generator = Uid {1},
          .coal_node = SingleId {Uid {1}},
          .heat_rate = 0.5,
      },
  };
  sys.generator_array.front().fuel_schedule = {
      {.stage = Uid {1}, .fuel_carrier = "coal"},
      {.stage = Uid {2}, .fuel_carrier = "diesel"},
  };
  sys.diesel_node_array = {
      {{.uid = Uid {1}, .name = "tank"}},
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
          .name = "u_diesel",
          .generator = Uid {1},
          .diesel_node = Uid {1},
          .heat_rate = 0.25,
      },
  };

  Planning p;
  p.simulation = coal_sim(2, 1, 1.0);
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

  // Stage 1: 30 MW · 0.5 t · 40 $ = 600 + VOM 60 per block → 1320.
  // Stage 2: 30 · 0.25 m³ · 800 = 6000 + 60 per block → 12 120.
  CHECK(li.get_obj_value() == doctest::Approx(13440.0).epsilon(1e-6));

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stages = system_lp.phase().stages();
  const auto sol = li.get_col_sol();
  const auto& clink = system_lp.elements<CoalGeneratorLinkLP>().front();
  const auto& dlink = system_lp.elements<DieselGeneratorLinkLP>().front();
  for (std::size_t t = 0; t < 2; ++t) {
    const auto& stage = stages[t];
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      const double coal_on = t == 0 ? 1.0 : 0.0;
      CHECK(clink.param_fuel_active(stage.uid(), buid).value_or(-1.0)
            == doctest::Approx(coal_on));
      CHECK(dlink.param_fuel_active(stage.uid(), buid).value_or(-1.0)
            == doctest::Approx(1.0 - coal_on));
      double coal = 0.0;
      for (const auto& leg : clink.emission_legs_at(scenario, stage).at(buid)) {
        coal += leg.coef * sol[leg.col];
      }
      double diesel = 0.0;
      for (const auto& leg : dlink.emission_legs_at(scenario, stage).at(buid)) {
        diesel += leg.coef * sol[leg.col];
      }
      CHECK(coal == doctest::Approx(t == 0 ? 15.0 : 0.0));
      CHECK(diesel == doctest::Approx(t == 0 ? 0.0 : 7.5));
    }
  }
}

TEST_CASE("fuel_in_use_mask: per-block fuel of a scheduled unit")  // NOLINT
{
  // Stage 1 (blocks 1, 2): diesel, coal from block 2; stage 2 (blocks
  // 3, 4): diesel.  An entry naming an unknown stage is ignored.
  auto sys = blend_system();
  sys.coal_grade_array.clear();
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "plant"}},
  };
  sys.coal_supply_array.resize(1);
  sys.coal_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "u_coal",
          .generator = Uid {1},
          .coal_node = SingleId {Uid {1}},
          .heat_rate = 0.5,
      },
  };
  sys.generator_array.front().fuel_schedule = {
      {.stage = Uid {2}, .fuel_carrier = "diesel"},
      {.stage = Uid {1}, .block = Uid {2}, .fuel_carrier = "coal"},
      {.stage = Uid {9}, .fuel_carrier = "coal"},
      {.stage = Uid {1}, .fuel_carrier = "diesel"},
  };
  sys.diesel_node_array = {
      {{.uid = Uid {1}, .name = "tank"}},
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
          .name = "u_diesel",
          .generator = Uid {1},
          .diesel_node = Uid {1},
          .heat_rate = 0.25,
      },
  };

  Planning p;
  p.simulation = coal_sim(2, 1, 1.0);
  p.system = sys;
  const PlanningOptionsLP options(PlanningOptions {});
  SimulationLP simulation_lp(p.simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  const auto& sc = system_lp.system_context();
  const auto& stages = system_lp.phase().stages();
  REQUIRE(stages.size() == 2);
  const auto& gen = sys.generator_array.front();

  CHECK(fuel_in_use_mask(sc, gen, stages[0], Carrier::Coal)
        == std::vector<bool> {false, true});
  CHECK(fuel_in_use_mask(sc, gen, stages[0], Carrier::Diesel)
        == std::vector<bool> {true, false});
  CHECK(fuel_in_use_mask(sc, gen, stages[1], Carrier::Coal)
        == std::vector<bool> {false, false});
  CHECK(fuel_in_use_mask(sc, gen, stages[1], Carrier::Diesel)
        == std::vector<bool> {true, true});

  // The mask is scheduled_fuel() evaluated block by block.
  for (const auto& stage : stages) {
    const auto mask = fuel_in_use_mask(sc, gen, stage, Carrier::Coal);
    for (std::size_t b = 0; b < mask.size(); ++b) {
      const auto in_use = scheduled_fuel(sc, gen, stage, b);
      REQUIRE(in_use.has_value());
      CHECK(mask[b] == (in_use == Carrier::Coal));
    }
  }

  // No schedule: every link of the unit draws everywhere.
  Generator plain = gen;
  plain.fuel_schedule.clear();
  CHECK_FALSE(scheduled_fuel(sc, plain, stages[0], 0).has_value());
  CHECK(fuel_in_use_mask(sc, plain, stages[1], Carrier::Coal)
        == std::vector<bool> {true, true});
}

TEST_CASE("Coal carrier: JSON round trip with grades, arrivals, schedule")
// NOLINT
{
  constexpr std::string_view json = R"({
    "generator_array": [{"uid": 1, "name": "g", "bus": 1,
      "fuel_schedule": [{"stage": 1, "fuel_carrier": "coal"},
                        {"stage": 2, "block": 3, "fuel_carrier": "diesel"}]}],
    "coal_grade_array": [{"uid": 1, "name": "bit", "heating_value": 25,
      "sulfur": 0.004,
      "emission_factors": [{"emission": "co2", "combustion": 2.4}]}],
    "coal_node_array": [{"uid": 1, "name": "port", "grade": "bit"},
                        {"uid": 2, "name": "plant", "grade": 1}],
    "coal_stockpile_array": [{"uid": 1, "name": "yard", "coal_node": "port",
                              "emax": 1000, "eini": 100}],
    "coal_route_array": [{"uid": 1, "name": "c", "coal_node_a": "port",
                          "coal_node_b": 2, "fmax": 100, "cost": 2}],
    "coal_supply_array": [{"uid": 1, "name": "s", "coal_node": "port",
      "cost": 40,
      "arrivals": [{"name": "ship1", "cargo": 2000, "arrival": 0,
                    "unloading_rate": 200, "berth": "quay",
                    "delay": [{"scenario": 2, "hours": 24}],
                    "cancelled": [3]}]}],
    "coal_demand_array": [{"uid": 1, "name": "cement", "coal_node": 2,
                           "load": 5, "fail_cost": 500}],
    "coal_generator_link_array": [{"uid": 1, "name": "l", "generator": "g",
      "blend": [{"coal_node": "plant", "max_share": 0.6}],
      "heat_rate": 10, "max_sulfur": 0.007, "fuel": "f"}]
  })";
  const auto sys = daw::json::from_json<System>(json);
  REQUIRE(sys.coal_grade_array.size() == 1);
  REQUIRE(sys.coal_node_array.size() == 2);
  REQUIRE(sys.coal_stockpile_array.size() == 1);
  REQUIRE(sys.coal_route_array.size() == 1);
  REQUIRE(sys.coal_supply_array.size() == 1);
  REQUIRE(sys.coal_demand_array.size() == 1);
  REQUIRE(sys.coal_generator_link_array.size() == 1);
  const auto& arr = sys.coal_supply_array.front().arrivals;
  REQUIRE(arr.size() == 1);
  CHECK(arr.front().unloading_rate.value_or(0.0) == doctest::Approx(200.0));
  REQUIRE(arr.front().delay.size() == 1);
  CHECK(arr.front().delay.front().hours == doctest::Approx(24.0));
  CHECK(arr.front().cancelled == std::vector<Uid> {Uid {3}});
  const auto& fs = sys.generator_array.front().fuel_schedule;
  REQUIRE(fs.size() == 2);
  CHECK(fs[1].fuel_carrier == "diesel");
  CHECK(fs[1].block.value_or(0) == 3);
  const auto& link = sys.coal_generator_link_array.front();
  CHECK(link.blend.front().max_share.value_or(0.0) == doctest::Approx(0.6));
  CHECK(sys.coal_grade_array.front().heating_value.value_or(0.0)
        == doctest::Approx(25.0));

  const auto out = daw::json::to_json(sys);
  const auto back = daw::json::from_json<System>(out);
  CHECK(back.coal_supply_array.front().arrivals.front().berth.value_or("")
        == "quay");
  CHECK(back.generator_array.front().fuel_schedule.size() == 2);
  CHECK(back.coal_node_array.front().grade.has_value());
}

TEST_CASE("Coal carrier: validation rejects cross-carrier references")
// NOLINT
{
  SUBCASE("the reference case validates")
  {
    auto p = coal_planning();
    const auto r = validate_planning(p);
    CHECK_FALSE(coal_has_error(r, "Coal", ""));
  }

  SUBCASE("a coal supply on a diesel-node uid names both networks")
  {
    auto p = coal_planning();
    p.system.diesel_node_array = {
        {{.uid = Uid {77}, .name = "tank"}},
    };
    p.system.coal_supply_array.front().coal_node = Uid {77};
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "CoalSupply 's_sub'", "DieselNode"));
    CHECK(coal_has_error(r, "a coal reference must name a CoalNode", "never"));
  }

  SUBCASE("a diesel supply on a coal-node name names CoalNode")
  {
    auto p = coal_planning();
    p.system.diesel_supply_array = {
        {.uid = Uid {1}, .name = "d", .diesel_node = Name {"plant_sub"}},
    };
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "DieselSupply 'd'", "CoalNode"));
  }

  SUBCASE("a coal link on a gas node is rejected")
  {
    auto p = coal_planning();
    p.system.gas_node_array = {
        {.uid = Uid {55}, .name = "quintero"},
    };
    p.system.coal_generator_link_array.front().blend.front().coal_node =
        Uid {55};
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "CoalGeneratorLink 'u1_burn'", "GasNode"));
  }

  SUBCASE("a route between grades is rejected")
  {
    auto p = coal_planning();
    p.system.coal_route_array = {
        {
            .uid = Uid {1},
            .name = "mix",
            .coal_node_a = Uid {1},
            .coal_node_b = Uid {2},
        },
    };
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "CoalRoute 'mix'", "different grades"));
  }

  SUBCASE("a blend needs graded nodes")
  {
    auto p = coal_planning();
    p.system.coal_node_array.back().grade = {};
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "u1_burn", "mixes graded and ungraded"));
  }

  SUBCASE("coal_node and blend are exclusive")
  {
    auto p = coal_planning();
    p.system.coal_generator_link_array.front().coal_node = SingleId {Uid {1}};
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "u1_burn", "exactly one of coal_node"));
  }

  SUBCASE("a cargo without an unloading rate is rejected")
  {
    auto p = coal_planning();
    p.system.coal_supply_array.front().arrivals = {
        {.name = "ship", .cargo = 100.0},
    };
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "arrival 'ship'", "unloading_rate"));
  }

  SUBCASE("a dangling grade is rejected")
  {
    auto p = coal_planning();
    p.system.coal_node_array.front().grade = SingleId {Name {"lignite"}};
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "non-existent CoalGrade", "lignite"));
  }

  SUBCASE("fuel_schedule: unknown carrier, missing link, bad stage")
  {
    auto p = coal_planning();
    p.system.generator_array.front().fuel_schedule = {
        {.stage = Uid {1}, .fuel_carrier = "plutonium"},
        {.stage = Uid {1}, .fuel_carrier = "kerosene"},
        {.stage = Uid {1}, .fuel_carrier = "diesel"},
        {.stage = Uid {9}, .fuel_carrier = "coal"},
    };
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "'plutonium'", "not a carrier"));
    // kerosene is a carrier (thermal fuels) without generator links
    CHECK(coal_has_error(r, "declares 'kerosene'", "no kerosene generator"));
    CHECK(coal_has_error(r, "declares 'diesel'", "no diesel generator link"));
    CHECK(coal_has_error(r, "non-existent stage", "9"));
  }

  SUBCASE("two fuel links need a fuel_schedule")
  {
    auto p = coal_planning();
    p.system.diesel_node_array = {
        {{.uid = Uid {1}, .name = "tank"}},
    };
    p.system.diesel_generator_link_array = {
        {
            .uid = Uid {1},
            .name = "u1_diesel",
            .generator = Uid {1},
            .diesel_node = Uid {1},
            .heat_rate = 0.25,
        },
    };
    const auto r = validate_planning(p);
    CHECK(coal_has_error(r, "Generator 'u1'", "no fuel_schedule"));
  }
}
