// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Per-stage storage cycle close: `Battery.cycle_close` /
// `Reservoir.cycle_close` = equal | le | none (scalar and per-stage), and
// `model_options.auto_relax_unchargeable_close`.  Helpers carry an `scc_`
// prefix so unity builds do not collide.
//
// The fixture: one bus, two 24 h stages of four 6 h blocks (no daily-cycle
// rescaling: stage duration <= 24 h).  Battery `bat` (daily cycle, no state
// variable, default standing loss) starts at eini = 50 MWh and cannot
// charge in stage 1 (pmax_charge = 0 on its blocks): the default
// `efin == eini` close is infeasible there.

#include <cstddef>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/battery_charge_source.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/cycle_close.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_reservoir.hpp>
#include <gtopt/junction.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double scc_eini = 50.0;

/// Two 24 h stages of four 6 h blocks (block uids 1..8).
[[nodiscard]] Simulation scc_sim()
{
  Simulation sim;
  for (int i = 0; i < 8; ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {i + 1},
        .duration = 6.0,
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 4,
      },
      {
          .uid = Uid {2},
          .first_block = 4,
          .count_block = 4,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

/// Daily-cycle battery that cannot charge in stage 1.
[[nodiscard]] Battery scc_battery(OptCycleCloseSched close = {},
                                  double eini = scc_eini)
{
  return Battery {
      .uid = Uid {1},
      .name = "bat",
      .bus = Uid {1},
      .input_efficiency = 0.95,
      .output_efficiency = 0.95,
      .emin = 0.0,
      .emax = 100.0,
      .eini = eini,
      .pmax_charge =
          TBRealFieldSched {
              std::vector<std::vector<double>> {
                  {0.0, 0.0, 0.0, 0.0},
                  {20.0, 20.0, 20.0, 20.0},
              },
          },
      .pmax_discharge = 20.0,
      .capacity = 100.0,
      .cycle_close = std::move(close),
  };
}

struct ScCRun
{
  bool optimal {false};
  double obj {0.0};
  std::size_t numrows {0};
  /// Close row bounds per stage (nullopt: no close row).
  std::vector<std::optional<std::pair<double, double>>> close {};
  std::vector<double> eini {};  ///< start level per stage [MWh]
  std::vector<double> efin {};  ///< end level per stage [MWh]
};

[[nodiscard]] ScCRun scc_solve(const Battery& bat,
                               std::optional<bool> auto_relax = {},
                               const std::function<void(System&)>& extra = {})
{
  System system = {
      .name = "CycleClose",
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
                  .lmax = 10.0,
                  .capacity = 100.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .pmax = 100.0,
                  .gcost = 50.0,
                  .capacity = 100.0,
              },
          },
      .battery_array = {bat},
  };
  if (extra) {
    extra(system);
  }
  system.expand_batteries();

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e3;
  opts.model_options.use_single_bus = true;
  opts.model_options.auto_relax_unchargeable_close = auto_relax;
  const PlanningOptionsLP options {opts};
  const Simulation sim = scc_sim();
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);

  auto& li = sys_lp.linear_interface();
  ScCRun out;
  out.numrows = li.get_numrows();
  const auto& bat_lp = sys_lp.elements<BatteryLP>().front();
  const auto& sc0 = sys_lp.scene().scenarios().front();
  const auto low = li.get_row_low();
  const auto upp = li.get_row_upp();
  for (const auto& stage : sys_lp.phase().stages()) {
    if (const auto row = bat_lp.find_close_row(sc0, stage)) {
      out.close.emplace_back(std::pair {low[*row], upp[*row]});
    } else {
      out.close.emplace_back(std::nullopt);
    }
  }
  const auto result = li.resolve();
  out.optimal = result.has_value() && li.is_optimal();
  if (!out.optimal) {
    return out;
  }
  out.obj = li.get_obj_value();
  const auto& sol = li.get_col_sol();
  for (const auto& stage : sys_lp.phase().stages()) {
    out.eini.push_back(sol[bat_lp.eini_col_at(sc0, stage)]);
    out.efin.push_back(sol[bat_lp.efin_col_at(sc0, stage)]);
  }
  return out;
}

