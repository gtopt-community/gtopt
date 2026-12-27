// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_typical_period_cyclic_storage.cpp
 * @brief     Cyclic (daily_cycle) storages on periodic stages (V2)
 * @date      2026-11-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Under `model_options.periodic_storage = true` a `daily_cycle` storage
 * (battery default, or a reservoir declared cyclic) on a periodic stage
 * closes its level within the period and is not a state: its start level
 * is a fresh free column per stage (not the previous stage's end, not
 * `eini`).  A reservoir with `eini` starts and ends every stage there, with
 * or without the option.  With the option off (default) the legacy chain is
 * kept.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "typical_period_storage_cases.hpp"

using namespace gtopt;

namespace typical_period_cyclic_test
{
namespace
{

constexpr std::string_view kOptOn = R"(, "periodic_storage": true)";

/// Two typical days (2 × 1 h), dear hour FIRST (100 / 1 $/MWh), load
/// 10 MW, battery emax 20 in day 1 and 5 in day 2.
[[nodiscard]] std::string two_day_json(std::string_view stage_extra,
                                       std::string_view bat_extra,
                                       std::string_view model_extra = kOptOn)
{
  return std::format(
      R"({{ {},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2 {}}},
                    {{"uid": 2, "first_block": 2, "count_block": 2 {}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "tp_chain",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": "b1",
                          "gcost": [[100, 1], [100, 1]], "capacity": 1000}}],
    "battery_array": [{{"uid": 1, "name": "bess", "bus": 1,
                        "input_efficiency": 1, "output_efficiency": 1,
                        "annual_standing_loss": 0,
                        "emin": 0, "emax": [[20, 20], [5, 5]],
                        "pmax_charge": 100, "pmax_discharge": 100,
                        "capacity": 20, "daily_cycle": true {}}}]}}
}})",
      typical_period_test::options(model_extra),
      stage_extra,
      stage_extra,
      bat_extra);
}

constexpr std::string_view kPeriodic = R"(, "period_hours": 2)";

[[nodiscard]] bool has_warning(Planning p, std::string_view needle)
{
  const auto res = validate_planning(p);
  return std::ranges::any_of(res.warnings,
                             [needle](const std::string& w)
                             { return w.contains(needle); });
}

}  // namespace
}  // namespace typical_period_cyclic_test

TEST_CASE(  // NOLINT
    "Typical period - daily_cycle start level is free per periodic stage")
{
  using namespace typical_period_cyclic_test;
  using typical_period_test::solve_obj;
  // Periodic: day 1 starts at 10 and discharges into the dear hour
  // (20 $); day 2 starts at 5: 5·100 + 15·1 = 515.  Total 535.
  CHECK(solve_obj(two_day_json(kPeriodic, "")) == doctest::Approx(535.0));
  // Non-periodic (unchanged): eini_2 = efin_1 = eini_1 ≤ 5: 2·515.
  CHECK(solve_obj(two_day_json("", "")) == doctest::Approx(1030.0));

  // `eini` does not pin a periodic start level ...
  constexpr std::string_view eini0 = R"(, "eini": 0)";
  CHECK(solve_obj(two_day_json(kPeriodic, eini0)) == doctest::Approx(535.0));
  // ... but still pins the chronological one: no discharge in the dear
  // hour of day 1 nor (chained) day 2: 2·(10·100 + 10·1).
  CHECK(solve_obj(two_day_json("", eini0)) == doctest::Approx(2020.0));
}

TEST_CASE(  // NOLINT
    "Typical period - periodic_storage off keeps the legacy chain")
{
  using namespace typical_period_cyclic_test;
  using typical_period_test::solve_obj;
  // Option unset / false: the periodic stages chain like chronological
  // ones (eini_2 = efin_1 = eini_1 ≤ 5) and `eini` pins the start.
  for (const std::string_view off :
       {std::string_view {},
        std::string_view {R"(, "periodic_storage": false)"}})
  {
    CAPTURE(off);
    CHECK(solve_obj(two_day_json(kPeriodic, "", off))
          == doctest::Approx(1030.0));
    CHECK(solve_obj(two_day_json(kPeriodic, R"(, "eini": 0)", off))
          == doctest::Approx(2020.0));
  }
}

