// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_typical_period_state_storage.cpp
 * @brief     State storages on periodic stages: one-cycle balance,
 *            stage end s + n·Δ_cycle, SDDP state = stage end (V3)
 * @date      2026-11-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Under `model_options.periodic_storage = true` a state storage
 * (reservoir, LNG terminal, a battery declared `daily_cycle = false,
 * use_state_variable = true`) is NOT periodic: on a stage standing for
 * n repetitions of its typical period the levels inside the cycle are
 * those of ONE cycle (real Δt), the stage-end state is
 * efin = s + n·(x_{N−1} − s), and the bounds hold on the first and the
 * last (⌈n⌉-th) repetition.  No closure row ties its end to its start.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"
#include "typical_period_storage_cases.hpp"

using namespace gtopt;

namespace typical_period_state_test
{
namespace
{

constexpr std::string_view kState =
    R"(, "daily_cycle": false, "use_state_variable": true)";

/// One stage: prices 1 / 100 inside the 2 h period, load 10 MW, 15 MWh
/// state battery, `n` repetitions.
[[nodiscard]] std::string one_stage_json(double n,
                                         bool point,
                                         std::string_view model_extra)
{
  return std::format(
      R"({{ {},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": {} {}}},
                    {{"uid": 2, "duration": {} {}}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2,
                      "period_hours": 2 {}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "tp_state_battery",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": "b1",
                          "gcost": [[1, 100]], "capacity": 1000}}],
    "battery_array": [{{"uid": 1, "name": "bess", "bus": 1,
                        "input_efficiency": 1, "output_efficiency": 1,
                        "annual_standing_loss": 0,
                        "emin": 0, "emax": 15, "eini": 0,
                        "pmax_charge": 100, "pmax_discharge": 100,
                        "capacity": 15 {}}}]}}
}})",
      typical_period_test::options(model_extra),
      n,
      point ? R"(, "time": 0.5)" : "",
      n,
      point ? R"(, "time": 1.5)" : "",
      point ? R"(, "sampling": "point")" : "",
      kState);
}

}  // namespace
}  // namespace typical_period_state_test

TEST_CASE(  // NOLINT
    "Typical period - state battery cycle scales linearly with n")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // Per cycle: charge 10 MWh at 1 $, serve the dear hour: 20 $; n
  // cycles: 20·n.
  constexpr std::string_view on = R"(, "periodic_storage": true)";
  for (const bool point : {false, true}) {
    CAPTURE(point);
    CHECK(solve_obj(one_stage_json(1.0, point, on)) == doctest::Approx(20.0));
    CHECK(solve_obj(one_stage_json(10.0, point, on)) == doctest::Approx(200.0));
    // non-integer n
    CHECK(solve_obj(one_stage_json(4.35, point, on))
          == doctest::Approx(20.0 * 4.35));
  }
}