[[nodiscard]] bool scc_is_equal(
    const std::optional<std::pair<double, double>>& row)
{
  return row && row->first == doctest::Approx(0.0)
      && row->second == doctest::Approx(0.0);
}

[[nodiscard]] bool scc_is_le(
    const std::optional<std::pair<double, double>>& row)
{
  // `efin - eini <= 0` (the solver reports -inf as e.g. -1e20).
  return row && row->second == doctest::Approx(0.0) && row->first <= -1e19;
}

}  // namespace

TEST_CASE("cycle_close helpers parse names and per-stage arrays")  // NOLINT
{
  CHECK_FALSE(cycle_close_at(OptCycleCloseSched {}, 0).has_value());

  const OptCycleCloseSched one {CycleCloseSched {Name {"le"}}};
  CHECK(cycle_close_at(one, 0) == CycleClose::le);
  CHECK(cycle_close_at(one, 7) == CycleClose::le);
  CHECK(first_invalid_cycle_close(one).empty());

  const OptCycleCloseSched per_stage {
      CycleCloseSched {std::vector<Name> {"none", "", "EQUAL"}}};
  CHECK(cycle_close_at(per_stage, 0) == CycleClose::none);
  CHECK_FALSE(cycle_close_at(per_stage, 1).has_value());  // "" = default
  CHECK(cycle_close_at(per_stage, 2) == CycleClose::equal);
  CHECK_FALSE(cycle_close_at(per_stage, 3).has_value());  // past the end
  CHECK(first_invalid_cycle_close(per_stage).empty());

  const OptCycleCloseSched bad {
      CycleCloseSched {std::vector<Name> {"le", "lower"}}};
  CHECK(first_invalid_cycle_close(bad) == "lower");
  CHECK_FALSE(cycle_close_at(bad, 1).has_value());
  CHECK_FALSE(
      first_invalid_cycle_close(OptCycleCloseSched {CycleCloseSched {Name {}}})
          .empty());
}

TEST_CASE("Battery / Reservoir cycle_close JSON round trip")  // NOLINT
{
  const auto bat = daw::json::from_json<Battery>(
      R"({"uid": 1, "name": "b", "cycle_close": "le"})");
  REQUIRE(bat.cycle_close.has_value());
  CHECK(cycle_close_at(bat.cycle_close, 3) == CycleClose::le);

  const auto bat2 = daw::json::from_json<Battery>(
      R"({"uid": 1, "name": "b", "cycle_close": ["le", "equal", "none"]})");
  CHECK(cycle_close_at(bat2.cycle_close, 0) == CycleClose::le);
  CHECK(cycle_close_at(bat2.cycle_close, 1) == CycleClose::equal);
  CHECK(cycle_close_at(bat2.cycle_close, 2) == CycleClose::none);
  const auto back = daw::json::from_json<Battery>(daw::json::to_json(bat2));
  CHECK(cycle_close_at(back.cycle_close, 2) == CycleClose::none);

  const auto unset =
      daw::json::from_json<Battery>(R"({"uid": 1, "name": "b"})");
  CHECK_FALSE(unset.cycle_close.has_value());

  const auto rsv = daw::json::from_json<Reservoir>(
      R"({"uid": 1, "name": "r", "junction": 1, "cycle_close": ["none"]})");
  CHECK(cycle_close_at(rsv.cycle_close, 0) == CycleClose::none);
}

TEST_CASE("auto_relax_unchargeable_close option plumbing")  // NOLINT
{
  PlanningOptions opts;
  CHECK_FALSE(PlanningOptionsLP {opts}.auto_relax_unchargeable_close());
  opts.model_options.auto_relax_unchargeable_close = true;
  CHECK(PlanningOptionsLP {opts}.auto_relax_unchargeable_close());

  ModelOptions a;
  ModelOptions b;
  b.auto_relax_unchargeable_close = true;
  CHECK_FALSE(a.has_any());
  a.merge(b);
  CHECK(a.auto_relax_unchargeable_close.value_or(false));
  CHECK(a.has_any());
}

