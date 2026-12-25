// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_thermal_fuels.cpp
 * @brief     Thermal-use fuels (firewood, LPG, kerosene), useful-heat
 *            demand, and the elastic (stepwise) carrier demand
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every value is checked by hand (comments).  The elastic demand is the
 * TIMES-style stepwise demand curve of ``elastic_demand.hpp``; without
 * it the demand keeps the fail-priced LP (identity).
 */

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/carrier.hpp>
#include <gtopt/carrier_converter_lp.hpp>
#include <gtopt/diesel_demand_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/firewood_demand_lp.hpp>
#include <gtopt/firewood_node_lp.hpp>
#include <gtopt/firewood_supply_lp.hpp>
#include <gtopt/hydrogen_node.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/kerosene_node.hpp>
#include <gtopt/kerosene_supply.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lpg_demand.hpp>
#include <gtopt/lpg_node.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/thermal_demand_lp.hpp>
#include <gtopt/thermal_node_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

// ── Compile-time carrier separation ──────────────────────────────────
static_assert(SameCarrier<FirewoodSupply, FirewoodNode>);
static_assert(SameCarrier<FirewoodDemand, FirewoodNode>);
static_assert(SameCarrier<LpgDemand, LpgNode>);
static_assert(SameCarrier<KeroseneSupply, KeroseneNode>);
static_assert(SameCarrier<ThermalDemand, ThermalNode>);
static_assert(!SameCarrier<FirewoodSupply, LpgNode>);
static_assert(!SameCarrier<KeroseneSupply, FirewoodNode>);
static_assert(!SameCarrier<ThermalDemand, HydrogenNode>);
static_assert(DemandWithElastic<FirewoodDemand>);
static_assert(DemandWithElastic<DieselDemand>);
static_assert(enum_from_name<Carrier>("firewood").value_or(Carrier::Electric)
              == Carrier::Firewood);
static_assert(enum_from_name<Carrier>("lpg").value_or(Carrier::Electric)
              == Carrier::Lpg);
static_assert(enum_from_name<Carrier>("kerosene").value_or(Carrier::Electric)
              == Carrier::Kerosene);