TEST_CASE(  // NOLINT
    "Typical period - periodic_storage off keeps the stretched balance")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // Legacy rule: the weighted durations (10 h + 10 h) are one stretched
  // sequence: the 15 MWh battery shifts 15 MWh once:
  // (100 + 15)·1 + (100 − 15)·100 = 8615.
  CHECK(solve_obj(one_stage_json(10.0, false, "")) == doctest::Approx(8'615.0));
  CHECK(solve_obj(one_stage_json(10.0, false, R"(, "periodic_storage": false)"))
        == doctest::Approx(8'615.0));
}

TEST_CASE(  // NOLINT
    "Typical period - large state battery carries energy across stages")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // Stage 1 cheap, stage 2 dear, 10 repetitions each.  The battery fills
  // to 100 MWh over stage 1 (Δ = 10 per cycle) and empties over stage 2:
  //   stage 1: (200 + 100)·1 = 300;  stage 2: (200 − 100)·100 = 10000.
  for (const bool point : {false, true}) {
    CAPTURE(point);
    const TwoStageCase c {.n = 10.0, .point = point};
    const auto s = solve_two_stage<BatteryLP>(battery_json(c, kState));
    CHECK(s.obj == doctest::Approx(10'300.0));
    CHECK(s.efin_is_state);
    REQUIRE(s.stages.size() == 2);
    // not periodic: the stage end differs from its start
    CHECK(s.stages[0].eini == doctest::Approx(0.0));
    CHECK(s.stages[0].efin == doctest::Approx(100.0));
    CHECK(s.stages[1].eini == doctest::Approx(100.0));
    CHECK(s.stages[1].efin == doctest::Approx(0.0));
    for (const auto& lv : s.stages) {
      check_state_stage(lv, 10.0, 0.0, 100.0);
    }
  }
}

TEST_CASE(  // NOLINT
    "Typical period - reservoir is a state storage on periodic stages")
{
  using namespace typical_period_test;
  // Inflow 20 per cycle (200 per stage).  Stage 1 (load 200 MWh, 1 $)
  // stores 150 (Δ = 15 per cycle) and burns 150 thermal; stage 2 (load
  // 600, 100 $) turbines 200 + 150: thermal 250·100.  150 + 25000.
  for (const bool point : {false, true}) {
    CAPTURE(point);
    const TwoStageCase c {
        .n = 10.0,
        .point = point,
        .bounds = "first_last",
    };
    const auto s = solve_two_stage<ReservoirLP>(reservoir_json(c, ""));
    CHECK(s.obj == doctest::Approx(25'150.0));
    CHECK(s.efin_is_state);
    REQUIRE(s.stages.size() == 2);
    CHECK(s.stages[0].efin == doctest::Approx(150.0));
    for (const auto& lv : s.stages) {
      check_state_stage(lv, 10.0, 0.0, 150.0);
    }
  }
}

TEST_CASE(  // NOLINT
    "Typical period - LNG terminal is a state storage on periodic stages")
{
  using namespace typical_period_test;
  // Delivery 200 m³ in stage 1 (20 per cycle at the stage rate), gas
  // unit 1 m³/MWh.  Stage 1 stores 150, burns 50 (thermal 150·1);
  // stage 2 burns 150 (thermal 450·100).  150 + 45000.
  for (const bool point : {false, true}) {
    CAPTURE(point);
    const TwoStageCase c {.n = 10.0, .point = point};
    const auto s = solve_two_stage<LngTerminalLP>(lng_json(c, ""));
    CHECK(s.obj == doctest::Approx(45'150.0));
    CHECK(s.efin_is_state);
    REQUIRE(s.stages.size() == 2);
    CHECK(s.stages[0].efin == doctest::Approx(150.0));
    for (const auto& lv : s.stages) {
      check_state_stage(lv, 10.0, 0.0, 150.0);
    }
  }
}

TEST_CASE(  // NOLINT
    "Typical period - state storage bounds hold on the last repetition")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // Stage 1 with n = 4.35 (non-integer): the battery may end stage 1 at
  // most at emax, i.e. Δ ≤ 100 / 4.35, and every level of the last
  // (5th) repetition stays ≤ emax.
  const TwoStageCase c {.n = 4.35};
  const auto s = solve_two_stage<BatteryLP>(battery_json(c, kState));
  REQUIRE(s.stages.size() == 2);
  CHECK(s.stages[0].efin <= 100.0 + 1e-6);
  for (const auto& lv : s.stages) {
    check_state_stage(lv, 4.35, 0.0, 100.0);
  }
}

TEST_CASE(  // NOLINT
    "Typical period - 2-phase SDDP of state storages equals monolithic")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  for (const bool point : {false, true}) {
    CAPTURE(point);
    const TwoStageCase mono {.n = 10.0, .point = point};
    const TwoStageCase sddp {
        .n = 10.0,
        .point = point,
        .phases = true,
        .method = "sddp",
    };
    {
      const auto m = solve_two_stage<BatteryLP>(battery_json(mono, kState));
      check_sddp_matches<BatteryLP>(battery_json(sddp, kState), m, "Battery");
    }
    {
      const auto m = solve_two_stage<ReservoirLP>(reservoir_json(mono, ""));
      check_sddp_matches<ReservoirLP>(reservoir_json(sddp, ""), m, "Reservoir");
    }
    {
      const auto m = solve_two_stage<LngTerminalLP>(lng_json(mono, ""));
      check_sddp_matches<LngTerminalLP>(lng_json(sddp, ""), m, "LngTerminal");
    }
  }
}

namespace typical_period_state_test
{
namespace
{

/// One stage of n = 10 cycles of 2 h.  The reservoir (emax 100) starts at
/// `eini`; inflow 10 /h in the first hour of the cycle only, turbine up
/// to 5 /h, load 100 MW, thermal 100 $/MWh, spill to the sink at 0.1 $.
[[nodiscard]] std::string full_start_json(double eini,
                                          std::string_view bounds,
                                          std::string_view spill = "")
{
  return std::format(
      R"({{ {},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2,
                      "period_hours": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "tp_full_start",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 100}}],
    "generator_array": [
      {{"uid": 9, "name": "thermal", "bus": "b1", "gcost": 100,
        "capacity": 1000}},
      {{"uid": 1, "name": "hyd", "bus": "b1", "gcost": 0,
        "capacity": 1000}}],
    "junction_array": [{{"uid": 1, "name": "j1"}},
                       {{"uid": 2, "name": "j2", "drain": true}}],
    "waterway_array": [{{"uid": 1, "name": "ww1", "junction_a": 1,
                         "junction_b": 2, "fmin": 0, "fmax": 5}}],
    "flow_array": [{{"uid": 1, "name": "q_in", "direction": 1,
                     "junction": 1, "discharge": [[[10, 0]]]}}],
    "reservoir_array": [{{"uid": 1, "name": "rsv", "junction": 1,
                          "flow_conversion_rate": 1, "capacity": 100,
                          "spillway_cost": 0.1, "spill_profile": "uniform",
                          "emin": 0, "emax": 100, "eini": {} {}}}],
    "turbine_array": [{{"uid": 1, "name": "tur", "waterway": 1,
                        "generator": 1, "production_factor": 1.0}}]}}
}})",
      typical_period_test::options(std::format(
          R"(, "periodic_storage": true, "spill_om_cost": 0,
              "reservoir_periodic_bounds": "{}")",
          bounds)),
      eini,
      spill);
}

}  // namespace
}  // namespace typical_period_state_test