TEST_CASE(
    "Battery cycle_close default equal is infeasible when the "
    "stage cannot charge")  // NOLINT
{
  const auto run = scc_solve(scc_battery());
  REQUIRE(run.close.size() == 2);
  CHECK(scc_is_equal(run.close[0]));
  CHECK(scc_is_equal(run.close[1]));
  CHECK_FALSE(run.optimal);

  // Explicit `equal` builds the same LP as unset (opt-out invariance).
  const auto expl = scc_solve(
      scc_battery(OptCycleCloseSched {CycleCloseSched {Name {"equal"}}}));
  CHECK(expl.numrows == run.numrows);
  CHECK(scc_is_equal(expl.close[0]));
  CHECK_FALSE(expl.optimal);
}

TEST_CASE("Battery cycle_close = le (scalar) relaxes every stage")  // NOLINT
{
  const auto run = scc_solve(
      scc_battery(OptCycleCloseSched {CycleCloseSched {Name {"le"}}}));
  REQUIRE(run.close.size() == 2);
  CHECK(scc_is_le(run.close[0]));
  CHECK(scc_is_le(run.close[1]));
  REQUIRE(run.optimal);
  REQUIRE(run.eini.size() == 2);
  CHECK(run.eini[0] == doctest::Approx(scc_eini));
  for (std::size_t t = 0; t < 2; ++t) {
    CHECK(run.efin[t] <= run.eini[t] + 1e-7);
  }
  // The stored energy is worth discharging (generation costs 50 $/MWh).
  CHECK(run.efin[0] < scc_eini - 1.0);
}

TEST_CASE("Battery cycle_close per-stage schedule")  // NOLINT
{
  SUBCASE("le then equal")
  {
    const auto run = scc_solve(scc_battery(OptCycleCloseSched {
        CycleCloseSched {std::vector<Name> {"le", "equal"}}}));
    CHECK(scc_is_le(run.close[0]));
    CHECK(scc_is_equal(run.close[1]));
    REQUIRE(run.optimal);
    CHECK(run.efin[0] <= scc_eini + 1e-7);
    // Stage 2 starts where stage 1 ended (same-phase chain) and closes.
    CHECK(run.eini[1] == doctest::Approx(run.efin[0]));
    CHECK(run.efin[1] == doctest::Approx(run.eini[1]));
  }
  SUBCASE("none then default")
  {
    const auto run = scc_solve(scc_battery(
        OptCycleCloseSched {CycleCloseSched {std::vector<Name> {"none"}}}));
    CHECK_FALSE(run.close[0].has_value());
    CHECK(scc_is_equal(run.close[1]));
    const auto dflt = scc_solve(scc_battery());
    CHECK(run.numrows + 1 == dflt.numrows);
    REQUIRE(run.optimal);
    // One cycle over both stages: stage 2 closes back to the start of
    // stage 1 (the run of `none` stages), not to its own start.
    CHECK(run.eini[1] == doctest::Approx(run.efin[0]));
    CHECK(run.efin[1] == doctest::Approx(run.eini[0]));
  }
  SUBCASE("none then le: the cycle spans both stages")
  {
    const auto run = scc_solve(scc_battery(OptCycleCloseSched {
        CycleCloseSched {std::vector<Name> {"none", "le"}}}));
    CHECK_FALSE(run.close[0].has_value());
    CHECK(scc_is_le(run.close[1]));
    REQUIRE(run.optimal);
    CHECK(run.efin[1] <= run.eini[0] + 1e-7);
  }
  SUBCASE("equal where charging is impossible stays infeasible")
  {
    const auto run = scc_solve(scc_battery(OptCycleCloseSched {
        CycleCloseSched {std::vector<Name> {"equal", "le"}}}));
    CHECK(scc_is_equal(run.close[0]));
    CHECK(scc_is_le(run.close[1]));
    CHECK_FALSE(run.optimal);
  }
}

