// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Lossless verification mode (`model_options.lossless`): no element that
// converts energy may burn it at a negative price, and a charge /
// discharge or pump / turbine pair is one signed flow.
//
//   * Option: derived value, JSON, merge, cascade inheritance.
//   * Battery at −10 $/MWh: the lossy pair cycles and burns; lossless it
//     only fills the store, with one signed column and no second one.
//   * Cycling costs survive the fold (epigraph of |p|); the standing
//     (self-discharge) loss of batteries and carrier storages is off; a
//     negative cycling cost is refused.
//   * Water losses stay: reservoir annual_standing_loss and waterway
//     lossfactor give the same LP with and without the lossless mode.
//   * Rows naming one side (user constraint, converter charge source,
//     reserve, commitment of both battery commitment models, cycle limit,
//     expandable rating) are rewritten on the signed column; the pair is
//     never split again.  A source_generator battery keeps its two
//     exchanges.  `resolve_signed_flows` row by row.
//   * Pump: the load is no free sink (equality); with a twin turbine the
//     pair burns nothing, also over lossy waterways.
//   * Pump O&M envelope, pump reserve, production-factor update.
//   * Two opposite fuel routes are one signed flow (CarrierLoop fold);
//     two opposite gas compressors burn nothing; a gas pipe
//     is the same LP; a demand's lossfactor stays (no loop).  LinDistFlow:
//     test_lindistflow.cpp.
//   * Electrolyser + fuel cell, as converters and as processes; carrier
//     storage; line tcost.

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery_lp.hpp>
#include <gtopt/carrier_loop.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/diesel_route_lp.hpp>
#include <gtopt/gas_pipe_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace lossless_mode_test
{
namespace
{

using Vec = std::vector<double>;

Simulation make_sim(const Vec& durations)
{
  Simulation sim;
  for (std::size_t i = 0; i < durations.size(); ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {static_cast<int>(i) + 1},
        .duration = durations[i],
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = durations.size(),
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

/// 50 MW of load, an unlimited unit at the block price and a 10 MW /
/// 20 MWh battery with 81 % round trip.
System battery_system(const Vec& prices)
{
  return {
      .name = "lossless_bess",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = 50.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = std::vector<Vec> {prices},
                  .capacity = 1000.0,
              },
          },
      .battery_array =
          {
              {
                  .uid = Uid {1},
                  .name = "bess",
                  .bus = Uid {1},
                  .input_efficiency = 0.9,
                  .output_efficiency = 0.9,
                  .annual_standing_loss = 0.0,
                  .emin = 0.0,
                  .emax = 20.0,
                  .eini = 0.0,
                  .pmax_charge = 10.0,
                  .pmax_discharge = 10.0,
                  .capacity = 20.0,
                  .use_state_variable = true,
                  .daily_cycle = false,
              },
          },
  };
}

PlanningOptions make_opts(std::optional<bool> lossless)
{
  PlanningOptions opts;
  auto& mo = opts.model_options;
  mo.demand_fail_cost = 1.0e4;
  mo.use_single_bus = true;
  mo.scale_objective = 1.0;
  mo.battery_cost_eps = 0.0;
  mo.lossless = lossless;
  return opts;
}

struct Run
{
  double obj {0.0};
  Vec charge {};
  Vec discharge {};
  Vec fout_low {};
  Vec finp_upp {};
  Vec charge_load_upp {};  ///< upper bound of the `<bat>_dem` load columns
  Vec load {};  ///< load of demand uid 2 (the pump), when there is one
  Vec turbine {};  ///< generation of "g_turbine", negative while pumping
  std::size_t ncols {0};
  std::size_t nrows {0};
};

Run solve(System system,
          const PlanningOptions& opts,
          const Vec& durations,
          bool uniform_commitment = false)
{
  system.expand_batteries(uniform_commitment,
                          opts.model_options.battery_flow_mode);
  const PlanningOptionsLP options {opts};
  const Simulation sim = make_sim(durations);
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);
  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  Run out;
  out.obj = li.get_obj_value();
  out.ncols = static_cast<std::size_t>(li.get_numcols());
  out.nrows = static_cast<std::size_t>(li.get_numrows());
  const auto& sol = li.get_col_sol();
  const auto& scen = sys_lp.scene().scenarios().front();
  const auto& stage = sys_lp.phase().stages().front();
  const auto low = li.get_col_low();
  const auto upp = li.get_col_upp();
  for (const auto& bat : sys_lp.elements<BatteryLP>()) {
    if (bat.single_flow()) {
      for (const auto& [b, col] : bat.flow_cols_at(scen, stage)) {
        out.charge.push_back(std::max(-sol[col], 0.0));
        out.discharge.push_back(std::max(sol[col], 0.0));
      }
      continue;
    }
    const auto& finp = bat.finp_cols_at(scen, stage);
    const auto& fout = bat.fout_cols_at(scen, stage);
    for (const auto& block : stage.blocks()) {
      const auto in = finp.at(block.uid());
      const auto ex = fout.at(block.uid());
      out.charge.push_back(sol[in] + std::max(-sol[ex], 0.0));
      out.discharge.push_back(std::max(sol[ex], 0.0));
      out.fout_low.push_back(low[ex]);
      out.finp_upp.push_back(upp[in]);
    }
  }
  for (const auto& gen : sys_lp.elements<GeneratorLP>()) {
    if (gen.object().name == "g_turbine") {
      for (const auto& [b, col] : gen.generation_cols_at(scen, stage)) {
        out.turbine.push_back(sol[col]);
      }
    }
  }
  for (const auto& dem : sys_lp.elements<DemandLP>()) {
    if (dem.object().name.ends_with("_dem")) {
      for (const auto& [b, col] : dem.load_cols_at(scen, stage)) {
        out.charge_load_upp.push_back(upp[col]);
      }
    }
    if (dem.uid() == Uid {2} && dem.object().name == "pump_load") {
      for (const auto& [b, col] : dem.load_cols_at(scen, stage)) {
        out.load.push_back(sol[col]);
      }
    }
  }
  return out;
}

/// Upper and lower reservoir, a pump (2 MW per m³/s) and, with @p turbine,
/// the turbine of the same arc (1.5 MW per m³/s); 75 % round trip.  The
/// upper reservoir is full, so water pumped must come down again.
System pump_system(bool turbine)
{
  System s {
      .name = "lossless_pump",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = 50.0,
              },
              {
                  .uid = Uid {2},
                  .name = "pump_load",
                  .bus = Uid {1},
                  .lmax = 200.0,
                  .fcost = 0.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = -10.0,
                  .capacity = 1000.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_up",
              },
              {
                  .uid = Uid {2},
                  .name = "j_down",
              },
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_pump",
                  .junction_a = Uid {2},
                  .junction_b = Uid {1},
                  .fmin = 0.0,
                  .fmax = 100.0,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv_up",
                  .junction = Uid {1},
                  .spillway_capacity = 0.0,
                  .capacity = 1000.0,
                  .emin = 0.0,
                  .emax = 1000.0,
                  .eini = 1000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "rsv_down",
                  .junction = Uid {2},
                  .spillway_capacity = 0.0,
                  .capacity = 1000.0,
                  .emin = 0.0,
                  .emax = 1000.0,
                  .eini = 500.0,
              },
          },
      .pump_array =
          {
              {
                  .uid = Uid {1},
                  .name = "pump1",
                  .waterway = Uid {1},
                  .demand = Uid {2},
                  .pump_factor = 2.0,
              },
          },
  };
  if (turbine) {
    s.generator_array.push_back(Generator {
        .uid = Uid {2},
        .name = "g_turbine",
        .bus = Uid {1},
        .gcost = 0.0,
        .capacity = 1000.0,
    });
    s.waterway_array.push_back(Waterway {
        .uid = Uid {2},
        .name = "ww_turbine",
        .junction_a = Uid {1},
        .junction_b = Uid {2},
        .fmin = 0.0,
        .fmax = 100.0,
    });
    s.turbine_array.push_back(Turbine {
        .uid = Uid {1},
        .name = "turbine1",
        .waterway = Uid {2},
        .generator = Uid {2},
        .production_factor = 1.5,
    });
  }
  return s;
}

}  // namespace
}  // namespace lossless_mode_test