namespace
{

[[nodiscard]] Simulation tf_sim_2h()
{
  return {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 1.0},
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

/// One firewood node, a supply at @p cost [$/t] up to @p fmax [t/h],
/// and a 10 t/h demand.
[[nodiscard]] System tf_firewood_system(double cost,
                                        double fmax,
                                        OptElasticDemand elastic)
{
  System sys;
  sys.name = "firewood_elastic";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.firewood_node_array = {
      {{.uid = Uid {1}, .name = "araucania"}},
  };
  sys.firewood_supply_array = {
      {
          .uid = Uid {1},
          .name = "harvest",
          .firewood_node = Uid {1},
          .fmax = fmax,
          .cost = cost,
      },
  };
  sys.firewood_demand_array = {
      {
          .uid = Uid {1},
          .name = "residential",
          .firewood_node = Uid {1},
          .load = 10.0,
          .fail_cost = 1000.0,
          .elastic = std::move(elastic),
      },
  };
  return sys;
}

struct TfSolved
{
  double obj {0.0};
  std::size_t ncols {0};
  double served {0.0};  ///< per block, block 1
  double dual {0.0};  ///< node dual, block 1
  double down {0.0};  ///< Σ elastic down cols, block 1
  double up {0.0};  ///< Σ elastic up cols, block 1
  double fail {0.0};  ///< plain fail col, block 1
};

[[nodiscard]] TfSolved tf_solve(const System& sys)
{
  const auto simulation = tf_sim_2h();
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  popts.model_options.scale_objective = 1000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  TfSolved out;
  out.obj = li.get_obj_value();
  out.ncols = static_cast<std::size_t>(li.get_numcols());
  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();
  const auto st = std::tuple {scenario.uid(), stage.uid()};
  const auto b1 = make_uid<Block>(1);

  const auto& node = system_lp.elements<FirewoodNodeLP>().front();
  out.dual = std::abs(dual[node.balance_rows_at(scenario, stage).at(b1)]);
  const auto& d = system_lp.elements<FirewoodDemandLP>().front();
  if (d.elastic_down_cols().contains(st)) {
    for (const auto& c : d.elastic_down_cols().at(st).at(b1)) {
      out.down += sol[c];
    }
  }
  if (d.elastic_up_cols().contains(st)) {
    for (const auto& c : d.elastic_up_cols().at(st).at(b1)) {
      out.up += sol[c];
    }
  }
  if (d.fail_cols().contains(st)) {
    out.fail = sol[d.fail_cols().at(st).at(b1)];
  }
  out.served = 10.0 - out.fail - out.down + out.up;
  return out;
}

}  // namespace

TEST_CASE("Elastic demand: TIMES-style steps by hand")  // NOLINT
{
  // P(D) = 100 (D/D0)^(1/E), E = -1 → P = 100 D0/D.  TIMES prices step
  // j at the mid-point x_j = 1 ∓ (j − ½) V/n of its slice.
  const ElasticDemand e {
      .reference_price = 100.0,
      .elasticity = -1.0,
      .steps = 2,
      .max_down = 0.5,
      .max_up = 0.5,
  };
  const auto st = make_elastic_steps(e);
  REQUIRE(st.has_value());
  REQUIRE(st->down.size() == 2);
  REQUIRE(st->up.size() == 2);
  // Down: x = 0.875 → 100/0.875 = 114.29; x = 0.625 → 160.
  CHECK(st->down[0].share == doctest::Approx(0.25));
  CHECK(st->down[0].price == doctest::Approx(100.0 / 0.875));
  CHECK(st->down[1].price == doctest::Approx(160.0));
  // Up: x = 1.125 → 88.89; x = 1.375 → 72.73.
  CHECK(st->up[0].share == doctest::Approx(0.25));
  CHECK(st->up[0].price == doctest::Approx(100.0 / 1.125));
  CHECK(st->up[1].price == doctest::Approx(100.0 / 1.375));

  // E = -0.5: P = P0 x^-2.
  CHECK(elastic_curve_price(10.0, -0.5, 0.5) == doctest::Approx(40.0));
  CHECK(elastic_curve_price(10.0, 0.5, 1.0) == doctest::Approx(10.0));

  SUBCASE("defaults: 1 down step over 50 %, no up steps")
  {
    const auto d =
        make_elastic_steps({.reference_price = 50.0, .elasticity = -0.3});
    REQUIRE(d.has_value());
    CHECK(d->down.size() == 1);
    CHECK(d->up.empty());
    double share = 0.0;
    for (const auto& s : d->down) {
      share += s.share;
    }
    CHECK(share == doctest::Approx(0.5));
    // Prices rise as the demand is cut deeper.
    CHECK(std::ranges::is_sorted(d->down, {}, &ElasticStep::price));
    CHECK(d->down.front().price > 50.0);
  }
  SUBCASE("explicit steps win on their side")
  {
    auto x = e;
    x.down_shares = {0.2};
    x.down_prices = {300.0};
    const auto d = make_elastic_steps(x);
    REQUIRE(d.has_value());
    REQUIRE(d->down.size() == 1);
    CHECK(d->down[0].price == doctest::Approx(300.0));
    CHECK(d->up.size() == 2);
  }
  SUBCASE("errors")
  {
    CHECK_FALSE(make_elastic_steps({.reference_price = 1.0}).has_value());
    // The sign of the elasticity is ignored (TIMES COM_ELAST is given
    // as a magnitude): +0.2 and -0.2 give the same curve.
    const auto pos =
        make_elastic_steps({.reference_price = 1.0, .elasticity = 0.2});
    const auto neg =
        make_elastic_steps({.reference_price = 1.0, .elasticity = -0.2});
    REQUIRE(pos.has_value());
    REQUIRE(neg.has_value());
    REQUIRE(pos->down.size() == neg->down.size());
    CHECK(pos->down.front().price == doctest::Approx(neg->down.front().price));
    CHECK_FALSE(make_elastic_steps({.reference_price = 1.0, .elasticity = 0.0})
                    .has_value());
    CHECK_FALSE(make_elastic_steps(
                    {.reference_price = 1.0, .elasticity = -0.2, .steps = 0})
                    .has_value());
    CHECK_FALSE(
        make_elastic_steps(
            {.reference_price = 1.0, .elasticity = -0.2, .max_down = 1.5})
            .has_value());
    CHECK_FALSE(make_elastic_steps(
                    {.down_shares = {0.5, 0.6}, .down_prices = {1.0, 2.0}})
                    .has_value());
    CHECK_FALSE(make_elastic_steps({.down_shares = {0.5}, .down_prices = {}})
                    .has_value());
    CHECK_FALSE(make_elastic_steps({.up_shares = {0.5}, .up_prices = {-1.0}})
                    .has_value());
    // An empty curve is valid: no steps (the fail-priced shape).
    const auto none = make_elastic_steps({});
    REQUIRE(none.has_value());
    CHECK(none->down.empty());
    CHECK(none->up.empty());
  }
}

TEST_CASE("Elastic demand: identity when unused")  // NOLINT
{
  // No `elastic` and an empty `elastic` build the same LP: load on the
  // balance row, one fail column per block at fail_cost.
  const auto plain = tf_solve(tf_firewood_system(100.0, 4.0, {}));
  const auto empty = tf_solve(tf_firewood_system(100.0, 4.0, ElasticDemand {}));
  CHECK(plain.ncols == empty.ncols);
  CHECK(plain.obj == doctest::Approx(empty.obj));
  // 4 t/h at 100 $/t, 6 t/h shed at 1000 $/t, two 1-h blocks.
  CHECK(plain.obj == doctest::Approx(2.0 * (400.0 + 6000.0)));
  CHECK(plain.fail == doctest::Approx(6.0));
  CHECK(plain.dual == doctest::Approx(1000.0));
}

TEST_CASE("Elastic demand: step bounds, objective and duals")  // NOLINT
{
  // Down steps: 30 % at 50 $/t, 30 % at 150 $/t; the remaining 40 %
  // keeps the fail column at 1000 $/t.  Up step: 20 % at 120 $/t.
  const ElasticDemand curve {
      .down_shares = {0.3, 0.3},
      .down_prices = {50.0, 150.0},
      .up_shares = {0.2},
      .up_prices = {120.0},
  };

  SUBCASE("ample supply at 100 $/t")
  {
    // Cut the 50 $/t step (3 t/h), serve the 150 $/t step, and buy the
    // 120 $/t up step (2 t/h).  Supply 3 + 4 + ... = 10 − 3 + 2 = 9 t/h.
    // Per block: 9·100 + 3·50 − 2·120 = 810; two blocks 1620.
    const auto r = tf_solve(tf_firewood_system(100.0, 1e6, curve));
    CHECK(r.down == doctest::Approx(3.0));
    CHECK(r.up == doctest::Approx(2.0));
    CHECK(r.fail == doctest::Approx(0.0));
    CHECK(r.served == doctest::Approx(9.0));
    CHECK(r.obj == doctest::Approx(1620.0));
    CHECK(r.dual == doctest::Approx(100.0));
  }
  SUBCASE("supply capped at 5 t/h: the dual is the marginal WTP")
  {
    // Served 5: cut 3 t/h at 50 and 2 t/h at 150 (the 150 $/t step is
    // at the margin, partly served) → node dual 150 $/t.
    // Per block: 5·100 + 3·50 + 2·150 = 950; two blocks 1900.
    const auto r = tf_solve(tf_firewood_system(100.0, 5.0, curve));
    CHECK(r.down == doctest::Approx(5.0));
    CHECK(r.up == doctest::Approx(0.0));
    CHECK(r.served == doctest::Approx(5.0));
    CHECK(r.dual == doctest::Approx(150.0));
    CHECK(r.obj == doctest::Approx(1900.0));
  }
  SUBCASE("supply capped at 2 t/h: the fail column prices the rest")
  {
    // Both steps cut (6 t/h), 2 t/h more from fail at 1000 → dual 1000.
    const auto r = tf_solve(tf_firewood_system(100.0, 2.0, curve));
    CHECK(r.down == doctest::Approx(6.0));
    CHECK(r.fail == doctest::Approx(2.0));
    CHECK(r.dual == doctest::Approx(1000.0));
  }
  SUBCASE("no fail_cost: the rest of the load is hard")
  {
    auto sys = tf_firewood_system(100.0, 5.0, curve);
    sys.firewood_demand_array.front().fail_cost = OptTRealFieldSched {};
    const auto r = tf_solve(sys);
    CHECK(r.down == doctest::Approx(5.0));
    CHECK(r.dual == doctest::Approx(150.0));
  }
}

TEST_CASE("Elastic demand on the diesel carrier")  // NOLINT
{
  // The same template serves every carrier: a 4 m³/h diesel demand
  // with a TIMES curve (P0 = 1000 $/m³, E = -1, one 50 % down step),
  // supply at 1200 $/m³.  Step price: 1000/0.75 = 1333.3 > 1200,
  // so the step is served: no cut, dual 1200.
  System sys;
  sys.name = "diesel_elastic";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.diesel_node_array = {
      {{.uid = Uid {1}, .name = "n"}},
  };
  sys.diesel_supply_array = {
      {.uid = Uid {1}, .name = "s", .diesel_node = Uid {1}, .cost = 1200.0},
  };
  sys.diesel_demand_array = {
      {
          .uid = Uid {1},
          .name = "d",
          .diesel_node = Uid {1},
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
  const auto simulation = tf_sim_2h();
  PlanningOptions popts;
  popts.model_options.scale_objective = 1000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);
  CHECK(li.get_obj_value() == doctest::Approx(2.0 * 4.0 * 1200.0));
  const auto& d = system_lp.elements<DieselDemandLP>().front();
  REQUIRE(d.elastic_steps().down.size() == 1);
  CHECK(d.elastic_steps().down[0].price == doctest::Approx(1000.0 / 0.75));

  // Price above the step: supply at 1500 → the step is cut (2 m³/h),
  // the dual is the supply price.
  sys.diesel_supply_array.front().cost = 1500.0;
  SimulationLP simulation_lp2(simulation, options);
  SystemLP system_lp2(sys, simulation_lp2);
  auto&& li2 = system_lp2.linear_interface();
  REQUIRE(li2.resolve().value_or(-1) == 0);
  CHECK(li2.get_obj_value()
        == doctest::Approx(2.0 * ((2.0 * 1500.0) + (2.0 * 1000.0 / 0.75))));
}

TEST_CASE("Useful heat: merit order of technologies at a heat node")  // NOLINT
{
  // One heat node (thermal), 10 MW_th useful-heat demand, three
  // technologies:
  //   heat pump  Bus → heat, COP 3, ≤ 2 MW_e input; electricity 60 $/MWh
  //              → 20 $/MWh_th;
  //   leña stove firewood → heat, 2.383 MWh_th/t (η 0.6 × 14.3 GJ/t /
  //              3.6); firewood 100 $/t → 41.96 $/MWh_th; ≤ 2 t/h;
  //   LPG heater LPG → heat, 11.9 MWh_th/t (η 0.9 × 47.3 GJ/t / 3.6);
  //              LPG 900 $/t → 75.6 $/MWh_th.
  // Merit order: heat pump 6 MW_th, stove 4.766 MW_th, the rest LPG
  // (−0.766 → none: 6 + 4.766 > 10, so the stove is marginal).
  constexpr double stove_eff = 0.6 * 14.3 / 3.6;
  constexpr double lpg_eff = 0.9 * 47.3 / 3.6;
  System sys;
  sys.name = "heat_node";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "g",
          .bus = Uid {1},
          .pmax = 100.0,
          .gcost = 60.0,
          .capacity = 100.0,
      },
  };
  sys.thermal_node_array = {
      {{.uid = Uid {1}, .name = "heat_araucania"}},
  };
  sys.thermal_demand_array = {
      {
          .uid = Uid {1},
          .name = "heat_res_araucania",
          .thermal_node = Uid {1},
          .load = 10.0,
          .fail_cost = 500.0,
          .sector = "residential",
          .end_use = "space_heating",
          .region = "araucania",
      },
  };
  sys.firewood_node_array = {
      {{.uid = Uid {1}, .name = "firewood_araucania"}},
  };
  sys.firewood_supply_array = {
      {
          .uid = Uid {1},
          .name = "harvest",
          .firewood_node = Uid {1},
          .fmax = 2.0,
          .cost = 100.0,
      },
  };
  sys.lpg_node_array = {
      {{.uid = Uid {1}, .name = "lpg_araucania"}},
  };
  sys.lpg_supply_array = {
      {.uid = Uid {1}, .name = "lpg", .lpg_node = Uid {1}, .cost = 900.0},
  };
  sys.carrier_converter_array = {
      {
          .uid = Uid {1},
          .name = "heat_pump",
          .from_carrier = Carrier::Electric,
          .to_carrier = Carrier::Thermal,
          .from_node = SingleId {Uid {1}},
          .to_node = SingleId {Uid {1}},
          .efficiency = 3.0,
          .capacity = 2.0,
      },
      {
          .uid = Uid {2},
          .name = "stove",
          .from_carrier = Carrier::Firewood,
          .to_carrier = Carrier::Thermal,
          .from_node = SingleId {Uid {1}},
          .to_node = SingleId {Uid {1}},
          .efficiency = stove_eff,
      },
      {
          .uid = Uid {3},
          .name = "lpg_heater",
          .from_carrier = Carrier::Lpg,
          .to_carrier = Carrier::Thermal,
          .from_node = SingleId {Uid {1}},
          .to_node = SingleId {Uid {1}},
          .efficiency = lpg_eff,
      },
  };