TEST_CASE("auto_relax_unchargeable_close")  // NOLINT
{
  SUBCASE("off (default and explicit false): equal close, infeasible")
  {
    for (const auto opt : {std::optional<bool> {}, std::optional<bool> {false}})
    {
      const auto run = scc_solve(scc_battery(), opt);
      CHECK(scc_is_equal(run.close[0]));
      CHECK(scc_is_equal(run.close[1]));
      CHECK_FALSE(run.optimal);
    }
  }
  SUBCASE("on: only the unchargeable stage is relaxed")
  {
    const auto run = scc_solve(scc_battery(), true);
    CHECK(scc_is_le(run.close[0]));
    CHECK(scc_is_equal(run.close[1]));  // stage 2 can charge
    REQUIRE(run.optimal);
    CHECK(run.eini[0] == doctest::Approx(scc_eini));
    CHECK(run.efin[0] <= scc_eini + 1e-7);
    CHECK(run.efin[1] == doctest::Approx(run.eini[1]));

    // Same LP and optimum as the explicit per-stage schedule.
    const auto expl = scc_solve(scc_battery(OptCycleCloseSched {
        CycleCloseSched {std::vector<Name> {"le", "equal"}}}));
    REQUIRE(expl.optimal);
    CHECK(run.numrows == expl.numrows);
    CHECK(run.obj == doctest::Approx(expl.obj));
  }
  SUBCASE("on: an explicit cycle_close wins")
  {
    const auto run = scc_solve(
        scc_battery(OptCycleCloseSched {CycleCloseSched {Name {"equal"}}}),
        true);
    CHECK(scc_is_equal(run.close[0]));
    CHECK_FALSE(run.optimal);
  }
  SUBCASE("on: eini = 0 is not relaxed (equal is feasible at 0)")
  {
    const auto run = scc_solve(scc_battery({}, 0.0), true);
    CHECK(scc_is_equal(run.close[0]));
    REQUIRE(run.optimal);
    CHECK(run.efin[0] == doctest::Approx(0.0));
  }
  SUBCASE("on: a chargeable battery is not relaxed")
  {
    auto bat = scc_battery();
    bat.pmax_charge = 20.0;
    const auto run = scc_solve(bat, true);
    CHECK(scc_is_equal(run.close[0]));
    CHECK(scc_is_equal(run.close[1]));
    REQUIRE(run.optimal);
  }
  SUBCASE("on: pmax_charge unset (unlimited) is not relaxed")
  {
    auto bat = scc_battery();
    bat.pmax_charge.reset();
    const auto run = scc_solve(bat, true);
    CHECK(scc_is_equal(run.close[0]));
    REQUIRE(run.optimal);
  }
  SUBCASE("on: a state battery has no close row at all")
  {
    auto bat = scc_battery();
    bat.daily_cycle = false;
    bat.use_state_variable = true;
    const auto run = scc_solve(bat, true);
    CHECK_FALSE(run.close[0].has_value());
    CHECK_FALSE(run.close[1].has_value());
    REQUIRE(run.optimal);
  }
}

TEST_CASE("Reservoir cycle_close")  // NOLINT
{
  // An isolated reservoir (no release) whose volume only changes through
  // its standing loss: `equal` cannot hold, `le` / `none` can.
  const auto solve_rsv = [](OptCycleCloseSched close)
  {
    const System system = {
        .name = "RsvCycleClose",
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
                    .lmax = 10.0,
                    .capacity = 100.0,
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "g1",
                    .bus = Uid {1},
                    .pmax = 100.0,
                    .gcost = 50.0,
                    .capacity = 100.0,
                },
            },
        .junction_array =
            {
                {
                    .uid = Uid {1},
                    .name = "j1",
                },
            },
        .reservoir_array =
            {
                {
                    .uid = Uid {1},
                    .name = "rsv",
                    .junction = Uid {1},
                    .capacity = 1000.0,
                    .annual_standing_loss = 0.5,
                    .emin = 0.0,
                    .emax = 1000.0,
                    .eini = 100.0,
                    .use_state_variable = false,
                    .daily_cycle = false,
                    .cycle_close = std::move(close),
                },
            },
    };
    PlanningOptions opts;
    opts.model_options.demand_fail_cost = 1.0e3;
    opts.model_options.use_single_bus = true;
    const PlanningOptionsLP options {opts};
    const Simulation sim = scc_sim();
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);
    auto& li = sys_lp.linear_interface();
    const auto& rsv = sys_lp.elements<ReservoirLP>().front();
    const auto& sc0 = sys_lp.scene().scenarios().front();
    const auto& stg0 = sys_lp.phase().stages().front();
    const bool has_row = rsv.find_close_row(sc0, stg0).has_value();
    const auto result = li.resolve();
    return std::pair {has_row, result.has_value() && li.is_optimal()};
  };

  const auto [eq_row, eq_ok] = solve_rsv({});
  CHECK(eq_row);
  CHECK_FALSE(eq_ok);
  const auto [le_row, le_ok] =
      solve_rsv(OptCycleCloseSched {CycleCloseSched {Name {"le"}}});
  CHECK(le_row);
  CHECK(le_ok);
  const auto [none_row, none_ok] =
      solve_rsv(OptCycleCloseSched {CycleCloseSched {Name {"none"}}});
  CHECK_FALSE(none_row);
  CHECK(none_ok);
}