TEST_CASE("lossless mode: derived option value")  // NOLINT
{
  const auto of = [](const ModelOptions& mo)
  { return PlanningOptionsLP::lossless_of(mo); };

  CHECK_FALSE(of({}));
  CHECK_FALSE(of({
      .use_line_losses = false,
  }));
  CHECK_FALSE(of({
      .line_losses_override = true,
  }));
  CHECK(of({
      .use_line_losses = false,
      .line_losses_override = true,
  }));
  CHECK(of({
      .line_losses_mode = "none",
      .line_losses_override = true,
  }));
  CHECK_FALSE(of({
      .use_line_losses = true,
      .line_losses_override = true,
  }));
  // An explicit value wins both ways.
  CHECK_FALSE(of({
      .use_line_losses = false,
      .line_losses_override = true,
      .lossless = false,
  }));
  CHECK(of({
      .lossless = true,
  }));

  // `lossless = true` also forces the lines, whatever they ask for.
  PlanningOptions opts;
  opts.model_options.use_line_losses = true;
  opts.model_options.lossless = true;
  const PlanningOptionsLP lp_opts {opts};
  CHECK(lp_opts.line_losses_override());
  CHECK(PlanningOptionsLP::line_losses_mode_of(opts.model_options)
        == LineLossesMode::none);
}

TEST_CASE("lossless mode: JSON and merge")  // NOLINT
{
  const auto mo =
      daw::json::from_json<ModelOptions>(std::string {R"({"lossless": true})"});
  CHECK(mo.lossless.value_or(false));
  CHECK(mo.has_any());
  CHECK(daw::json::to_json(mo).contains("lossless"));

  ModelOptions base;
  base.lossless = false;
  base.merge(ModelOptions {
      .lossless = true,
  });
  CHECK(base.lossless.value_or(false));
}

TEST_CASE(  // NOLINT
    "lossless mode: a cascade level that asks for losses drops it")
{
  ModelOptions inherited;
  inherited.lossless = true;

  const std::optional<ModelOptions> lossy {ModelOptions {
      .use_line_losses = true,
  }};
  ModelOptions merged = inherited;
  merged.merge(ModelOptions {*lossy});
  CHECK_FALSE(
      resolve_inherited_line_loss_mode(lossy, merged).lossless.has_value());

  // A level that says nothing about losses keeps it, and so does one that
  // names `lossless` itself.
  const std::optional<ModelOptions> silent {ModelOptions {}};
  CHECK(resolve_inherited_line_loss_mode(silent, inherited)
            .lossless.value_or(false));
  const std::optional<ModelOptions> both {ModelOptions {
      .use_line_losses = true,
      .lossless = true,
  }};
  CHECK(resolve_inherited_line_loss_mode(both, *both).lossless.value_or(false));
}

TEST_CASE("lossless mode: battery burns nothing at a negative price")
// NOLINT
{
  using namespace lossless_mode_test;
  const auto system = battery_system({-10.0});

  // Lossy pair: charge c and discharge d at the same time.  The converter
  // shares its 10 MW (c + d = 10) and the battery ends full
  // (0.9·c − d/0.9 = 5 MW): c = (5 + 10/0.9) / (0.9 + 1/0.9), so the bus
  // loses 4·(c − d) = 24.1 MWh for 20 MWh stored.
  const double c = (5.0 + (10.0 / 0.9)) / (0.9 + (1.0 / 0.9));
  const double d = 10.0 - c;
  const auto lossy = solve(system, make_opts(std::nullopt), {4.0});
  CHECK(lossy.obj == doctest::Approx(-10.0 * 4.0 * (50.0 + c - d)));
  CHECK(lossy.charge.at(0) == doctest::Approx(c));
  CHECK(lossy.discharge.at(0) == doctest::Approx(d));

  // Lossless: 5 MW for 4 h fill the 20 MWh, one signed column.
  const auto clean = solve(system, make_opts(true), {4.0});
  CHECK(clean.obj == doctest::Approx(-10.0 * 4.0 * 55.0));
  CHECK(clean.charge.at(0) == doctest::Approx(5.0));
  CHECK(clean.discharge.at(0) == doctest::Approx(0.0));
  CHECK(clean.fout_low.at(0) == doctest::Approx(-10.0));
  CHECK(clean.finp_upp.at(0) == doctest::Approx(0.0));

  // `--no-line-losses` implies it; `lossless = false` opts out.
  auto opts = make_opts(std::nullopt);
  opts.model_options.use_line_losses = false;
  opts.model_options.line_losses_override = true;
  CHECK(solve(system, opts, {4.0}).obj == doctest::Approx(clean.obj));
  opts.model_options.lossless = false;
  CHECK(solve(system, opts, {4.0}).obj == doctest::Approx(lossy.obj));
}

TEST_CASE("lossless mode: single-flow battery needs no spill")  // NOLINT
{
  using namespace lossless_mode_test;
  auto opts = make_opts(true);
  opts.model_options.battery_flow_mode = "single";
  const auto run = solve(battery_system({-10.0}), opts, {4.0});
  // Without losses the balance is one equality: no energy thrown away.
  CHECK(run.obj == doctest::Approx(-10.0 * 4.0 * 55.0));
  CHECK(run.charge.at(0) == doctest::Approx(5.0));
}

TEST_CASE("lossless mode: the battery standing loss is off")  // NOLINT
{
  using namespace lossless_mode_test;
  auto system = battery_system({30.0});
  auto& bess = system.battery_array.front();
  bess.eini = 20.0;
  bess.output_efficiency = 1.0;
  const auto tight = solve(system, make_opts(true), {4.0});
  CHECK(tight.obj == doctest::Approx(30.0 * 180.0));
  // 10 % per hour: lossless, the 20 MWh survive the 4 h block.
  bess.annual_standing_loss = 876.0;
  const auto leaky = solve(system, make_opts(true), {4.0});
  CHECK(leaky.obj == doctest::Approx(tight.obj));
  // Without the lossless mode 4 h leave 12 of the 20 MWh.
  const auto lossy = solve(system, make_opts(std::nullopt), {4.0});
  CHECK(lossy.obj == doctest::Approx(30.0 * 188.0));
  auto lossy_opts = make_opts(false);
  CHECK(solve(system, lossy_opts, {4.0}).obj == doctest::Approx(30.0 * 188.0));

  // The planning-wide default (`battery_annual_standing_loss`) of a
  // battery without its own value is off too.
  bess.annual_standing_loss.reset();
  auto dflt = make_opts(true);
  dflt.model_options.battery_annual_standing_loss = 876.0;
  CHECK(solve(system, dflt, {4.0}).obj == doctest::Approx(tight.obj));
  lossy_opts.model_options.battery_annual_standing_loss = 876.0;
  CHECK(solve(system, lossy_opts, {4.0}).obj == doctest::Approx(30.0 * 188.0));
}

TEST_CASE("lossless mode: cycling costs survive the signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  auto system = battery_system({10.0, 50.0});
  auto& bess = system.battery_array.front();
  bess.charge_cost = 1.0;
  bess.discharge_cost = 2.0;
  // 20 MWh bought at 10 + 1, sold at 50 − 2 [$/MWh].
  const double expected = (10.0 * 200.0) + (50.0 * 200.0)
      + (20.0 * (10.0 + 1.0)) - (20.0 * (50.0 - 2.0));
  const auto run = solve(system, make_opts(true), {4.0, 4.0});
  CHECK(run.obj == doctest::Approx(expected));
  CHECK(run.charge.at(0) == doctest::Approx(5.0));
  CHECK(run.discharge.at(1) == doctest::Approx(5.0));
  CHECK(run.fout_low.at(0) == doctest::Approx(-10.0));

  // Costs above the spread: no cycle at all.
  auto dear = battery_system({10.0, 50.0});
  dear.battery_array.front().charge_cost = 25.0;
  dear.battery_array.front().discharge_cost = 25.0;
  const auto idle = solve(dear, make_opts(true), {4.0, 4.0});
  CHECK(idle.obj == doctest::Approx((10.0 * 200.0) + (50.0 * 200.0)));
}