TEST_CASE(  // NOLINT
    "Typical period - last-cycle bounds keep a full start from spilling")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // The turbine takes the whole inflow, 5 /h over 2 h, so the cycle closes
  // on itself: thermal 95 MW x 20 h x 100 $ = 190000 $.  The level is 5
  // above the start after the first hour.  Only the spill cost is compared
  // (the total would hide it in the relative tolerance).
  const auto spill_cost = [](double eini, std::string_view bounds)
  { return solve_obj(full_start_json(eini, bounds)) - 190'000.0; };
  // Full start, both cycles bounded: one spill flow w must keep the first
  // hour at 100, so 10 - 5 - w <= 0: w = 5 /h in both hours, on all ten
  // cycles: 5 x 20 h x 0.1 $.
  CHECK(spill_cost(100.0, "first_last") == doctest::Approx(10.0));
  // Last cycle only: nine cycles lower the level by 2 w each, so
  // (5 - w) - 9 x 2 w <= 0: w = 5/19 /h.
  CHECK(spill_cost(100.0, "last") == doctest::Approx(10.0 / 19.0));
  // 5 below the maximum nothing binds: both forms agree.
  CHECK(std::abs(spill_cost(95.0, "first_last")) < 1e-6);
  CHECK(std::abs(spill_cost(95.0, "last")) < 1e-6);
  // Start and end levels only: the cycle closes on itself at 100, so a
  // full start spills nothing.
  CHECK(std::abs(spill_cost(100.0, "none")) < 1e-6);
}

TEST_CASE(  // NOLINT
    "Typical period - overflow spill reads the level of the last cycle")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  constexpr std::string_view kOverflow =
      R"(, "spill_mode": "overflow", "spillway_capacity": 50)";
  const auto spill_cost = [&](double eini, std::string_view spill)
  { return solve_obj(full_start_json(eini, "last", spill)) - 190'000.0; };
  // Start level 95: no spill, with or without the law.
  CHECK(std::abs(spill_cost(95.0, kOverflow)) < 1e-6);
  // Full start: the water that does not fit still leaves by the spillway.
  // The spill is free by block under the law, so the cheapest one is the
  // spill w of one hour: it lowers each cycle by w, and the peak after the
  // first hour of the last cycle must be <= 100.
  //   first hour:  5 - w - 9 w <= 0  ->  w = 1/2 /h, 10 h x 0.1 $.
  CHECK(spill_cost(100.0, kOverflow) == doctest::Approx(0.5));
}