TEST_CASE(  // NOLINT
    "Typical period - short daily_cycle battery stays cyclic, no state")
{
  using namespace typical_period_test;
  // Default battery (daily_cycle) on the two-stage case: it cannot carry
  // energy from the cheap to the dear stage: 200 + 200·100.
  const TwoStageCase c {.n = 10.0};
  const auto s = solve_two_stage<BatteryLP>(battery_json(c, ""));
  CHECK(s.obj == doctest::Approx(20'200.0));
  CHECK_FALSE(s.efin_is_state);
  for (const auto& lv : s.stages) {
    CHECK(lv.efin == doctest::Approx(lv.eini));  // closes per period
  }
}

TEST_CASE(  // NOLINT
    "Typical period - reservoir declared cyclic closes within the period")
{
  using namespace typical_period_test;
  // daily_cycle reservoir: stage 1 turbines its whole inflow (200, no
  // thermal), stage 2 turbines 200 and burns 400·100.
  for (const bool point : {false, true}) {
    CAPTURE(point);
    const TwoStageCase c {.n = 10.0, .point = point};
    const auto s = solve_two_stage<ReservoirLP>(
        reservoir_json(c, R"(, "daily_cycle": true)"));
    CHECK(s.obj == doctest::Approx(40'000.0));
    CHECK_FALSE(s.efin_is_state);
    for (const auto& lv : s.stages) {
      CHECK(lv.efin == doctest::Approx(lv.eini));
    }
  }
  // The same reservoir as a state storage moves water across stages.
  const TwoStageCase c {.n = 10.0};
  const auto st = solve_two_stage<ReservoirLP>(reservoir_json(c, ""));
  CHECK(st.obj == doctest::Approx(25'150.0));
  CHECK(st.efin_is_state);
}

TEST_CASE(  // NOLINT
    "Typical period - cyclic reservoir starts and ends at eini every stage")
{
  using namespace typical_period_test;
  // `eini` = 40 with a band of 150 in stage 1 and 30 in stage 2: the pond
  // starts and ends stage 1 at 40, stage 2 at the top of its band.
  const auto pond_json = [](const TwoStageCase& c)
  {
    auto json = reservoir_json(c, R"(, "daily_cycle": true)");
    constexpr std::string_view from = R"("emin": 0, "emax": 150, "eini": 0)";
    const auto at = json.find(from);
    REQUIRE(at != std::string::npos);
    return json.replace(
        at,
        from.size(),
        R"("emin": 0, "emax": [[150, 150], [30, 30]], "eini": 40)");
  };
  constexpr std::array levels {40.0, 30.0};

  SUBCASE("one phase")
  {
    for (const bool periodic : {false, true}) {
      CAPTURE(periodic);
      const auto s = solve_two_stage<ReservoirLP>(
          pond_json(TwoStageCase {.n = 10.0, .periodic_storage = periodic}));
      CHECK_FALSE(s.efin_is_state);
      REQUIRE(s.stages.size() == levels.size());
      for (const auto& [stage, level] : std::views::zip(s.stages, levels)) {
        CHECK(stage.eini == doctest::Approx(level));
        CHECK(stage.efin == doctest::Approx(level));
      }
    }
  }

  SUBCASE("one phase per stage: the start column is fixed")
  {
    Planning base;
    base.merge(parse_planning_json(
        pond_json(TwoStageCase {.n = 10.0, .phases = true})));
    PlanningLP plp(std::move(base));
    auto& systems = plp.systems().front();
    REQUIRE(systems.size() == levels.size());
    for (auto&& [sys, level] : std::views::zip(systems, levels)) {
      const auto& li = sys.linear_interface();
      const auto& rsv = sys.elements<ReservoirLP>().front();
      const auto col = rsv.eini_col_at(sys.scene().scenarios().front(),
                                       sys.phase().stages().front());
      CHECK(li.get_col_low()[col] == doctest::Approx(level));
      CHECK(li.get_col_upp()[col] == doctest::Approx(level));
    }
  }
}

namespace typical_period_cyclic_test
{
namespace
{

/// Solve @p planning with SDDP and with a two-level cascade; both must
/// reach @p cost [$], the cost of the same case as one LP.
void check_sddp_and_cascade(const Planning& planning, double cost)
{
  {
    PlanningLP plp(planning);
    const auto [lb, ub] = typical_period_test::solve_sddp_bounds(plp);
    CHECK(lb == doctest::Approx(cost).epsilon(1e-4));
    CHECK(ub == doctest::Approx(cost).epsilon(1e-4));
  }
  PlanningLP plp(planning);
  auto opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 5;
  opts.apertures = std::vector<Uid> {};
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"first"},
      },
      CascadeLevel {
          .name = OptName {"second"},
      },
  };
  CascadePlanningMethod solver(opts, std::move(cascade));
  REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
  REQUIRE(solver.level_stats().size() == 2);
  for (const auto& level : solver.level_stats()) {
    CHECK(level.upper_bound == doctest::Approx(cost).epsilon(1e-4));
  }
}

/// Two equal weeks of two typical days, one cycle group per week and ten
/// repetitions of each 2 h day; one phase, or one phase per week.
///   Sunday:   inflow 15 /h, load 10 MW, thermal 1 $/MWh
///   work day: inflow  5 /h, load 30 MW, thermal 100 $/MWh
/// Pond of 150 that starts at 50, turbine 1 MW per unit flow.
[[nodiscard]] std::string two_week_pond_json(bool phases,
                                             std::string_view method)
{
  const std::string_view phase_array = phases
      ? R"(, "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 2},
                             {"uid": 2, "first_stage": 2, "count_stage": 2}])"
      : "";
  return std::format(
      R"({{ {},
  "simulation": {{
    "block_array": [
      {{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}},
      {{"uid": 3, "duration": 10}}, {{"uid": 4, "duration": 10}},
      {{"uid": 5, "duration": 10}}, {{"uid": 6, "duration": 10}},
      {{"uid": 7, "duration": 10}}, {{"uid": 8, "duration": 10}}],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 2, "period_hours": 2,
        "cycle_group": 1}},
      {{"uid": 2, "first_block": 2, "count_block": 2, "period_hours": 2,
        "cycle_group": 1}},
      {{"uid": 3, "first_block": 4, "count_block": 2, "period_hours": 2,
        "cycle_group": 2}},
      {{"uid": 4, "first_block": 6, "count_block": 2, "period_hours": 2,
        "cycle_group": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}] {}}},
  "system": {{
    "name": "two_week_pond",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[10, 10], [30, 30], [10, 10], [30, 30]]}}],
    "generator_array": [
      {{"uid": 9, "name": "thermal", "bus": "b1", "capacity": 1000,
        "gcost": [[1, 1], [100, 100], [1, 1], [100, 100]]}},
      {{"uid": 1, "name": "hyd", "bus": "b1", "gcost": 0,
        "capacity": 1000}}],
    "junction_array": [{{"uid": 1, "name": "j1"}},
                       {{"uid": 2, "name": "j2", "drain": true}}],
    "waterway_array": [{{"uid": 1, "name": "ww1", "junction_a": 1,
                         "junction_b": 2, "fmin": 0, "fmax": 500}}],
    "flow_array": [{{"uid": 1, "name": "q_in", "direction": 1, "junction": 1,
                     "discharge": [[[15, 15], [5, 5], [15, 15], [5, 5]]]}}],
    "reservoir_array": [{{"uid": 1, "name": "rsv", "junction": 1,
                          "flow_conversion_rate": 1, "capacity": 150,
                          "emin": 0, "emax": 150, "eini": 50,
                          "spillway_cost": 0, "spill_mode": "free",
                          "daily_cycle": true}}],
    "turbine_array": [{{"uid": 1, "name": "tur", "waterway": 1,
                        "generator": 1, "production_factor": 1.0}}]
  }}
}})",
      typical_period_test::options(kOptOn, method),
      phase_array);
}

}  // namespace
}  // namespace typical_period_cyclic_test