TEST_CASE("lossless mode: the cycling cost is an envelope")  // NOLINT
{
  using namespace lossless_mode_test;
  // Negative price in two of four blocks: one direction per block, and the
  // objective pays the cost on |p| exactly.
  const Vec prices {-10.0, 20.0, -10.0, 20.0};
  const Vec hours {1.0, 1.0, 1.0, 1.0};
  auto system = battery_system(prices);
  system.battery_array.front().charge_cost = 1.0;
  system.battery_array.front().discharge_cost = 1.0;
  const auto run = solve(system, make_opts(true), hours);
  double obj = 0.0;
  for (std::size_t b = 0; b < prices.size(); ++b) {
    const double c = run.charge.at(b);
    const double d = run.discharge.at(b);
    CHECK(std::min(c, d) == doctest::Approx(0.0));
    obj += (prices[b] * (50.0 + c - d)) + c + d;
  }
  CHECK(run.obj == doctest::Approx(obj));
  CHECK(run.charge.at(0) == doctest::Approx(10.0));
  CHECK(run.discharge.at(1) == doctest::Approx(10.0));

  // Flat price: no zig-zag with a cost.
  auto flat = battery_system({20.0, 20.0, 20.0, 20.0});
  flat.battery_array.front().charge_cost = 0.1;
  flat.battery_array.front().discharge_cost = 0.1;
  const auto still = solve(flat, make_opts(true), hours);
  for (std::size_t b = 0; b < hours.size(); ++b) {
    CHECK(still.charge.at(b) == doctest::Approx(0.0));
    CHECK(still.discharge.at(b) == doctest::Approx(0.0));
  }

  // No cost, no envelope: the cost adds one column and two rows per block.
  auto zero = battery_system(prices);
  zero.battery_array.front().charge_cost = 0.0;
  zero.battery_array.front().discharge_cost = 0.0;
  const auto none = solve(zero, make_opts(true), hours);
  CHECK(run.ncols == none.ncols + hours.size());
  CHECK(run.nrows == none.nrows + (2 * hours.size()));
}

TEST_CASE("lossless mode: a negative cycling cost is refused")  // NOLINT
{
  using namespace lossless_mode_test;
  Planning planning;
  planning.system = battery_system({10.0});
  planning.options = make_opts(true);
  planning.system.battery_array.front().charge_cost = -1.0;
  const auto names_cost = [](const ValidationResult& r)
  {
    return std::ranges::any_of(
        r.errors,
        [](const std::string& e)
        { return e.contains("charge_cost must be >= 0"); });
  };
  CHECK(names_cost(validate_planning(planning)));
  planning.options.model_options.lossless = false;
  CHECK_FALSE(names_cost(validate_planning(planning)));
}

TEST_CASE("lossless mode: a user constraint on one side")  // NOLINT
{
  using namespace lossless_mode_test;
  auto system = battery_system({-10.0});
  // Charge at most 4 MW, stated on the battery's charge column.
  system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "charge_cap",
          .expression = "battery('bess').charge <= 4",
      },
  };
  const auto run = solve(system, make_opts(true), {4.0});
  CHECK(run.fout_low.at(0) == doctest::Approx(-10.0));
  CHECK(run.finp_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge.at(0) == doctest::Approx(4.0));
  CHECK(run.discharge.at(0) == doctest::Approx(0.0));
  CHECK(run.obj == doctest::Approx(-10.0 * 4.0 * 54.0));

  // A floor on the discharge fixes the direction.
  auto floor = battery_system({30.0});
  floor.battery_array.front().eini = 20.0;
  floor.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "discharge_floor",
          .expression = "battery('bess').discharge >= 3",
      },
  };
  const auto out = solve(floor, make_opts(true), {1.0});
  CHECK(out.charge.at(0) == doctest::Approx(0.0));
  CHECK(out.discharge.at(0) == doctest::Approx(10.0));
}

TEST_CASE("lossless mode: reserve on the signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  // Charging 5 MW, the battery can stop and discharge: 5 + 10 = 15 MW up.
  auto system = battery_system({-10.0});
  system.reserve_zone_array = {
      {
          .uid = Uid {1},
          .name = "up",
          .urreq = 15.0,
          .urcost = 1000.0,
      },
  };
  system.reserve_provision_array = {
      {
          .uid = Uid {1},
          .name = "bess_up",
          .generator = Name {"bess_gen"},
          .reserve_zones = {SingleId {Uid {1}}},
          .urmax = 100.0,
      },
  };
  const auto met = solve(system, make_opts(true), {4.0});
  CHECK(met.finp_upp.at(0) == doctest::Approx(0.0));
  CHECK(met.charge.at(0) == doctest::Approx(5.0));
  CHECK(met.obj == doctest::Approx(-10.0 * 4.0 * 55.0));

  // One MW more has no source: 1 MW short, at the shortage cost.
  system.reserve_zone_array.front().urreq = 16.0;
  const auto shortfall = solve(system, make_opts(true), {4.0});
  CHECK(shortfall.obj > met.obj + 100.0);
}

TEST_CASE("lossless mode: battery commitment on the signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  auto system = battery_system({10.0, 50.0});
  auto& bess = system.battery_array.front();
  bess.commitment = true;
  bess.pmin_discharge = 4.0;
  bess.pmin_charge = 4.0;
  const auto run = solve(system, make_opts(true), {4.0, 4.0});
  CHECK(run.finp_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge.at(0) == doctest::Approx(5.0));
  CHECK(run.discharge.at(1) == doctest::Approx(5.0));
  CHECK(run.obj == doctest::Approx(12000.0 - (20.0 * 40.0)));

  // 1 MWh of room in 4 h is below the 4 MW floor: the battery stays idle.
  auto full = battery_system({-10.0});
  full.battery_array.front().eini = 19.0;
  full.battery_array.front().commitment = true;
  full.battery_array.front().pmin_charge = 4.0;
  const auto idle = solve(full, make_opts(true), {4.0});
  CHECK(idle.charge.at(0) == doctest::Approx(0.0));
  CHECK(idle.discharge.at(0) == doctest::Approx(0.0));
  CHECK(idle.obj == doctest::Approx(-10.0 * 4.0 * 50.0));
}

TEST_CASE("lossless mode: cycle limit on the signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  // Half a cycle of 20 MWh: 10 MWh discharged, whatever is charged.
  auto system = battery_system({10.0, 50.0});
  system.battery_array.front().max_cycles_day = 0.5;
  const auto run = solve(system, make_opts(true), {4.0, 4.0});
  CHECK(run.discharge.at(1) == doctest::Approx(2.5));
  CHECK(run.obj == doctest::Approx(12000.0 - (10.0 * 40.0)));
}

TEST_CASE("lossless mode: expandable battery is one signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  auto system = battery_system({-10.0});
  auto& bess = system.battery_array.front();
  bess.power_expcap = 4.0;
  bess.power_expmod = 1.0;
  bess.power_capmax = 4.0;
  bess.power_annual_capcost = 0.0;
  // 4 MW built: 4 MW charged, not 4 in and 4 out.
  const auto run = solve(system, make_opts(true), {4.0});
  CHECK(run.finp_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge.at(0) == doctest::Approx(4.0));
  CHECK(run.obj == doctest::Approx(-10.0 * 4.0 * 54.0));
}

TEST_CASE("lossless mode: one signed flow in every block")  // NOLINT
{
  using namespace lossless_mode_test;
  // Same-bus battery: in every block the charge side (battery `finp` and
  // the `bess_dem` load) is closed and the discharge side runs over
  // [−Pc, Pd].  Lossy, both sides stay open and non-negative.
  const Vec hours {1.0, 1.0, 1.0};
  const auto system = battery_system({-10.0, 20.0, -10.0});
  const auto clean = solve(system, make_opts(true), hours);
  const auto lossy = solve(system, make_opts(false), hours);
  REQUIRE(clean.fout_low.size() == hours.size());
  REQUIRE(clean.charge_load_upp.size() == hours.size());
  REQUIRE(lossy.charge_load_upp.size() == hours.size());
  for (std::size_t b = 0; b < hours.size(); ++b) {
    CHECK(clean.fout_low.at(b) == doctest::Approx(-10.0));
    CHECK(clean.finp_upp.at(b) == doctest::Approx(0.0));
    CHECK(clean.charge_load_upp.at(b) == doctest::Approx(0.0));
    CHECK(std::min(clean.charge.at(b), clean.discharge.at(b))
          == doctest::Approx(0.0));
    CHECK(lossy.fout_low.at(b) == doctest::Approx(0.0));
    CHECK(lossy.finp_upp.at(b) > 0.0);
    CHECK(lossy.charge_load_upp.at(b) > 0.0);
  }
}

TEST_CASE("lossless mode: converter charge-source row on the signed flow")
// NOLINT
{
  using namespace lossless_mode_test;
  // plp2gtopt co-located charge source: the battery charges only from
  // `src` (3 MW, cheaper than g1).  The row names the closed `bess_dem`
  // load and becomes p ≥ −src on the signed flow.
  auto system = battery_system({-10.0});
  system.generator_array.push_back(Generator {
      .uid = Uid {2},
      .name = "src",
      .bus = Uid {1},
      .gcost = -20.0,
      .capacity = 3.0,
  });
  system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "bess_charge_source",
          .expression =
              "demand('bess_dem').load - generator('src').generation <= 0",
      },
  };
  const auto run = solve(system, make_opts(true), {4.0});
  CHECK(run.finp_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge_load_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge.at(0) == doctest::Approx(3.0));
  CHECK(run.discharge.at(0) == doctest::Approx(0.0));
  CHECK(run.obj == doctest::Approx(4.0 * ((-10.0 * 50.0) - (20.0 * 3.0))));
}