TEST_CASE("validate_planning checks cycle_close")  // NOLINT
{
  const auto base = []
  {
    Planning p;
    p.simulation = scc_sim();
    p.system.bus_array = {
        {
            .uid = Uid {1},
            .name = "b1",
        },
    };
    return p;
  };
  SUBCASE("invalid name is an error")
  {
    auto p = base();
    p.system.battery_array = {
        scc_battery(OptCycleCloseSched {
            CycleCloseSched {std::vector<Name> {"le", "lower"}}}),
    };
    const auto r = validate_planning(p);
    CHECK(std::ranges::any_of(r.errors,
                              [](const std::string& e)
                              {
                                return e.contains("Battery 'bat'")
                                    && e.contains(
                                        "invalid cycle_close 'lower'");
                              }));
  }
  SUBCASE("valid schedule: no cycle_close finding")
  {
    auto p = base();
    p.system.battery_array = {
        scc_battery(OptCycleCloseSched {
            CycleCloseSched {std::vector<Name> {"le", "equal"}}}),
    };
    const auto r = validate_planning(p);
    const auto mentions = [](const std::string& e)
    { return e.contains("cycle_close"); };
    CHECK_FALSE(std::ranges::any_of(r.errors, mentions));
    CHECK_FALSE(std::ranges::any_of(r.warnings, mentions));
  }
  SUBCASE("state battery: cycle_close has no effect (warning)")
  {
    auto p = base();
    auto bat = scc_battery(OptCycleCloseSched {CycleCloseSched {Name {"le"}}});
    bat.daily_cycle = false;
    bat.use_state_variable = true;
    p.system.battery_array = {bat};
    const auto r = validate_planning(p);
    CHECK(std::ranges::any_of(r.warnings,
                              [](const std::string& w)
                              {
                                return w.contains(
                                    "cycle_close has no effect on a storage "
                                    "with a state variable");
                              }));
  }
  SUBCASE("relaxed close after the first phase (warning)")
  {
    auto p = base();
    p.simulation.phase_array = {
        {
            .uid = Uid {1},
            .first_stage = 0,
            .count_stage = 1,
        },
        {
            .uid = Uid {2},
            .first_stage = 1,
            .count_stage = 1,
        },
    };
    p.system.battery_array = {
        scc_battery(OptCycleCloseSched {
            CycleCloseSched {std::vector<Name> {"", "le"}}}),
    };
    const auto r = validate_planning(p);
    CHECK(std::ranges::any_of(r.warnings,
                              [](const std::string& w)
                              {
                                return w.contains(
                                    "cycle_close 'le' at active "
                                    "stage 1 (first stage of a "
                                    "later phase)");
                              }));
  }
}

TEST_CASE("parse_charge_source recognises the converter forms")  // NOLINT
{
  const auto plp =
      parse_charge_source("BAT_CRISTALES_FV",
                          "demand('BAT_CRISTALES_FV_dem').load - "
                          "generator('CRISTALES_FV').generation <= 0");
  REQUIRE(plp.has_value());
  CHECK(plp.value_or(ChargeSource {}).generator == "CRISTALES_FV");
  CHECK_FALSE(plp.value_or(ChargeSource {}).blocks.has_value());
  CHECK(plp.value_or(ChargeSource {}).covers(make_uid<Block>(7)));

  const auto blocks = parse_charge_source(
      "B",
      "demand('B_dem').load - generator('P').generation <= 0, "
      "for(block in {3, 4})");
  REQUIRE(blocks.has_value());
  CHECK(blocks.value_or(ChargeSource {}).covers(make_uid<Block>(3)));
  CHECK_FALSE(blocks.value_or(ChargeSource {}).covers(make_uid<Block>(1)));

  const auto plexos = parse_charge_source(
      "BAT_X",
      R"(1 * battery("BAT_X").charge - 1 * generator("PV_X").generation <= 0)");
  CHECK(plexos.value_or(ChargeSource {}).generator == "PV_X");

  // Other batteries, other coefficients and range lists: not recognised.
  CHECK_FALSE(parse_charge_source(
                  "B2", "demand('B_dem').load - generator('P').generation <= 0")
                  .has_value());
  CHECK_FALSE(
      parse_charge_source(
          "B", "demand('B_dem').load - 2 * generator('P').generation <= 0")
          .has_value());
  CHECK_FALSE(parse_charge_source(
                  "B",
                  "demand('B_dem').load - generator('P').generation <= 0, "
                  "for(block in {1..4})")
                  .has_value());
}