TEST_CASE(  // NOLINT
    "Typical period - overflow spill rows use the real volume range")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // The block columns are open (the last cycle carries the limits), and the
  // LP stores an open bound as the infinity of the solver (1e20, 1e30).
  // Read as a volume it gave coefficients of Q / 2e20 and a cap of Q / 2.
  constexpr double kQ = 50.0;  // spillway capacity
  constexpr double kSpan = 100.0;  // emax - emin
  constexpr double kShift = 9.0;  // n - 1 repetitions

  for (const auto& solver : solver_test::infinity_solvers()) {
    CAPTURE(solver);
    for (const std::string_view mode : {"overflow", "overflow_mip"}) {
      CAPTURE(mode);
      const auto spill =
          std::format(R"(, "spill_mode": "{}", "spillway_capacity": 50)", mode);
      auto planning = parse_planning_json(full_start_json(95.0, "last", spill));
      planning.options.lp_matrix_options.solver_name = solver;
      const PlanningOptionsLP options {planning.options};
      SimulationLP simulation_lp(planning.simulation, options);
      SystemLP system_lp(planning.system, simulation_lp);
      const auto& lp = system_lp.linear_interface();
      const auto& scenario = simulation_lp.scenarios().front();
      const auto& stage = simulation_lp.stages().front();
      const auto& rsv = system_lp.elements<ReservoirLP>().front();

      const auto& ecols = rsv.energy_cols_at(scenario, stage);
      const auto start = rsv.find_eini_col(scenario, stage);
      const auto* dcols = rsv.find_drain_cols(scenario, stage);
      REQUIRE(start.has_value());
      REQUIRE(dcols != nullptr);
      const auto first = stage.blocks().front().uid();
      const auto last = stage.blocks().back().uid();

      // Level of the last cycle: x_b + 9 (x_last - s), times `factor`.
      const auto check_level = [&](RowIndex row, BlockUid buid, double factor)
      {
        const double at_last = buid == last ? kShift + 1.0 : kShift;
        CHECK(lp.get_coeff(row, ecols.at(last))
              == doctest::Approx(factor * at_last));
        CHECK(lp.get_coeff(row, start.value_or(ColIndex {0}))
              == doctest::Approx(-factor * kShift));
        if (buid != last) {
          CHECK(lp.get_coeff(row, ecols.at(buid)) == doctest::Approx(factor));
        }
      };

      for (const auto buid : {first, last}) {
        CAPTURE(buid);
        const auto found = rsv.find_spill_overflow_row(scenario, stage, buid);
        REQUIRE(found.has_value());
        const auto row = found.value_or(RowIndex {0});
        CHECK(lp.get_coeff(row, dcols->at(buid)) == doctest::Approx(1.0));
        CHECK(lp.get_row_upp()[row] == doctest::Approx(0.0));
        if (mode == "overflow") {
          check_level(row, buid, -kQ / kSpan);
        } else {
          // The level row e - 100 y >= 0 follows the capacity row.
          const RowIndex level_row {row + 1};
          check_level(level_row, buid, 1.0);
          CHECK(lp.get_row_low()[level_row] == doctest::Approx(0.0));
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "Typical period - overflow_mip can spill at the crest of the last cycle")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  // The optimum of the hull above already spills at the crest, so the exact
  // form has the same cost.  With an open bound read as a volume, "at the
  // crest" asked for a level of 1e20 and no spill was possible at all.
  constexpr std::string_view kExact =
      R"(, "spill_mode": "overflow_mip", "spillway_capacity": 50)";
  CHECK(solve_obj(full_start_json(100.0, "last", kExact)) - 190'000.0
        == doctest::Approx(0.5));
}

TEST_CASE(  // NOLINT
    "Typical period - a water right keeps the account of the whole stage")
{
  using namespace typical_period_test;
  // Demand 100 in stage 1, used in block 1 only; the deposits of block 2
  // come after it.  Only the start balance serves the demand, so one more
  // unit is worth one unit of `fail_cost` (1 $), not n = 10 of them.
  const auto right = [](double eini, bool periodic)
  {
    return solve_obj(two_stage_json(
        {
            .periodic_storage = periodic,
        },
        10.0,
        "",
        std::format(R"("volume_right_array": [{{"uid": 1, "name": "vr",
          "emin": 0, "emax": 1000, "eini": {}, "flow_conversion_rate": 1,
          "demand": [100, 0], "fail_cost": 1,
          "fmax": [[100, 0], [0, 0]],
          "saving_rate": [[0, 10], [0, 0]]}}])",
                    eini)));
  };
  CHECK(right(5.0, true) == doctest::Approx(right(5.0, false)));
  CHECK(right(5.0, true) - right(6.0, true) == doctest::Approx(1.0));
}