TEST_CASE("lossless mode: battery mode Commitments on the signed flow")
// NOLINT
{
  using namespace lossless_mode_test;
  // `battery_commitment_model = commitment`: the floors live in the two
  // mode Commitments of `bess_gen` / `bess_dem`, not in the converter.
  auto system = battery_system({10.0, 50.0});
  auto& bess = system.battery_array.front();
  bess.commitment = true;
  bess.pmin_discharge = 4.0;
  bess.pmin_charge = 4.0;
  const auto run =
      solve(system, make_opts(true), {4.0, 4.0}, /*uniform_commitment=*/true);
  CHECK(run.finp_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge_load_upp.at(0) == doctest::Approx(0.0));
  CHECK(run.charge.at(0) == doctest::Approx(5.0));
  CHECK(run.discharge.at(1) == doctest::Approx(5.0));
  CHECK(run.obj == doctest::Approx(12000.0 - (20.0 * 40.0)));

  // 1 MWh of room in 4 h is below the 4 MW charge floor: idle.
  auto full = battery_system({-10.0});
  full.battery_array.front().eini = 19.0;
  full.battery_array.front().commitment = true;
  full.battery_array.front().pmin_charge = 4.0;
  const auto idle =
      solve(full, make_opts(true), {4.0}, /*uniform_commitment=*/true);
  CHECK(idle.charge.at(0) == doctest::Approx(0.0));
  CHECK(idle.discharge.at(0) == doctest::Approx(0.0));
  CHECK(idle.obj == doctest::Approx(-10.0 * 4.0 * 50.0));
}

TEST_CASE("lossless mode: source_generator battery keeps two exchanges")
// NOLINT
{
  using namespace lossless_mode_test;
  // Charged from its own plant on the internal bus, discharged on b1: two
  // different exchanges, kept as two columns (at 100 % they burn nothing).
  auto system = battery_system({-10.0});
  system.generator_array.push_back(Generator {
      .uid = Uid {2},
      .name = "src",
      .bus = Uid {1},
      .gcost = -20.0,
      .capacity = 3.0,
  });
  system.battery_array.front().source_generator = Name {"src"};
  auto opts = make_opts(true);
  opts.model_options.use_single_bus = false;
  opts.model_options.use_kirchhoff = false;
  const auto run = solve(system, opts, {4.0});
  CHECK(run.fout_low.at(0) == doctest::Approx(0.0));
  CHECK(run.finp_upp.at(0) > 0.0);
  CHECK(run.charge_load_upp.at(0) > 0.0);
  // The plant's 3 MW go into the store (12 MWh), none is lost.
  CHECK(run.charge.at(0) == doctest::Approx(3.0));
  CHECK(run.discharge.at(0) == doctest::Approx(0.0));
  CHECK(run.obj == doctest::Approx(4.0 * ((-10.0 * 50.0) - (20.0 * 3.0))));
}

namespace lossless_rewrite_test
{
namespace
{

/// p = `flow` in [−6, 10]; `closed` is its opposite side; `other` is any
/// third column (a reserve, a thermal unit) and `status` a [0, 1] integer.
struct Fixture
{
  LinearProblem lp {"signed"};
  ColIndex flow {add(-6.0, 10.0)};
  ColIndex closed {add(0.0, 0.0)};
  ColIndex other {add(0.0, 100.0)};
  ColIndex status {add(0.0, 1.0, /*integer=*/true)};

  ColIndex add(double low, double upp, bool integer = false)
  {
    return lp.add_col(SparseCol {
        .lowb = low,
        .uppb = upp,
        .is_integer = integer,
    });
  }

  void pair(std::optional<ColIndex> capacity = std::nullopt)
  {
    lp.add_signed_flow({
        .flow = flow,
        .closed = closed,
        .capacity_col = capacity,
        .labels =
            {
                .class_name = "Test",
                .uid = Uid {1},
                .context = make_block_context(make_uid<Scenario>(0),
                                              make_uid<Stage>(1),
                                              make_uid<Block>(1)),
            },
    });
  }
};

using Terms = std::vector<std::pair<ColIndex, double>>;

RowIndex add_row(Fixture& f, const Terms& terms, double low, double upp)
{
  SparseRow row;
  for (const auto& [col, coeff] : terms) {
    row[col] = coeff;
  }
  return f.lp.add_row(std::move(row.bound(low, upp)));
}

constexpr double inf = LinearProblem::DblMax;

}  // namespace
}  // namespace lossless_rewrite_test

TEST_CASE("resolve_signed_flows: balances and equalities")  // NOLINT
{
  using namespace lossless_rewrite_test;
  Fixture f;
  f.pair();
  const auto balance =
      add_row(f, {{f.flow, 1.0}, {f.closed, -1.0}, {f.other, 1.0}}, 5.0, 5.0);
  const auto load_side =
      add_row(f, {{f.closed, 2.0}, {f.other, 1.0}}, 0.0, 0.0);
  CHECK(resolve_signed_flows(f.lp).empty());
  CHECK(f.lp.get_coeff(balance, f.flow) == doctest::Approx(1.0));
  CHECK(f.lp.get_coeff(balance, f.closed) == doctest::Approx(0.0));
  CHECK(f.lp.row_at(balance).lowb == doctest::Approx(5.0));
  CHECK(f.lp.get_coeff(load_side, f.flow) == doctest::Approx(-2.0));
  CHECK(f.lp.get_coeff(load_side, f.closed) == doctest::Approx(0.0));
}

TEST_CASE("resolve_signed_flows: limits on one side")  // NOLINT
{
  using namespace lossless_rewrite_test;
  Fixture f;
  f.pair();
  // g + r ≤ 10  →  p + r ≤ 10;  d + r ≤ 6  →  −p + r ≤ 6.
  const auto up = add_row(f, {{f.flow, 1.0}, {f.other, 1.0}}, -inf, 10.0);
  const auto down = add_row(f, {{f.closed, 1.0}, {f.other, 1.0}}, -inf, 6.0);
  // g − r ≥ 0  →  p − r ≥ −6;  d − r ≥ 0  →  −p − r ≥ −10.
  const auto low_g = add_row(f, {{f.flow, 1.0}, {f.other, -1.0}}, 0.0, inf);
  const auto low_d = add_row(f, {{f.closed, 1.0}, {f.other, -1.0}}, 0.0, inf);
  // g ≥ 3 on its own  →  p ≥ 3.
  const auto floor = add_row(f, {{f.flow, 1.0}}, 3.0, inf);
  const auto ncols = f.lp.get_numcols();
  const auto relaxed = resolve_signed_flows(f.lp);
  REQUIRE(relaxed.size() == 1);
  CHECK(relaxed.begin()->second == 2);

  CHECK(f.lp.get_coeff(up, f.flow) == doctest::Approx(1.0));
  CHECK(f.lp.row_at(up).uppb == doctest::Approx(10.0));
  CHECK(f.lp.get_coeff(down, f.flow) == doctest::Approx(-1.0));
  CHECK(f.lp.row_at(down).uppb == doctest::Approx(6.0));
  CHECK(f.lp.get_coeff(low_g, f.flow) == doctest::Approx(1.0));
  CHECK(f.lp.row_at(low_g).lowb == doctest::Approx(-6.0));
  CHECK(f.lp.get_coeff(low_d, f.flow) == doctest::Approx(-1.0));
  CHECK(f.lp.row_at(low_d).lowb == doctest::Approx(-10.0));
  CHECK(f.lp.get_coeff(floor, f.flow) == doctest::Approx(1.0));
  CHECK(f.lp.row_at(floor).lowb == doctest::Approx(3.0));
  // No auxiliary column was needed.
  CHECK(f.lp.get_numcols() == ncols);
}

TEST_CASE("resolve_signed_flows: a status gates the lower limit")  // NOLINT
{
  using namespace lossless_rewrite_test;
  Fixture f;
  f.pair();
  // g ≥ 4·u  →  p ≥ 4·u − 6·(1 − u) = 10·u − 6.
  const auto row = add_row(f, {{f.flow, 1.0}, {f.status, -4.0}}, 0.0, inf);
  std::ignore = resolve_signed_flows(f.lp);
  CHECK(f.lp.get_coeff(row, f.flow) == doctest::Approx(1.0));
  CHECK(f.lp.get_coeff(row, f.status) == doctest::Approx(-10.0));
  CHECK(f.lp.row_at(row).lowb == doctest::Approx(-6.0));
}