TEST_CASE(
    "auto_relax_unchargeable_close follows co-located charge "
    "sources")  // NOLINT
{
  // pmax_charge = 20 everywhere, but the battery charges only from plant
  // `pv`, which is off (pmax = 0) in stage 1.
  auto bat = scc_battery();
  bat.pmax_charge = 20.0;
  const auto add_pv = [](System& sys, bool with_uc, std::string expr)
  {
    sys.generator_array.push_back(Generator {
        .uid = Uid {2},
        .name = "pv",
        .bus = Uid {1},
        .pmax =
            TBRealFieldSched {
                std::vector<std::vector<double>> {
                    {0.0, 0.0, 0.0, 0.0},
                    {30.0, 30.0, 30.0, 30.0},
                },
            },
        .gcost = 0.0,
        .capacity = 100.0,
    });
    if (with_uc) {
      sys.user_constraint_array.push_back(UserConstraint {
          .uid = Uid {1},
          .name = "bat_charge_source",
          .expression = std::move(expr),
      });
    }
  };
  const std::string plp_expr =
      "demand('bat_dem').load - generator('pv').generation <= 0";

  SUBCASE("plp2gtopt charge_source user constraint")
  {
    const auto off =
        scc_solve(bat, {}, [&](System& s) { add_pv(s, true, plp_expr); });
    CHECK(scc_is_equal(off.close[0]));
    CHECK_FALSE(off.optimal);
    const auto on =
        scc_solve(bat, true, [&](System& s) { add_pv(s, true, plp_expr); });
    CHECK(scc_is_le(on.close[0]));
    CHECK(scc_is_equal(on.close[1]));
    REQUIRE(on.optimal);
    CHECK(on.efin[0] <= scc_eini + 1e-7);
  }
  SUBCASE("plexos2gtopt battery charge form")
  {
    const auto on = scc_solve(
        bat,
        true,
        [&](System& s)
        {
          add_pv(
              s,
              true,
              R"(1 * battery("bat").charge - 1 * generator("pv").generation <= 0)");
        });
    CHECK(scc_is_le(on.close[0]));
    REQUIRE(on.optimal);
  }
  SUBCASE("Battery.source_generator")
  {
    auto coupled = bat;
    coupled.source_generator = Name {"pv"};
    const auto on =
        scc_solve(coupled, true, [&](System& s) { add_pv(s, false, {}); });
    CHECK(scc_is_le(on.close[0]));
    CHECK(scc_is_equal(on.close[1]));
    REQUIRE(on.optimal);
  }
  SUBCASE("uncoupled plant: the battery can charge, no relaxation")
  {
    const auto on =
        scc_solve(bat, true, [&](System& s) { add_pv(s, false, {}); });
    CHECK(scc_is_equal(on.close[0]));
    REQUIRE(on.optimal);
  }
}