TEST_CASE(  // NOLINT
    "Typical period - full cyclic reservoir costs the same in every method")
{
  using namespace typical_period_test;
  using namespace typical_period_cyclic_test;
  // Pond full at `eini` = 150, inflow 20 /h in the first hour only, turbine
  // 10 /h.  The day must start and end full: the first hour turbines 10 and
  // spills 10, the second one turbines nothing.  Ten days per stage:
  //   stage 1 (10 MW, 1 $/MWh):    10 MWh x 10          =    100 $
  //   stage 2 (30 MW, 100 $/MWh): (20 + 30) MWh x 10    = 50 000 $
  // A free level would store the 10 and save 10 MWh a day.
  const auto pond_json = [](const TwoStageCase& c, std::string_view fmax)
  {
    auto json = reservoir_json(
        c,
        R"(, "daily_cycle": true, "spillway_cost": 0, "spill_mode": "free")");
    const auto put = [&json](std::string_view from, std::string_view to)
    {
      const auto at = json.find(from);
      REQUIRE(at != std::string::npos);
      json.replace(at, from.size(), to);
    };
    put(R"("eini": 0)", R"("eini": 150)");
    put(R"("discharge": 10)", R"("discharge": [[[20, 0], [20, 0]]])");
    put(R"("fmax": 500)", std::format(R"("fmax": {})", fmax));
    return json;
  };
  const auto check_methods = [&](std::string_view fmax, double cost)
  {
    CAPTURE(fmax);
    const auto mono =
        solve_two_stage<ReservoirLP>(pond_json(TwoStageCase {}, fmax));
    CHECK(mono.obj == doctest::Approx(cost).epsilon(1e-4));
    for (const auto& stage : mono.stages) {
      CHECK(stage.eini == doctest::Approx(150.0));
      CHECK(stage.efin == doctest::Approx(150.0));
    }

    const TwoStageCase phases {.phases = true, .method = "sddp"};
    Planning sddp_case;
    sddp_case.merge(parse_planning_json(pond_json(phases, fmax)));
    check_sddp_and_cascade(sddp_case, cost);
  };

  // Inflow above the turbine: the rest is spilled.
  check_methods("10", 50'100.0);
  // Turbine out of service in stage 2: the whole inflow is spilled there
  // (60 MWh x 10 days x 100 $/MWh) and the pond stays full.
  check_methods("[[10, 10], [0, 0]]", 60'100.0);
}

TEST_CASE(  // NOLINT
    "Typical period - cyclic reservoir over a Sunday and a work day")
{
  using namespace typical_period_test;
  using namespace typical_period_cyclic_test;
  // The week starts and ends at `eini` = 50; a single day need not close.
  // Each Sunday stores the 10 it cannot use, up to the maximum of 150 after
  // ten of them, and each work day turbines 10 + 10 of its 60 MWh:
  // (60 - 20) MWh x 10 days x 100 $ = 40 000 $ a week.  Days closed one by
  // one would spill the 10 (50 000 $); a free start would store 15 a day
  // (35 050 $).
  constexpr double cost = 2 * 40'000.0;
  const auto s = solve_two_stage<ReservoirLP>(
      two_week_pond_json(/*phases=*/false, "monolithic"));
  CHECK(s.obj == doctest::Approx(cost).epsilon(1e-4));
  CHECK_FALSE(s.efin_is_state);
  REQUIRE(s.stages.size() == 4);
  for (const std::size_t week : {0, 1}) {
    CAPTURE(week);
    const auto& sunday = s.stages[2 * week];
    const auto& work_day = s.stages[(2 * week) + 1];
    CHECK(sunday.eini == doctest::Approx(50.0));
    // Inflow minus turbined water of one day: +10 and -10, ten times each.
    CHECK(sunday.efin - sunday.eini == doctest::Approx(10.0));
    CHECK(work_day.eini == doctest::Approx(150.0));
    CHECK(work_day.efin - work_day.eini == doctest::Approx(-10.0));
  }

  // One phase per week: the second one starts at `eini` again.
  Planning weeks;
  weeks.merge(parse_planning_json(two_week_pond_json(/*phases=*/true, "sddp")));
  check_sddp_and_cascade(weeks, cost);
}

TEST_CASE(  // NOLINT
    "Typical period - periodic_storage guard-rail warnings")
{
  using namespace typical_period_cyclic_test;
  {
    // daily_cycle battery with eini on periodic stages: eini ignored
    Planning p;
    p.merge(parse_planning_json(two_day_json(kPeriodic, R"(, "eini": 0)")));
    CHECK(has_warning(p, "eini / efin are ignored"));
  }
  {
    // the option is set but no stage is periodic
    Planning p;
    p.merge(parse_planning_json(two_day_json("", "")));
    CHECK(has_warning(p, "has no effect"));
  }
  {
    // option off: no periodic_storage warning
    Planning p;
    p.merge(parse_planning_json(
        two_day_json(kPeriodic, R"(, "eini": 0)", std::string_view {})));
    CHECK_FALSE(has_warning(p, "eini / efin are ignored"));
    CHECK_FALSE(has_warning(p, "has no effect"));
  }
}

TEST_CASE(  // NOLINT
    "Typical period - contradictory storage flags are warned")
{
  using namespace typical_period_test;
  const TwoStageCase c {.n = 10.0};
  const auto warned = [](const std::string& json)
  {
    Planning p;
    p.merge(parse_planning_json(json));
    const auto res = validate_planning(p);
    const auto hit = [](const std::string& w)
    { return w.contains("contradict"); };
    return std::ranges::any_of(res.warnings, hit)
        || std::ranges::any_of(res.errors, hit);
  };
  const auto rejected = [](const std::string& json)
  {
    Planning p;
    p.merge(parse_planning_json(json));
    const auto res = validate_planning(p);
    return std::ranges::any_of(res.errors,
                               [](const std::string& w)
                               { return w.contains("contradict"); });
  };
  // Reservoir: explicit daily_cycle + use_state_variable is an error
  CHECK(rejected(reservoir_json(
      c, R"(, "daily_cycle": true, "use_state_variable": true)")));
  CHECK_FALSE(rejected(reservoir_json(
      c, R"(, "daily_cycle": true, "use_state_variable": false)")));
  // explicit daily_cycle with the class-default state (a
  // --ror-as-reservoirs promotion, a DCMod=2 tank): no request for a
  // state, nothing to warn (master warned spuriously)
  CHECK_FALSE(warned(reservoir_json(c, R"(, "daily_cycle": true)")));
  // cycle_window on an explicit state storage: error; on the default
  // state: warning; without a state: accepted
  CHECK(rejected(reservoir_json(
      c, R"(, "cycle_window": 24, "use_state_variable": true)")));
  CHECK_FALSE(rejected(reservoir_json(c, R"(, "cycle_window": 24)")));
  CHECK(warned(reservoir_json(c, R"(, "cycle_window": 24)")));
  CHECK_FALSE(warned(reservoir_json(
      c, R"(, "cycle_window": 24, "use_state_variable": false)")));
  CHECK_FALSE(warned(reservoir_json(c, "")));
  // Battery: daily_cycle defaults to true, so use_state_variable alone
  // is void (the battery stays cyclic) — warned; explicit
  // daily_cycle = false makes it a state storage — not warned.
  CHECK(warned(battery_json(c, R"(, "use_state_variable": true)")));
  CHECK(rejected(
      battery_json(c, R"(, "daily_cycle": true, "use_state_variable": true)")));
  CHECK_FALSE(warned(battery_json(
      c, R"(, "daily_cycle": false, "use_state_variable": true)")));
  CHECK_FALSE(warned(battery_json(c, "")));
}

TEST_CASE(  // NOLINT
    "Typical period - battery use_state_variable alone stays cyclic")
{
  using namespace typical_period_test;
  // The default is NOT flipped by use_state_variable: the battery keeps
  // daily_cycle (no state, closes per period) and solves like the
  // default battery (20 200), while daily_cycle = false makes it a
  // state storage (10 300).
  const TwoStageCase c {.n = 10.0};
  const auto s = solve_two_stage<BatteryLP>(
      battery_json(c, R"(, "use_state_variable": true)"));
  CHECK(s.obj == doctest::Approx(20'200.0));
  CHECK_FALSE(s.efin_is_state);
  const auto st = solve_two_stage<BatteryLP>(
      battery_json(c, R"(, "daily_cycle": false, "use_state_variable": true)"));
  CHECK(st.obj == doctest::Approx(10'300.0));
  CHECK(st.efin_is_state);
}

TEST_CASE(  // NOLINT
    "Typical period - cycle_window boundaries are real hours "
    "(#1214)")
{
  // One typical 4 h period (period_hours = 4) of four blocks weighted
  // 10 each: every block is 1 REAL hour.  cycle_window = 2 h closes the
  // level once inside the stage (after block 2).  The windows used to be
  // laid on the weights (10, 20, 30: all multiples of 2) — a close after
  // EVERY block.
  const auto rows = [](double window)
  {
    const auto json = std::format(
        R"({{
  "options": {{"annual_discount_rate": 0.0,
               "model_options": {{"use_single_bus": true,
                                  "scale_objective": 1,
                                  "demand_fail_cost": 1000}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}},
                    {{"uid": 3, "duration": 10}}, {{"uid": 4, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 4,
                      "chronological": true, "period_hours": 4}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "tp_cycle_window",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[10, 30, 10, 30]]}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": "b1",
                          "gcost": 10, "capacity": 100}}],
    "battery_array": [{{"uid": 1, "name": "bat", "bus": "b1", "emin": 0,
                        "emax": 100, "eini": 0, "capacity": 100,
                        "use_state_variable": false, "daily_cycle": false,
                        "cycle_window": {}}}]}}
}})",
        window);
    Planning p;
    p.merge(parse_planning_json(json));
    PlanningLP plp(std::move(p));
    return plp.system(SceneIndex {0}, PhaseIndex {0})
        .linear_interface()
        .get_numrows();
  };
  CHECK(rows(2.0) == rows(0.0) + 1);
}