TEST_CASE("resolve_signed_flows: expandable rating")  // NOLINT
{
  using namespace lossless_rewrite_test;
  Fixture f;
  const auto capacity = f.add(0.0, 10.0);
  f.pair(capacity);
  // g − r ≥ 0  →  p − r + C ≥ 0: nothing built, nothing offered.
  const auto row = add_row(f, {{f.flow, 1.0}, {f.other, -1.0}}, 0.0, inf);
  std::ignore = resolve_signed_flows(f.lp);
  CHECK(f.lp.get_coeff(row, capacity) == doctest::Approx(1.0));
  CHECK(f.lp.row_at(row).lowb == doctest::Approx(0.0));
}

TEST_CASE("resolve_signed_flows: sums of sides use an envelope")  // NOLINT
{
  using namespace lossless_rewrite_test;
  Fixture f;
  f.pair();
  // g + d ≤ 5 is |p| ≤ 5: −p + 2·z ≤ 5 with z ≥ p, z ≥ 0.
  const auto both = add_row(f, {{f.flow, 1.0}, {f.closed, 1.0}}, -inf, 5.0);
  const auto marked = add_row(f, {{f.flow, 1.0}}, -7.0, inf);
  f.lp.mark_signed_row(marked);
  const auto z = ColIndex {f.lp.get_numcols()};
  const auto zrow = RowIndex {f.lp.get_numrows()};
  CHECK(resolve_signed_flows(f.lp).empty());
  REQUIRE(f.lp.get_numcols() == static_cast<Index>(z) + 1);
  CHECK(f.lp.col_at(z).lowb == doctest::Approx(0.0));
  CHECK(f.lp.col_at(z).cost == doctest::Approx(0.0));
  CHECK(f.lp.get_coeff(both, f.flow) == doctest::Approx(-1.0));
  CHECK(f.lp.get_coeff(both, z) == doctest::Approx(2.0));
  CHECK(f.lp.get_coeff(zrow, z) == doctest::Approx(1.0));
  CHECK(f.lp.get_coeff(zrow, f.flow) == doctest::Approx(-1.0));
  CHECK(f.lp.row_at(marked).lowb == doctest::Approx(-7.0));
}

TEST_CASE("signed_flow_bounds")  // NOLINT
{
  const auto is = [](std::pair<double, double> got, double low, double upp)
  {
    CHECK(got.first == doctest::Approx(low));
    CHECK(got.second == doctest::Approx(upp));
  };
  is(signed_flow_bounds(0.0, 10.0, 0.0, 6.0), -6.0, 10.0);
  is(signed_flow_bounds(2.0, 10.0, 0.0, 6.0), 2.0, 10.0);
  is(signed_flow_bounds(0.0, 10.0, 3.0, 6.0), -6.0, -3.0);
  is(signed_flow_bounds(2.0, 10.0, 3.0, 6.0), -4.0, 7.0);
}

TEST_CASE("carrier_loop_solution splits a signed column")  // NOLINT
{
  const std::tuple key {make_uid<Scenario>(0), make_uid<Stage>(1)};
  STBIndexHolder<ColIndex> cols;
  cols[key][make_uid<Block>(1)] = ColIndex {1};
  STBIndexHolder<CarrierLoopFold> folds;
  folds[key][make_uid<Block>(1)] = {
      .lead = ColIndex {0},
      .ratio = 0.7,
  };
  // The lead runs at −10: the folded conversion draws 7.
  const auto primal = [](ColIndex c)
  { return c == ColIndex {0} ? -10.0 : 0.0; };
  const auto sol = carrier_loop_solution(primal, cols, folds);
  CHECK(sol.at(key).at(make_uid<Block>(1)) == doctest::Approx(7.0));
}

namespace lossless_carrier_test
{
namespace
{

using lossless_mode_test::Vec;

/// 50 MW of load, a unit at −10 $/MWh and an electrolyser (η = 0.7)
/// feeding a hydrogen node.
System hydrogen_system()
{
  System s;
  s.name = "lossless_h2";
  s.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  s.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .lmax = 50.0,
      },
  };
  s.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = -10.0,
          .capacity = 1000.0,
      },
  };
  s.hydrogen_node_array = {
      {
          {
              .uid = Uid {11},
              .name = "h2",
          },
      },
  };
  return s;
}

void add_electrolyser(System& s)
{
  s.carrier_converter_array.push_back(CarrierConverter {
      .uid = Uid {1},
      .name = "electrolyser",
      .from_carrier = Carrier::Electric,
      .to_carrier = Carrier::Hydrogen,
      .from_node = SingleId {Uid {1}},
      .to_node = SingleId {Uid {11}},
      .efficiency = 0.7,
      .capacity = 100.0,
  });
}

CarrierProcess process(Uid uid,
                       std::string name,
                       std::pair<Carrier, Uid> from,
                       std::pair<Carrier, Uid> to,
                       double ratio)
{
  return {
      .uid = uid,
      .name = std::move(name),
      .inputs =
          {
              {
                  .node_carrier = from.first,
                  .node = SingleId {from.second},
                  .ratio = 1.0,
              },
          },
      .outputs =
          {
              {
                  .node_carrier = to.first,
                  .node = SingleId {to.second},
                  .ratio = ratio,
              },
          },
      .capacity = 100.0,
  };
}

}  // namespace
}  // namespace lossless_carrier_test

TEST_CASE("lossless mode: electrolyser + fuel cell burn nothing")  // NOLINT
{
  using namespace lossless_mode_test;
  using namespace lossless_carrier_test;
  auto system = hydrogen_system();
  add_electrolyser(system);
  system.carrier_converter_array.push_back(CarrierConverter {
      .uid = Uid {2},
      .name = "fuel_cell",
      .from_carrier = Carrier::Hydrogen,
      .to_carrier = Carrier::Electric,
      .from_node = SingleId {Uid {11}},
      .to_node = SingleId {Uid {1}},
      .efficiency = 0.6,
      .capacity = 100.0,
  });
  // Lossy: 100 MW in, 42 MW back.
  const auto lossy = solve(system, make_opts(std::nullopt), {1.0});
  CHECK(lossy.obj == doctest::Approx(-10.0 * 108.0));
  const auto clean = solve(system, make_opts(true), {1.0});
  CHECK(clean.obj == doctest::Approx(-10.0 * 50.0));

  // A limit on the fuel cell's own column: still one signed flow.
  system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "fc_cap",
          .expression = "carrier_converter('fuel_cell').input <= 5",
      },
  };
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 50.0));
}

TEST_CASE("lossless mode: opposite carrier processes burn nothing")  // NOLINT
{
  using namespace lossless_mode_test;
  using namespace lossless_carrier_test;
  const std::pair bus {Carrier::Electric, Uid {1}};
  const std::pair h2 {Carrier::Hydrogen, Uid {11}};
  auto system = hydrogen_system();
  system.carrier_process_array = {
      process(Uid {1}, "p2g", bus, h2, 0.7),
      process(Uid {2}, "g2p", h2, bus, 0.6),
  };
  CHECK(solve(system, make_opts(std::nullopt), {1.0}).obj
        == doctest::Approx(-10.0 * 108.0));
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 50.0));

  // A converter one way and a process back: the process returns it all.
  auto mixed = hydrogen_system();
  add_electrolyser(mixed);
  mixed.carrier_process_array = {
      process(Uid {2}, "g2p", h2, bus, 0.6),
  };
  CHECK(solve(mixed, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 50.0));
}

TEST_CASE("lossless mode: carrier storage is one signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  using namespace lossless_carrier_test;
  auto system = hydrogen_system();
  add_electrolyser(system);
  system.hydrogen_storage_array = {
      {
          .uid = Uid {1},
          .name = "cavern",
          .hydrogen_node = SingleId {Uid {11}},
          .input_efficiency = 0.9,
          .output_efficiency = 0.9,
          .emin = 0.0,
          .emax = 35.0,
          .eini = 0.0,
          .capacity = 35.0,
          .use_state_variable = true,
          .daily_cycle = false,
      },
  };
  // 35 MWh of hydrogen take 50 MWh of electricity; cycling burns none.
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 100.0));
  // Lossy, charge and discharge at once burn more.
  CHECK(solve(system, make_opts(std::nullopt), {1.0}).obj < -10.0 * 105.0);

  system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "fill",
          .expression = "hydrogen_storage('cavern').charge <= 14",
      },
  };
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 70.0));
}