TEST_CASE("auto_relax_unchargeable_close: full start")  // NOLINT
{
  // eini == emax and no charge capability in the last block of stage 1:
  // ending back at eini needs a level above emax before that block.
  auto bat = scc_battery({}, 100.0);
  bat.pmax_charge = TBRealFieldSched {
      std::vector<std::vector<double>> {
          {20.0, 20.0, 20.0, 0.0},
          {20.0, 20.0, 20.0, 20.0},
      },
  };
  const auto off = scc_solve(bat);
  CHECK(scc_is_equal(off.close[0]));
  CHECK_FALSE(off.optimal);

  const auto on = scc_solve(bat, true);
  CHECK(scc_is_le(on.close[0]));
  CHECK(scc_is_equal(on.close[1]));  // stage 2 charges in its last block
  REQUIRE(on.optimal);
  CHECK(on.efin[0] <= 100.0 + 1e-7);

  // Below the full-start threshold the equal close holds: not relaxed.
  auto half = bat;
  half.eini = 50.0;
  const auto h = scc_solve(half, true);
  CHECK(scc_is_equal(h.close[0]));
  REQUIRE(h.optimal);

  // An explicit le relaxes it too.
  auto le = bat;
  le.cycle_close = CycleCloseSched {std::vector<Name> {"le"}};
  const auto l = scc_solve(le);
  CHECK(scc_is_le(l.close[0]));
  REQUIRE(l.optimal);
}

namespace
{

/// Five one-hour-block stages (2 blocks each); cheap energy only in
/// stage 1, a 100 $/MWh peaker afterwards.  Daily-cycle battery (no
/// state variable), lossless, empty at the start.
[[nodiscard]] std::string scc_mixed_json(std::string_view cycle_close,
                                         std::string_view phases)
{
  return std::format(R"({{
    "options": {{"annual_discount_rate": 0.0, "output_format": "csv",
                "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1}}}},
    "simulation": {{
      "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                      {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}},
                      {{"uid": 5, "duration": 1}}, {{"uid": 6, "duration": 1}},
                      {{"uid": 7, "duration": 1}}, {{"uid": 8, "duration": 1}},
                      {{"uid": 9, "duration": 1}}, {{"uid": 10, "duration": 1}}],
      "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}},
                      {{"uid": 2, "first_block": 2, "count_block": 2}},
                      {{"uid": 3, "first_block": 4, "count_block": 2}},
                      {{"uid": 4, "first_block": 6, "count_block": 2}},
                      {{"uid": 5, "first_block": 8, "count_block": 2}}],
      {}
      "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
    "system": {{
      "name": "mixed_close",
      "bus_array": [{{"uid": 1, "name": "b1"}}],
      "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 10}}],
      "generator_array": [
        {{"uid": 1, "name": "cheap", "bus": "b1", "gcost": 10,
         "pmax": [[100, 100], [0, 0], [0, 0], [0, 0], [0, 0]],
         "capacity": 100}},
        {{"uid": 2, "name": "peaker", "bus": "b1", "gcost": 100,
         "capacity": 100}}],
      "battery_array": [{{"uid": 1, "name": "bat", "bus": "b1",
        "annual_standing_loss": 0, "eini": 0,
        "input_efficiency": 1, "output_efficiency": 1,
        "emin": 0, "emax": 50, "capacity": 50,
        "pmax_charge": 50, "pmax_discharge": 50,
        "cycle_close": {}}}]}}
  }})",
                     phases,
                     cycle_close);
}

}  // namespace