  Planning planning;
  planning.simulation = tf_sim_2h();
  planning.system = sys;
  CHECK(validate_planning(planning).errors.empty());

  const auto simulation = tf_sim_2h();
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 10000.0;
  popts.model_options.scale_objective = 1000.0;
  const PlanningOptionsLP options(popts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();
  const auto b1 = make_uid<Block>(1);
  double hp_in = 0.0;
  double stove_in = 0.0;
  double lpg_in = 0.0;
  for (const auto& cc : system_lp.elements<CarrierConverterLP>()) {
    const double x = sol[cc.input_cols_at(scenario, stage).at(b1)];
    if (cc.uid() == Uid {1}) {
      hp_in = x;
    } else if (cc.uid() == Uid {2}) {
      stove_in = x;
    } else {
      lpg_in = x;
    }
  }
  // Heat pump at capacity (2 MW_e → 6 MW_th); stove fills the rest
  // (4 MW_th = 1.678 t/h < 2 t/h): it is marginal; no LPG.
  CHECK(hp_in == doctest::Approx(2.0));
  CHECK(stove_in == doctest::Approx(4.0 / stove_eff));
  CHECK(lpg_in == doctest::Approx(0.0));
  // Heat-node dual = firewood price / stove yield = 41.96 $/MWh_th.
  const auto& hn = system_lp.elements<ThermalNodeLP>().front();
  CHECK(std::abs(dual[hn.balance_rows_at(scenario, stage).at(b1)])
        == doctest::Approx(100.0 / stove_eff).epsilon(1e-6));
  // Objective per block: 2 MWh_e · 60 + 1.678 t · 100.
  CHECK(li.get_obj_value()
        == doctest::Approx(2.0 * (120.0 + (100.0 * 4.0 / stove_eff))));
}

TEST_CASE("Thermal fuels: validation of references and curves")  // NOLINT
{
  Planning planning;
  planning.simulation = tf_sim_2h();
  planning.system = tf_firewood_system(100.0, 4.0, {});
  CHECK(validate_planning(planning).errors.empty());

  auto bad = planning;
  bad.system.firewood_supply_array.front().firewood_node = Uid {7};
  bad.system.firewood_demand_array.front().elastic = ElasticDemand {
      .down_shares = {0.6, 0.6},
      .down_prices = {1.0, 2.0},
  };
  bad.system.lpg_node_array = {
      {{.uid = Uid {7}, .name = "lpg7"}},
  };
  const auto r = validate_planning(bad);
  const auto has = [&](std::string_view a, std::string_view b)
  {
    return std::ranges::any_of(r.errors,
                               [&](const std::string& m)
                               { return m.contains(a) && m.contains(b); });
  };
  CHECK(has("FirewoodSupply", "LpgNode"));
  CHECK(has("FirewoodDemand", "down shares"));
}

TEST_CASE("Thermal fuels: JSON round trip")  // NOLINT
{
  constexpr std::string_view json = R"({
    "firewood_node_array": [{"uid": 1, "name": "fw"}],
    "firewood_supply_array": [{"uid": 1, "name": "s", "firewood_node": "fw",
                               "fmax": 3, "cost": 100, "volume": 500}],
    "firewood_demand_array": [{"uid": 1, "name": "d", "firewood_node": 1,
                               "load": 2, "fail_cost": 900,
                               "elastic": {"reference_price": 100,
                                           "elasticity": -0.3, "steps": 3,
                                           "max_down": 0.4}}],
    "lpg_node_array": [{"uid": 1, "name": "lpg"}],
    "lpg_supply_array": [{"uid": 1, "name": "s", "lpg_node": 1, "cost": 900}],
    "lpg_demand_array": [{"uid": 1, "name": "d", "lpg_node": 1, "load": 1,
                          "elastic": {"down_shares": [0.5],
                                      "down_prices": [1200]}}],
    "kerosene_node_array": [{"uid": 1, "name": "k"}],
    "kerosene_supply_array": [{"uid": 1, "name": "s", "kerosene_node": 1,
                               "cost": 800}],
    "kerosene_demand_array": [{"uid": 1, "name": "d", "kerosene_node": 1,
                               "load": 0.1}],
    "thermal_node_array": [{"uid": 1, "name": "h"}],
    "thermal_demand_array": [{"uid": 1, "name": "hd", "thermal_node": "h",
                              "load": 5, "sector": "residential",
                              "end_use": "space_heating",
                              "region": "los_rios"}],
    "firewood_generator_link_array": [{"uid": 1, "name": "l",
                                       "generator": 1, "firewood_node": 1,
                                       "heat_rate": 1.6}]
  })";
  const auto sys = daw::json::from_json<System>(json);
  REQUIRE(sys.firewood_demand_array.size() == 1);
  const auto& fd = sys.firewood_demand_array.front();
  const auto fe = fd.elastic.value_or(ElasticDemand {});
  CHECK(fd.elastic.has_value());
  CHECK(fe.elasticity.value_or(0.0) == doctest::Approx(-0.3));
  CHECK(fe.steps.value_or(0) == 3);
  CHECK(sys.firewood_supply_array.front().volume.value_or(0.0)
        == doctest::Approx(500.0));
  REQUIRE(sys.lpg_demand_array.size() == 1);
  CHECK(sys.lpg_demand_array.front().elastic.has_value());
  CHECK(sys.lpg_demand_array.front()
            .elastic.value_or(ElasticDemand {})
            .down_prices.size()
        == 1);
  CHECK_FALSE(sys.kerosene_demand_array.front().elastic.has_value());
  REQUIRE(sys.thermal_demand_array.size() == 1);
  CHECK(sys.thermal_demand_array.front().end_use.value_or("")
        == "space_heating");
  CHECK(sys.firewood_generator_link_array.front().heat_rate.value_or(0.0)
        == doctest::Approx(1.6));

  const auto back = daw::json::to_json(sys);
  const auto sys2 = daw::json::from_json<System>(back);
  CHECK(sys2.thermal_demand_array.front().region.value_or("") == "los_rios");
  CHECK(sys2.firewood_demand_array.front().elastic.has_value());
  CHECK(sys2.firewood_demand_array.front()
            .elastic.value_or(ElasticDemand {})
            .max_down.value_or(0.0)
        == doctest::Approx(0.4));
}