TEST_CASE("line tcost on one signed flow")  // NOLINT
{
  using namespace lossless_mode_test;
  // The unit is at the far end: the flow runs against the line.
  System system {
      .name = "tcost",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "a",
              },
              {
                  .uid = Uid {2},
                  .name = "b",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = 50.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {2},
                  .gcost = 10.0,
                  .capacity = 1000.0,
              },
          },
      .line_array =
          {
              {
                  .uid = Uid {1},
                  .name = "l1",
                  .bus_a = Uid {1},
                  .bus_b = Uid {2},
                  .tmax_ba = 100.0,
                  .tmax_ab = 100.0,
                  .tcost = 2.0,
              },
          },
  };
  auto opts = make_opts(false);
  opts.model_options.use_single_bus = false;
  opts.model_options.use_kirchhoff = false;
  opts.model_options.line_losses_mode = "none";
  // Used to be a credit for the reverse flow: 10·50 − 2·50.
  CHECK(solve(system, opts, {1.0}).obj == doctest::Approx(600.0));
  // Same envelope, one column and two rows, in lossless mode; none at zero
  // cost.
  opts.model_options.lossless = true;
  const auto priced = solve(system, opts, {1.0});
  CHECK(priced.obj == doctest::Approx(600.0));
  auto free = system;
  free.line_array.front().tcost = 0.0;
  const auto zero = solve(free, opts, {1.0});
  free.line_array.front().tcost = {};
  const auto unset = solve(free, opts, {1.0});
  CHECK(zero.obj == doctest::Approx(500.0));
  CHECK(zero.ncols == unset.ncols);
  CHECK(zero.nrows == unset.nrows);
  CHECK(priced.ncols == unset.ncols + 1);
  CHECK(priced.nrows == unset.nrows + 2);

  // Two lines in parallel: no circulation for profit.
  auto loop = system;
  loop.line_array.push_back(loop.line_array.front());
  loop.line_array.back().uid = Uid {2};
  loop.line_array.back().name = "l2";
  loop.line_array.back().bus_a = Uid {2};
  loop.line_array.back().bus_b = Uid {1};
  opts.model_options.lossless = false;
  CHECK(solve(loop, opts, {1.0}).obj == doctest::Approx(600.0));
}

TEST_CASE("pump: the load is not a free sink of power")  // NOLINT
{
  using namespace lossless_mode_test;
  // Upper reservoir full and no turbine: no water can be pumped, so the
  // pump takes nothing however negative the price is.
  const auto run =
      solve(pump_system(/*turbine=*/false), make_opts(std::nullopt), {1.0});
  REQUIRE(run.load.size() == 1);
  CHECK(run.load.at(0) == doctest::Approx(0.0));
  CHECK(run.obj == doctest::Approx(-10.0 * 50.0));
}

TEST_CASE("lossless mode: pump and turbine burn nothing")  // NOLINT
{
  using namespace lossless_mode_test;
  // Lossy: 100 m³/s round the loop burn 200 − 150 = 50 MW.
  const auto lossy =
      solve(pump_system(/*turbine=*/true), make_opts(std::nullopt), {1.0});
  CHECK(lossy.obj == doctest::Approx(-10.0 * 100.0));

  const auto clean =
      solve(pump_system(/*turbine=*/true), make_opts(true), {1.0});
  CHECK(clean.obj == doctest::Approx(-10.0 * 50.0));
  CHECK(clean.load.at(0) == doctest::Approx(0.0));

  // A user constraint on the pump load is rewritten on the one flow.
  auto constrained = pump_system(/*turbine=*/true);
  constrained.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "pump_cap",
          .expression = "demand('pump_load').load <= 100",
      },
  };
  const auto pair = solve(constrained, make_opts(true), {1.0});
  CHECK(pair.obj == doctest::Approx(-10.0 * 50.0));
  CHECK(pair.load.at(0) == doctest::Approx(0.0));
}

TEST_CASE("lossless mode: pump over lossy waterways makes no water")
// NOLINT
{
  using namespace lossless_mode_test;
  // At a positive price, with the upper reservoir empty, water could only
  // come from the credit of the reversed flow.
  auto system = pump_system(/*turbine=*/true);
  system.generator_array.front().gcost = 10.0;
  system.reservoir_array.front().eini = 0.0;
  for (auto& ww : system.waterway_array) {
    ww.lossfactor = 0.1;
  }
  const auto run = solve(system, make_opts(true), {1.0, 1.0});
  CHECK(run.obj == doctest::Approx(10.0 * 100.0));
}

TEST_CASE("lossless mode: pump without a turbine is 100 % efficient")
// NOLINT
{
  using namespace lossless_mode_test;
  auto system = pump_system(/*turbine=*/false);
  system.reservoir_array.front().eini = 0.0;
  auto& pump = system.pump_array.front();
  pump.efficiency = 0.5;
  pump.capacity = 10.0;
  // 10 m³/s at 2 MW per m³/s: 40 MW lossy, 20 MW lossless.
  CHECK(solve(system, make_opts(std::nullopt), {1.0}).obj
        == doctest::Approx(-10.0 * 90.0));
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 70.0));
}

TEST_CASE("lossless mode: pump and turbine on two buses")  // NOLINT
{
  using namespace lossless_mode_test;
  // Two exchanges, two columns, one rate: the loop burns nothing.
  auto system = pump_system(/*turbine=*/true);
  system.bus_array.push_back(Bus {
      .uid = Uid {2},
      .name = "b2",
  });
  system.generator_array.back().bus = Uid {2};
  system.line_array = {
      {
          .uid = Uid {1},
          .name = "l1",
          .bus_a = Uid {1},
          .bus_b = Uid {2},
          .tmax_ba = 500.0,
          .tmax_ab = 500.0,
      },
  };
  auto opts = make_opts(true);
  opts.model_options.use_single_bus = false;
  opts.model_options.use_kirchhoff = false;
  CHECK(solve(system, opts, {1.0}).obj == doctest::Approx(-10.0 * 50.0));
}

TEST_CASE("lossless mode: pump O&M is an envelope of the flow")  // NOLINT
{
  using namespace lossless_mode_test;
  // Pump 100 m³/s at −10 $/MWh (150 MW), turbine 50 MW at 50 $/MWh.
  auto system = pump_system(/*turbine=*/true);
  system.generator_array.front().gcost = std::vector<Vec> {{-10.0, 50.0}};
  system.reservoir_array.front().eini = 0.0;
  const Vec hours {1.0, 1.0};
  const auto free = solve(system, make_opts(true), hours);
  CHECK(free.obj == doctest::Approx(-10.0 * 200.0));

  // 1 $/(m³/s)/h pumped and 2 $/MWh turbined, on |flow|.
  auto priced = system;
  priced.waterway_array.front().fcost = 1.0;
  priced.generator_array.back().gcost = 2.0;
  const auto run = solve(priced, make_opts(true), hours);
  CHECK(run.obj == doctest::Approx((-10.0 * 200.0) + 100.0 + (2.0 * 50.0)));
  REQUIRE(run.turbine.size() == 2);
  CHECK(run.turbine.at(0) == doctest::Approx(-150.0));
  CHECK(run.turbine.at(1) == doctest::Approx(50.0));
  CHECK(run.load.at(0) == doctest::Approx(0.0));

  // Zero cost adds nothing; a cost adds one column and two rows per block.
  priced.waterway_array.front().fcost = 0.0;
  priced.generator_array.back().gcost = 0.0;
  const auto zero = solve(priced, make_opts(true), hours);
  CHECK(zero.ncols == free.ncols);
  CHECK(zero.nrows == free.nrows);
  CHECK(run.ncols == free.ncols + hours.size());
  CHECK(run.nrows == free.nrows + (2 * hours.size()));
}

TEST_CASE("lossless mode: reserve of a pump and turbine pair")  // NOLINT
{
  using namespace lossless_mode_test;
  // Pumping 150 MW, the pair can stop and generate 150 MW: 300 MW up.
  auto system = pump_system(/*turbine=*/true);
  system.reservoir_array.front().eini = 0.0;
  system.generator_array.back().capacity = 150.0;
  system.reserve_zone_array = {
      {
          .uid = Uid {1},
          .name = "up",
          .urreq = 300.0,
          .urcost = 1000.0,
      },
  };
  system.reserve_provision_array = {
      {
          .uid = Uid {1},
          .name = "turbine_up",
          .generator = Uid {2},
          .reserve_zones = {SingleId {Uid {1}}},
          .urmax = 1000.0,
      },
  };
  const auto met = solve(system, make_opts(true), {1.0});
  CHECK(met.turbine.at(0) == doctest::Approx(-150.0));
  CHECK(met.load.at(0) == doctest::Approx(0.0));
  CHECK(met.obj == doctest::Approx(-10.0 * 200.0));

  system.reserve_zone_array.front().urreq = 301.0;
  CHECK(solve(system, make_opts(true), {1.0}).obj > met.obj + 100.0);
}