TEST_CASE(
    "cycle_close mixed horizon: none carries the SoC, equal closes the "
    "run")  // NOLINT
{
  // Stages 1-3 `none` carry the SoC; the `equal` close of stage 4 ends
  // that run, so it returns to the START OF THE RUN (stage 1's eini = 0),
  // not to stage 4's own start (3f0340dd68: `none ... none equal` is one
  // cycle over stages 1-4).  Stage 5 `equal` closes on itself.  The
  // battery fills to emax (50 MWh) on cheap energy in stage 1 and serves
  // 50 of the 60 MWh load of stages 2-4; the peaker serves the other 10
  // and all of stage 5.
  Planning base;
  base.merge(parse_planning_json(
      scc_mixed_json(R"(["none", "none", "none", "equal", "equal"])", "")));
  CHECK(validate_planning(base).ok());
  PlanningLP planning_lp(std::move(base));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  const auto& sys = planning_lp.systems().front().front();
  const auto& li = sys.linear_interface();
  // Stage 1: 20 load + 50 charge at 10; stages 2-5: 10 + 20 at 100.
  CHECK(li.get_obj_value() == doctest::Approx((70.0 * 10.0) + (30.0 * 100.0)));

  const auto& bat = sys.elements<BatteryLP>().front();
  const auto& sc0 = sys.scene().scenarios().front();
  const auto& stages = sys.phase().stages();
  REQUIRE(stages.size() == 5);
  const auto& sol = li.get_col_sol();
  for (std::size_t t = 0; t + 1 < stages.size(); ++t) {
    // SoC continuity: each stage starts where the previous one ended.
    CHECK(sol[bat.eini_col_at(sc0, stages[t + 1])]
          == doctest::Approx(sol[bat.efin_col_at(sc0, stages[t])]));
  }
  for (std::size_t t = 0; t < 3; ++t) {
    CHECK_FALSE(bat.find_close_row(sc0, stages[t]).has_value());
  }
  CHECK(sol[bat.efin_col_at(sc0, stages[0])] == doctest::Approx(50.0));
  // Where the peaker's 10 MWh fall within stages 2-4 is degenerate:
  // the level after stage 3 is anywhere in [10, 20].
  const double e3 = sol[bat.efin_col_at(sc0, stages[2])];
  CHECK(e3 >= 10.0 - 1e-7);
  CHECK(e3 <= 20.0 + 1e-7);
  for (std::size_t t = 3; t < 5; ++t) {
    CHECK(bat.find_close_row(sc0, stages[t]).has_value());
  }
  // Stage 4 closes the run: back to the level at the start of stage 1.
  CHECK(sol[bat.efin_col_at(sc0, stages[3])]
        == doctest::Approx(sol[bat.eini_col_at(sc0, stages[0])]));
  CHECK(sol[bat.efin_col_at(sc0, stages[3])] == doctest::Approx(0.0));
  // Stage 5 closes on its own start.
  CHECK(sol[bat.efin_col_at(sc0, stages[4])]
        == doctest::Approx(sol[bat.eini_col_at(sc0, stages[4])]));

  // Default (equal everywhere): no energy moves between stages.
  Planning dflt;
  dflt.merge(parse_planning_json(scc_mixed_json(R"("equal")", "")));
  PlanningLP dflt_lp(std::move(dflt));
  REQUIRE(dflt_lp.resolve().has_value());
  CHECK(dflt_lp.systems().front().front().linear_interface().get_obj_value()
        == doctest::Approx((20.0 * 10.0) + (80.0 * 100.0)));
}

TEST_CASE(
    "cycle_close none carries the SoC across an SDDP phase "
    "boundary")  // NOLINT
{
  // Same horizon, one stage per phase.  The `none` stages link the next
  // phase's start level to their end level (a state variable): the
  // battery must pay for the energy it carries (no free start).
  Planning base;
  base.merge(parse_planning_json(scc_mixed_json(
      R"(["none", "none", "none", "equal", "equal"])",
      R"("phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                         {"uid": 2, "first_stage": 1, "count_stage": 1},
                         {"uid": 3, "first_stage": 2, "count_stage": 1},
                         {"uid": 4, "first_stage": 3, "count_stage": 1},
                         {"uid": 5, "first_stage": 4, "count_stage": 1}],)")));
  CHECK(validate_planning(base).ok());
  PlanningLP planning_lp(std::move(base));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 30;
  sddp_opts.convergence_tol = 1e-6;
  sddp_opts.enable_api = false;
  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const double expected = (60.0 * 10.0) + (40.0 * 100.0);
  CHECK(results->back().upper_bound == doctest::Approx(expected).epsilon(1e-6));
  CHECK(results->back().lower_bound == doctest::Approx(expected).epsilon(1e-6));

  // Phases 1-3 end with `none`: their battery efin is a state variable
  // with a dependent in the next phase; phase 4 (equal) has none.
  const auto& sim = planning_lp.simulation();
  const auto bat_deps = [&](Index phase)
  {
    std::size_t n = 0;
    for (const auto& [key, svar] :
         sim.state_variables(first_scene_index(), PhaseIndex {phase}))
    {
      if (key.class_name == "Battery") {
        n += svar.dependent_variables().size();
      }
    }
    return n;
  };
  CHECK(bat_deps(0) == 1);
  CHECK(bat_deps(2) == 1);
  CHECK(bat_deps(3) == 0);
}