TEST_CASE(  // NOLINT
    "Typical period - last-cycle bounds hold on the last cycle and stage end")
{
  using namespace typical_period_test;
  for (const double n : {10.0, 4.35}) {
    CAPTURE(n);
    const TwoStageCase c {.n = n, .bounds = "last"};
    const auto s = solve_two_stage<ReservoirLP>(reservoir_json(c, ""));
    REQUIRE(s.stages.size() == 2);
    // the last cycle ends exactly at the stage end
    const double last_rep = n - 1.0;
    for (const auto& lv : s.stages) {
      REQUIRE_FALSE(lv.x.empty());
      const double delta = lv.x.back() - lv.eini;
      CHECK(lv.efin == doctest::Approx(lv.eini + (n * delta)));
      CHECK(lv.x.back() + (last_rep * delta) == doctest::Approx(lv.efin));
      CHECK(lv.efin >= -1e-6);
      CHECK(lv.efin <= 150.0 + 1e-6);
      for (const double x : lv.x) {
        CHECK(x + (last_rep * delta) >= -1e-6);
        CHECK(x + (last_rep * delta) <= 150.0 + 1e-6);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "Typical period - one cycle per stage keeps its limits with last bounds")
{
  using namespace typical_period_test;
  // n = 1: no cycle_shift rows exist, the columns carry the limits.
  const TwoStageCase both {.n = 1.0, .bounds = "first_last"};
  const double obj = solve_obj(reservoir_json(both, ""));
  for (const std::string_view bounds : {"last", "none"}) {
    CAPTURE(bounds);
    const TwoStageCase c {.n = 1.0, .bounds = bounds};
    CHECK(solve_obj(reservoir_json(c, "")) == doctest::Approx(obj));
  }
}

TEST_CASE(  // NOLINT
    "Typical period - without cycle bounds only the stage ends have limits")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  for (const double n : {10.0, 4.35}) {
    CAPTURE(n);
    const TwoStageCase c {.n = n, .bounds = "none"};
    const auto s = solve_two_stage<ReservoirLP>(reservoir_json(c, ""));
    REQUIRE(s.stages.size() == 2);
    for (const auto& lv : s.stages) {
      REQUIRE_FALSE(lv.x.empty());
      CHECK(lv.efin
            == doctest::Approx(lv.eini + (n * (lv.x.back() - lv.eini))));
      CHECK(lv.efin >= -1e-6);
      CHECK(lv.efin <= 150.0 + 1e-6);
    }
    // stage 1 is cheap: it fills the reservoir up to the stage-end cap,
    // or keeps all its inflow (2 h of 10 /h per cycle)
    CHECK(s.stages[0].efin == doctest::Approx(std::min(150.0, 20.0 * n)));
  }
  // The level after the first hour of the cycle passes the maximum.
  Planning base;
  base.merge(parse_planning_json(full_start_json(100.0, "none")));
  PlanningLP plp(std::move(base));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto sol = sys.linear_interface().get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& rsv = sys.elements<ReservoirLP>().front();
  CHECK(sol[rsv.energy_cols_at(scenario, stage).at(make_uid<Block>(1))]
        == doctest::Approx(105.0));
  CHECK(sol[rsv.efin_col_at(scenario, stage)] == doctest::Approx(100.0));
  CHECK(rsv.has_free_cycle_levels(scenario, stage));
}

TEST_CASE(  // NOLINT
    "Typical period - overflow spill reads the stage end without cycle bounds")
{
  using namespace typical_period_test;
  using namespace typical_period_state_test;
  const auto spill_cost = [](double eini, std::string_view mode)
  {
    return solve_obj(full_start_json(
               eini,
               "none",
               std::format(R"(, "spill_mode": "{}", "spillway_capacity": 50,
                                "spill_crest": 90)",
                           mode)))
        - 190'000.0;
  };
  for (const std::string_view mode : {"overflow", "overflow_mip"}) {
    CAPTURE(mode);
    // The crest caps the stage end only: from 100 the stage must lose 10
    // more than the turbine takes, 10 x 0.1 $.
    CHECK(spill_cost(100.0, mode) == doctest::Approx(1.0));
    CHECK(std::abs(spill_cost(90.0, mode)) < 1e-6);
  }
}

TEST_CASE(  // NOLINT
    "Typical period - Reservoir.periodic_bounds by reservoir and by stage")
{
  using namespace typical_period_test;
  const auto field = [](std::string_view value)
  { return std::format(R"(, "periodic_bounds": {})", value); };
  for (const double n : {4.35, 10.0, 30.0}) {
    CAPTURE(n);
    const auto with_model = [n](std::string_view bounds)
    {
      return solve_obj(
          reservoir_json(TwoStageCase {.n = n, .bounds = bounds}, ""));
    };
    const auto with_field = [&](std::string_view model, std::string_view value)
    {
      return solve_obj(
          reservoir_json(TwoStageCase {.n = n, .bounds = model}, field(value)));
    };
    // The field wins over the model option; "" keeps it.
    CHECK(with_field("first_last", R"("none")")
          == doctest::Approx(with_model("none")));
    CHECK(with_field("last", R"(["first_last", "first_last"])")
          == doctest::Approx(with_model("first_last")));
    CHECK(with_field("last", R"(["", ""])")
          == doctest::Approx(with_model("last")));
    // Unset: last, whatever the length of the stage.
    CHECK(with_model("") == doctest::Approx(with_model("last")));
  }
}

TEST_CASE("Reservoir.periodic_bounds may differ between stages")  // NOLINT
{
  using namespace typical_period_test;
  const TwoStageCase c {.n = 10.0, .bounds = "first_last"};
  Planning base;
  base.merge(parse_planning_json(
      reservoir_json(c, R"(, "periodic_bounds": ["none", ""])")));
  PlanningLP plp(std::move(base));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stages = sys.phase().stages();
  const auto& rsv = sys.elements<ReservoirLP>().front();
  REQUIRE(stages.size() == 2);
  CHECK(rsv.has_free_cycle_levels(scenario, stages[0]));
  CHECK_FALSE(rsv.has_free_cycle_levels(scenario, stages[1]));
}

TEST_CASE("periodic_bounds_at reads one name per stage")  // NOLINT
{
  const OptPeriodicBoundsSched sched {
      PeriodicBoundsSched {std::vector<Name> {"last", "", "none"}}};
  CHECK(periodic_bounds_at(sched, 0) == PeriodicBounds::last);
  CHECK_FALSE(periodic_bounds_at(sched, 1).has_value());
  CHECK(periodic_bounds_at(sched, 2) == PeriodicBounds::none);
  // Not a constant: g++-15 -O3 reports the guarded read as out of bounds.
  const volatile std::size_t past_end = 3;
  CHECK_FALSE(periodic_bounds_at(sched, past_end).has_value());
}

TEST_CASE("validate_planning checks Reservoir.periodic_bounds")  // NOLINT
{
  using namespace typical_period_test;
  const auto findings = [](std::string_view value)
  {
    Planning p;
    p.merge(parse_planning_json(reservoir_json(
        TwoStageCase {}, std::format(R"(, "periodic_bounds": {})", value))));
    return validate_planning(p);
  };
  const auto has = [](const auto& list)
  {
    return std::ranges::any_of(
        list, [](const auto& e) { return e.contains("periodic_bounds"); });
  };
  CHECK(has(findings(R"("both")").errors));
  CHECK(has(findings(R"(["last", "both"])").errors));
  const auto extra = findings(R"(["last", "", "none"])");
  CHECK_FALSE(has(extra.errors));
  CHECK(has(extra.warnings));
  CHECK_FALSE(has(findings(R"(["last", ""])").warnings));
}

TEST_CASE("reservoir_periodic_bounds is last by default")  // NOLINT
{
  const PlanningOptionsLP options {PlanningOptions {}};
  CHECK(options.reservoir_periodic_bounds() == PeriodicBounds::last);
  CHECK_FALSE(enum_from_name<PeriodicBounds>("auto").has_value());
  CHECK(enum_from_name<PeriodicBounds>("none") == PeriodicBounds::none);
}

TEST_CASE("reservoir_periodic_bounds rejects an unknown name")  // NOLINT
{
  using namespace typical_period_test;
  const TwoStageCase c {.bounds = "middle"};
  Planning planning;
  planning.merge(parse_planning_json(reservoir_json(c, "")));
  const auto result = validate_planning(planning);
  CHECK(std::ranges::any_of(
      result.errors,
      [](const std::string& e)
      { return e.contains("reservoir_periodic_bounds 'middle'"); }));
}