TEST_CASE("lossless mode: production factor of a pump and turbine pair")
// NOLINT
{
  using namespace lossless_mode_test;
  struct Case
  {
    double eini;
    double gcost;
    bool two_buses;
    double obj;
  };
  // Upper reservoir full: nothing can be pumped, so nothing is taken.  Half
  // full: 100 m³/s at 1.5 MW.  On two buses the pump keeps the build-time
  // rate and so does the turbine: no energy is made at +10 $/MWh.
  const std::array cases {
      Case {
          .eini = 1000.0,
          .gcost = -10.0,
          .two_buses = false,
          .obj = -500.0,
      },
      Case {
          .eini = 500.0,
          .gcost = -10.0,
          .two_buses = false,
          .obj = -2000.0,
      },
      Case {
          .eini = 0.0,
          .gcost = 10.0,
          .two_buses = true,
          .obj = 500.0,
      },
  };
  for (const auto& c : cases) {
    for (const char* mode : {"fixed", "iterative", "taylor"}) {
      CAPTURE(c.eini);
      CAPTURE(mode);
      auto system = pump_system(/*turbine=*/true);
      system.generator_array.front().gcost = c.gcost;
      system.reservoir_array.front().eini = c.eini;
      system.reservoir_production_factor_array = {
          {
              .uid = Uid {1},
              .name = "head",
              .turbine = Uid {1},
              .reservoir = Uid {1},
              .mean_production_factor = 1.5,
              .segments =
                  {
                      {
                          .volume = 0.0,
                          .slope = 0.001,
                          .constant = c.two_buses ? 2.0 : 1.0,
                      },
                  },
          },
      };
      auto opts = make_opts(true);
      opts.model_options.production_factor_mode = mode;
      if (c.two_buses) {
        system.bus_array.push_back(Bus {
            .uid = Uid {2},
            .name = "b2",
        });
        system.generator_array.back().bus = Uid {2};
        system.line_array = {
            {
                .uid = Uid {1},
                .name = "l1",
                .bus_a = Uid {1},
                .bus_b = Uid {2},
                .tmax_ba = 500.0,
                .tmax_ab = 500.0,
            },
        };
        opts.model_options.use_single_bus = false;
        opts.model_options.use_kirchhoff = false;
      }
      const PlanningOptionsLP options {opts};
      const Simulation sim = make_sim({1.0});
      SimulationLP sim_lp(sim, options);
      SystemLP sys_lp(system, sim_lp);
      auto& li = sys_lp.linear_interface();
      const auto first = li.resolve();
      REQUIRE(first.has_value());
      REQUIRE(first.value() == 0);
      CHECK(li.get_obj_value() == doctest::Approx(c.obj));

      std::ignore = sys_lp.update_lp();
      const auto second = li.resolve();
      REQUIRE(second.has_value());
      REQUIRE(second.value() == 0);
      CHECK(li.get_obj_value() == doctest::Approx(c.obj));

      // The conversion stays an equality, without the taylor guard row.
      const auto& factor =
          sys_lp.elements<ReservoirProductionFactorLP>().front();
      const auto& indices =
          factor.coeff_indices_at(sys_lp.scene().scenarios().front().uid(),
                                  sys_lp.phase().stages().front().uid());
      REQUIRE(indices.size() == 1);
      const auto& ci = indices.begin()->second;
      CHECK_FALSE(ci.cap_row.has_value());
      CHECK(li.get_row_low()[ci.row] == doctest::Approx(0.0));
    }
  }
}

TEST_CASE("lossless mode: opposite fuel routes burn nothing")  // NOLINT
{
  using namespace lossless_mode_test;
  // 50 m³/h wanted at B; the ship pays 10 $/m³ to unload up to 100 m³/h.
  System system {
      .name = "routes",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .diesel_node_array =
          {
              {{.uid = Uid {1}, .name = "a"}},
              {{.uid = Uid {2}, .name = "b"}},
          },
      .diesel_route_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ab",
                  .diesel_node_a = Uid {1},
                  .diesel_node_b = Uid {2},
                  .fmax = 1000.0,
                  .efficiency = 0.9,
              },
              {
                  .uid = Uid {2},
                  .name = "ba",
                  .diesel_node_a = Uid {2},
                  .diesel_node_b = Uid {1},
                  .fmax = 1000.0,
                  .efficiency = 0.9,
              },
          },
      .diesel_supply_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ship",
                  .diesel_node = Uid {1},
                  .fmax = 100.0,
                  .cost = -10.0,
              },
          },
      .diesel_demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "plant",
                  .diesel_node = Uid {2},
                  .load = 50.0,
                  .fail_cost = 1.0e4,
              },
          },
  };
  // Lossy: the two routes burn the other 50 m³/h on the way.
  CHECK(solve(system, make_opts(std::nullopt), {1.0}).obj
        == doctest::Approx(-10.0 * 100.0));
  const auto clean = solve(system, make_opts(true), {1.0});
  CHECK(clean.obj == doctest::Approx(-10.0 * 50.0));

  // One signed flow: `ba` folds into the column of `ab`, which runs over
  // [−1000, 1000]; `ba` is closed.  Lossy, two one-way columns.
  const auto route_bounds = [&](const PlanningOptions& opts)
  {
    const PlanningOptionsLP options {opts};
    const Simulation sim = make_sim({1.0});
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);
    auto& li = sys_lp.linear_interface();
    REQUIRE(li.resolve().has_value());
    const auto low = li.get_col_low();
    const auto upp = li.get_col_upp();
    const auto& sol = li.get_col_sol();
    std::vector<std::array<double, 3>> out;
    for (const auto& route : sys_lp.elements<DieselRouteLP>()) {
      const auto& cols = route.flow_cols_at(sys_lp.scene().scenarios().front(),
                                            sys_lp.phase().stages().front());
      REQUIRE(cols.size() == 1);
      const auto col = cols.begin()->second;
      out.push_back({low[col], upp[col], sol[col]});
    }
    return out;
  };
  const auto signed_routes = route_bounds(make_opts(true));
  REQUIRE(signed_routes.size() == 2);
  CHECK(signed_routes[0][0] == doctest::Approx(-1000.0));
  CHECK(signed_routes[0][1] == doctest::Approx(1000.0));
  CHECK(signed_routes[0][2] == doctest::Approx(50.0));
  CHECK(signed_routes[1][0] == doctest::Approx(0.0));
  CHECK(signed_routes[1][1] == doctest::Approx(0.0));
  const auto lossy_routes = route_bounds(make_opts(false));
  REQUIRE(lossy_routes.size() == 2);
  for (const auto& r : lossy_routes) {
    CHECK(r[0] == doctest::Approx(0.0));
    CHECK(r[1] == doctest::Approx(1000.0));
  }

  // Freight on each one-way flow: no return trip.  It is a cost on |p|:
  // one envelope column and two rows per block.
  for (auto& route : system.diesel_route_array) {
    route.cost = 1.0;
  }
  const auto priced = solve(system, make_opts(true), {1.0});
  CHECK(priced.obj == doctest::Approx((-10.0 * 50.0) + 50.0));
  CHECK(priced.ncols == clean.ncols + 1);
  CHECK(priced.nrows == clean.nrows + 2);

  // Opposite direction wanted: the plant at A, the ship at B.  The signed
  // column runs negative, no return trip either.
  auto back = system;
  back.diesel_supply_array.front().diesel_node = Uid {2};
  back.diesel_demand_array.front().diesel_node = Uid {1};
  CHECK(solve(back, make_opts(true), {1.0}).obj
        == doctest::Approx((-10.0 * 50.0) + 50.0));
}

namespace lossless_gas_test
{
namespace
{
using namespace lossless_mode_test;

/// Supply at A, paid 10 $/km³ to take up to 100 km³/h; 50 km³/h wanted at B.
System gas_system()
{
  return {
      .name = "gas",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .gas_node_array =
          {
              {
                  .uid = Uid {1},
                  .name = "a",
                  .pmin = 30.0,
                  .pmax = 60.0,
              },
              {
                  .uid = Uid {2},
                  .name = "b",
                  .pmin = 30.0,
                  .pmax = 60.0,
              },
          },
      .gas_supply_array =
          {
              {
                  .uid = Uid {1},
                  .name = "field",
                  .gas_node = Uid {1},
                  .fmax = 100.0,
                  .cost = -10.0,
              },
          },
      .gas_demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "city",
                  .gas_node = Uid {2},
                  .load = 50.0,
                  .fail_cost = 1.0e4,
              },
          },
  };
}

GasCompressor station(Uid uid, std::string name, Uid in, Uid out)
{
  return {
      .uid = uid,
      .name = std::move(name),
      .gas_node_in = in,
      .gas_node_out = out,
      .fmax = 1000.0,
      .max_ratio = 1.5,
      .fuel_model = "fixed_fraction",
      .fuel_fraction = 0.1,
      .allow_bypass = true,
  };
}

}  // namespace
}  // namespace lossless_gas_test

TEST_CASE("lossless mode: opposite gas compressors burn nothing")  // NOLINT
{
  using namespace lossless_gas_test;
  auto system = gas_system();
  system.gas_compressor_array = {
      station(Uid {1}, "ab", Uid {1}, Uid {2}),
      station(Uid {2}, "ba", Uid {2}, Uid {1}),
  };
  // Lossy: the stations burn the other 50 km³/h as their own use.
  CHECK(solve(system, make_opts(std::nullopt), {1.0}).obj
        == doctest::Approx(-10.0 * 100.0));
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 50.0));
}

TEST_CASE("lossless mode: a gas pipe is one signed flow already")  // NOLINT
{
  using namespace lossless_gas_test;
  auto system = gas_system();
  // Defined from B to A, so the flow is negative.
  system.gas_pipe_array = {
      {
          .uid = Uid {1},
          .name = "pipe",
          .gas_node_a = Uid {2},
          .gas_node_b = Uid {1},
          .fmax = 300.0,
          .weymouth_mode = "none",
          .bidirectional = true,
      },
  };
  const auto lossy = solve(system, make_opts(std::nullopt), {1.0});
  const auto clean = solve(system, make_opts(true), {1.0});
  CHECK(lossy.obj == doctest::Approx(-10.0 * 50.0));
  CHECK(clean.obj == doctest::Approx(-10.0 * 50.0));
  CHECK(clean.ncols == lossy.ncols);
  CHECK(clean.nrows == lossy.nrows);

  const PlanningOptionsLP options {make_opts(true)};
  const Simulation sim = make_sim({1.0});
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);
  auto& li = sys_lp.linear_interface();
  REQUIRE(li.resolve().has_value());
  const auto& cols = sys_lp.elements<GasPipeLP>().front().flow_cols_at(
      sys_lp.scene().scenarios().front(), sys_lp.phase().stages().front());
  REQUIRE(cols.size() == 1);
  CHECK(li.get_col_sol()[cols.begin()->second] == doctest::Approx(-50.0));
}

TEST_CASE("lossless mode: the loss of a demand is no sink")  // NOLINT
{
  using namespace lossless_mode_test;
  // The loss follows the energy served, which a negative price cannot raise
  // above the load: 50 MW served and 5 MW lost, the battery full.
  auto system = battery_system({-10.0});
  system.battery_array.front().eini = 20.0;
  system.demand_array.front().lossfactor = 0.1;
  CHECK(solve(system, make_opts(true), {1.0}).obj
        == doctest::Approx(-10.0 * 55.0));
}

TEST_CASE("lossless mode: the carrier storage standing loss is off")
// NOLINT
{
  using namespace lossless_mode_test;
  using namespace lossless_carrier_test;
  // 30 $/MWh: nothing cycles.  A full 35 MWh cavern and a fuel cell
  // serve part of the 50 MW load over one 4 h block; the electrolyser
  // keeps any closing rule feasible.
  const auto make = [](std::optional<double> loss)
  {
    auto system = hydrogen_system();
    system.generator_array.front().gcost = 30.0;
    add_electrolyser(system);
    system.carrier_converter_array.push_back(CarrierConverter {
        .uid = Uid {2},
        .name = "fuel_cell",
        .from_carrier = Carrier::Hydrogen,
        .to_carrier = Carrier::Electric,
        .from_node = SingleId {Uid {11}},
        .to_node = SingleId {Uid {1}},
        .efficiency = 1.0,
        .capacity = 100.0,
    });
    system.hydrogen_storage_array = {
        {
            .uid = Uid {1},
            .name = "cavern",
            .hydrogen_node = SingleId {Uid {11}},
            .input_efficiency = 1.0,
            .output_efficiency = 1.0,
            .emin = 0.0,
            .emax = 35.0,
            .eini = 35.0,
            .capacity = 35.0,
            .use_state_variable = true,
            .daily_cycle = false,
        },
    };
    if (loss) {
      system.hydrogen_storage_array.front().annual_standing_loss = *loss;
    }
    return system;
  };
  // 10 % per hour.
  const auto tight = solve(make(std::nullopt), make_opts(true), {4.0});
  const auto leaky = solve(make(876.0), make_opts(true), {4.0});
  CHECK(leaky.obj == doctest::Approx(tight.obj));
  const auto lossy_tight = solve(make(std::nullopt), make_opts(false), {4.0});
  const auto lossy_leaky = solve(make(876.0), make_opts(false), {4.0});
  CHECK(lossy_leaky.obj > lossy_tight.obj + 1.0);
}

namespace lossless_water_test
{
namespace
{

/// Reservoir at `j_top`, a feed arc to `j_up` (lossfactor @p lossfactor)
/// and the turbine arc to the draining `j_down`.  The stock is small, so
/// every m³ lost displaces a 100 $/MWh unit.
System water_system(std::optional<double> annual_loss, double lossfactor)
{
  System s {
      .name = "lossless_water",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = 50.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 1000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "g_turbine",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 1000.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_top",
              },
              {
                  .uid = Uid {2},
                  .name = "j_up",
              },
              {
                  .uid = Uid {3},
                  .name = "j_down",
                  .drain = true,
              },
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_feed",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 1000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_turbine",
                  .junction_a = Uid {2},
                  .junction_b = Uid {3},
                  .fmin = 0.0,
                  .fmax = 1000.0,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv",
                  .junction = Uid {1},
                  .spillway_capacity = 0.0,
                  .capacity = 1000.0,
                  .emin = 0.0,
                  .emax = 1000.0,
                  .eini = 0.5,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "turbine1",
                  .waterway = Uid {2},
                  .generator = Uid {2},
                  .production_factor = 1.0,
              },
          },
  };
  s.waterway_array.front().lossfactor = lossfactor;
  if (annual_loss) {
    s.reservoir_array.front().annual_standing_loss = *annual_loss;
  }
  return s;
}

/// Lossy reference: losses on, lossless off.
PlanningOptions lossy_opts()
{
  auto opts = lossless_mode_test::make_opts(false);
  opts.model_options.use_line_losses = true;
  return opts;
}

}  // namespace
}  // namespace lossless_water_test

TEST_CASE("lossless mode: reservoir losses stay")  // NOLINT
{
  using namespace lossless_mode_test;
  using namespace lossless_water_test;
  // 10 % per hour of the stock evaporates / seeps in both modes.
  const auto tight =
      solve(water_system(std::nullopt, 0.0), lossy_opts(), {4.0});
  const auto lossy = solve(water_system(876.0, 0.0), lossy_opts(), {4.0});
  const auto clean = solve(water_system(876.0, 0.0), make_opts(true), {4.0});
  CHECK(lossy.obj > tight.obj + 1.0);
  CHECK(clean.obj == doctest::Approx(lossy.obj));
  CHECK(clean.ncols == lossy.ncols);
  CHECK(clean.nrows == lossy.nrows);
}

TEST_CASE("lossless mode: waterway lossfactor stays")  // NOLINT
{
  using namespace lossless_mode_test;
  using namespace lossless_water_test;
  // Half of the released water is lost on the feed arc in both modes.
  const auto tight =
      solve(water_system(std::nullopt, 0.0), lossy_opts(), {4.0});
  const auto lossy =
      solve(water_system(std::nullopt, 0.5), lossy_opts(), {4.0});
  const auto clean =
      solve(water_system(std::nullopt, 0.5), make_opts(true), {4.0});
  CHECK(lossy.obj > tight.obj + 1.0);
  CHECK(clean.obj == doctest::Approx(lossy.obj));
  // Lossless with the losses forced off on the lines too
  // (`--no-line-losses`): the waterway keeps its lossfactor.
  auto forced = make_opts(std::nullopt);
  forced.model_options.use_line_losses = false;
  forced.model_options.line_losses_override = true;
  CHECK(solve(water_system(std::nullopt, 0.5), forced, {4.0}).obj
        == doctest::Approx(lossy.obj));
}
