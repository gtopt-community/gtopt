// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_volume_rate.cpp
 * @brief     Rate of change of the reservoir volume: ReservoirDischargeLimit
 *            with `period = "block"` and `applies_to = "net_rise"`
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Three tiers:
 *  1. unit: names and input errors;
 *  2. a case solved by hand in every kind of stage and in SDDP phases, with
 *     what the older fields leave out: the mean of the day hides the hour,
 *     and `Reservoir.fmin` / `fmax` do not see the spill;
 *  3. a week of hours that must equal the same limits written as user
 *     constraints.
 *
 * Hand case: 4 blocks of 12 h, 1 hm³ per m³/s and hour (so a limit in m³/s
 * is also the limit in hm³/h), a turbine of 1 MW per m³/s and a backup of
 * 100 USD/MWh.  A larger case is a PCP week with the limits of a real lake;
 * it is not run here.  Helpers are prefixed `vrate_` for unity builds.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_discharge_limit_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view vrate_chronological = R"("chronological": true)";
constexpr std::string_view vrate_typical_day =
    R"("chronological": true, "period_hours": 24)";
constexpr std::string_view vrate_load_blocks = R"("chronological": false)";

struct VrateCase
{
  std::string_view stage {vrate_chronological};
  std::string_view demand {"[20, 0, 4, 0]"};  ///< MW
  std::string_view inflow {"[0, 0, 0, 0]"};  ///< m³/s
  std::string_view reservoir {R"("eini": 1000, "emax": 2000)"};
  /// Elements of `reservoir_discharge_limit_array`.
  std::string limits {};
  /// Two phases of two blocks instead of one stage.
  bool two_phases {false};
};

[[nodiscard]] std::string vrate_limit(std::string_view applies_to,
                                      std::string_view period,
                                      double intercept,
                                      double slope = 0.0,
                                      int uid = 1)
{
  return std::format(
      R"({{"uid": {0}, "name": "rate{0}", "reservoir": 1,
           "applies_to": "{1}", "period": "{2}", "segments": [
             {{"volume": 0, "slope": {3}, "intercept": {4}}} ]}})",
      uid,
      applies_to,
      period,
      slope,
      intercept);
}

[[nodiscard]] std::string vrate_json(const VrateCase& c)
{
  // One value per block: [[b1, b2, b3, b4]] or [[b1, b2], [b3, b4]].
  const auto by_stage = [&](std::string_view values)
  {
    std::string text {values};
    if (c.two_phases) {
      const auto second = text.find(',', text.find(',') + 1);
      text.replace(second, 1, "], [");
    }
    return std::format("[{}]", text);
  };
  const auto stages = c.two_phases ? std::string {R"("stage_array": [
          {"uid": 1, "first_block": 0, "count_block": 2,
           "chronological": true},
          {"uid": 2, "first_block": 2, "count_block": 2,
           "chronological": true} ],
        "phase_array": [
          {"uid": 1, "first_stage": 0, "count_stage": 1},
          {"uid": 2, "first_stage": 1, "count_stage": 1} ])"}
                                   : std::format(R"("stage_array": [
          {{"uid": 1, "first_block": 0, "count_block": 4, {}}} ])",
                                                 c.stage);
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0,
    "model_options": {{
      "demand_fail_cost": 1000, "use_single_bus": true, "scale_objective": 1
    }}
  }},
  "simulation": {{
    "block_array": [
      {{"uid": 1, "duration": 12}}, {{"uid": 2, "duration": 12}},
      {{"uid": 3, "duration": 12}}, {{"uid": 4, "duration": 12}} ],
    {},
    "scenario_array": [ {{"uid": 1}} ]
  }},
  "system": {{
    "name": "volume_rate",
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": {}}} ],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": 1, "gcost": 0, "capacity": 100}},
      {{"uid": 2, "name": "backup", "bus": 1, "gcost": 100,
        "capacity": 100}} ],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_sea", "drain": true}} ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0, "fmax": 100}} ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
        "discharge": [{}]}} ],
    "reservoir_array": [
      {{"uid": 1, "name": "R", "junction": 1, "capacity": 2000, "emin": 0,
        "flow_conversion_rate": 1.0, "spillway_cost": 0,
        "spill_om_cost": 0, "spill_profile": "free", {}}} ],
    "reservoir_discharge_limit_array": [ {} ],
    "turbine_array": [
      {{"uid": 1, "name": "T", "waterway": 1, "generator": 1,
        "production_factor": 1.0}} ]
  }}
}})",
      stages,
      by_stage(c.demand),
      by_stage(c.inflow),
      c.reservoir,
      c.limits);
}

struct VrateResult
{
  bool optimal {false};
  double obj {0.0};
  double efin {0.0};
  std::size_t nrows {0};
  std::vector<double> rate {};  ///< Change of the volume [hm³/h] per block
};

[[nodiscard]] VrateResult vrate_solve(const VrateCase& c)
{
  auto planning = parse_planning_json(vrate_json(c));
  REQUIRE(validate_planning(planning).errors.empty());
  const PlanningOptionsLP options {planning.options};
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp);
  auto& li = system_lp.linear_interface();
  const auto status = li.resolve();
  VrateResult r {
      .optimal = status.has_value() && *status == 0,
  };
  for (const auto& rdl : system_lp.elements<ReservoirDischargeLimitLP>()) {
    for (const auto& [key, rows] : rdl.limit_rows()) {
      r.nrows += rows.size();
    }
  }
  if (!r.optimal) {
    return r;
  }
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto sol = li.get_col_sol();
  r.obj = li.get_obj_value();
  r.efin = sol[rsv.efin_col_at(scenario, stage)];
  const auto* drain = rsv.find_drain_cols(scenario, stage);
  const auto* net = rsv.find_extraction_cols(scenario, stage);
  REQUIRE(drain != nullptr);
  REQUIRE(net != nullptr);
  for (const auto& block : stage.blocks()) {
    r.rate.push_back(
        -(sol[net->at(block.uid())] + sol[drain->at(block.uid())]));
  }
  return r;
}

/// 168 hours with a real conversion (0.0036 hm³ per m³/s and hour), a
/// variable inflow, and both limits native or as user constraints.
[[nodiscard]] std::string vrate_week_json(bool native)
{
  std::string blocks;
  std::string demand;
  std::string inflow;
  for (int h = 0; h < 168; ++h) {
    const auto* const sep = h == 0 ? "" : ", ";
    blocks += std::format(R"({}{{"uid": {}, "duration": 1}})", sep, h + 1);
    demand += std::format("{}{}", sep, 40 + ((h * 7) % 50));
    inflow += std::format("{}{}", sep, 20 + ((h * 11) % 60));
  }
  const auto limits = native
      ? std::format(R"("reservoir_discharge_limit_array": [ {}, {} ],)",
                    vrate_limit("net_drawdown", "block", 15.0),
                    vrate_limit("net_rise", "block", 10.0, 0.0, 2))
      : std::string {R"json("user_constraint_array": [
          {"uid": 1, "name": "fall", "expression":
           "reservoir('R').extraction + reservoir('R').drain <= 15"},
          {"uid": 2, "name": "rise", "expression":
           "reservoir('R').extraction + reservoir('R').drain >= -10"} ],)json"};
  return std::format(
      R"({{
  "options": {{
    "model_options": {{
      "demand_fail_cost": 1000, "use_single_bus": true, "scale_objective": 1
    }}
  }},
  "simulation": {{
    "block_array": [ {} ],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 168,
        "chronological": true}} ],
    "scenario_array": [ {{"uid": 1}} ]
  }},
  "system": {{
    "name": "volume_rate_week",
    {}
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": [[{}]]}} ],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": 1, "gcost": 0, "capacity": 100}},
      {{"uid": 2, "name": "coal", "bus": 1, "gcost": 60, "capacity": 25}},
      {{"uid": 3, "name": "diesel", "bus": 1, "gcost": 200,
        "capacity": 200}} ],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_sea", "drain": true}} ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0, "fmax": 100}} ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
        "discharge": [[[{}]]]}} ],
    "reservoir_array": [
      {{"uid": 1, "name": "R", "junction": 1, "capacity": 20, "emin": 0,
        "emax": 20, "eini": 5, "spillway_cost": 0}} ],
    "turbine_array": [
      {{"uid": 1, "name": "T", "waterway": 1, "generator": 1,
        "production_factor": 1.0}} ]
  }}
}})",
      blocks,
      limits,
      demand,
      inflow);
}

}  // namespace

// ── 1. Unit ─────────────────────────────────────────────────────────────

TEST_CASE("Reservoir volume rate - names and validation")  // NOLINT
{
  CHECK(enum_from_name<DischargeLimitScope>("net_rise")
        == DischargeLimitScope::net_rise);
  CHECK(enum_from_name<DischargeLimitPeriod>("block")
        == DischargeLimitPeriod::block);

  const auto errors = [](std::string_view applies_to, std::string_view period)
  {
    auto planning = parse_planning_json(
        vrate_json({.limits = vrate_limit(applies_to, period, 5.0)}));
    return validate_planning(planning).errors.size();
  };
  CHECK(errors("net_rise", "stage") == 0);
  CHECK(errors("net_rise", "day") == 0);
  CHECK(errors("net_rise", "block") == 0);
  CHECK(errors("net_drawdown", "block") == 0);
  CHECK(errors("rise", "block") == 1);
  CHECK(errors("net_rise", "hour") == 1);
  // The flow of a turbine or waterway needs its reference.
  CHECK(errors("turbine", "block") == 1);
}

// ── 2. Solved by hand ───────────────────────────────────────────────────

TEST_CASE("Reservoir volume rate - fall per block")  // NOLINT
{
  // Demand of 20, 0, 4 and 0 MW, water for free.
  SUBCASE("the day hides the hour")
  {
    // Mean of the day <= 5: 10 m³/s in block 1, backup 120 MWh.
    const auto day =
        vrate_solve({.limits = vrate_limit("net_drawdown", "day", 5.0)});
    REQUIRE(day.optimal);
    CHECK(day.nrows == 2);
    CHECK(day.obj == doctest::Approx(12000.0));
    CHECK(day.rate.front() == doctest::Approx(-10.0));
  }
  SUBCASE("block: every kind of stage")
  {
    // 5 m³/s in block 1, backup 15 MW · 12 h.
    for (const auto stage :
         {vrate_chronological, vrate_typical_day, vrate_load_blocks})
    {
      CAPTURE(stage);
      const auto r = vrate_solve({
          .stage = stage,
          .limits = vrate_limit("net_drawdown", "block", 5.0),
      });
      REQUIRE(r.optimal);
      CHECK(r.nrows == 4);
      CHECK(r.obj == doctest::Approx(18000.0));
      CHECK(std::ranges::min(r.rate) == doctest::Approx(-5.0));
    }
  }
  SUBCASE("the limit follows the volume")
  {
    // Fall <= 0.01 · V per hour.  In real hours V is the end of the block:
    // V falls by 1.12 in each one.  In load blocks it is efin, once.
    const auto limits = vrate_limit("net_drawdown", "block", 0.0, 0.01);
    const auto hours = vrate_solve({
        .demand = "[20, 20, 20, 20]",
        .limits = limits,
    });
    REQUIRE(hours.optimal);
    CHECK(hours.efin == doctest::Approx(1000.0 / std::pow(1.12, 4)));
    const auto load = vrate_solve({
        .stage = vrate_load_blocks,
        .demand = "[20, 20, 20, 20]",
        .limits = limits,
    });
    REQUIRE(load.optimal);
    CHECK(load.efin == doctest::Approx(1000.0 / 1.48));
  }
}

TEST_CASE("Reservoir volume rate - fmin and fmax miss the spill")  // NOLINT
{
  // The volume has to fall 130 hm³ in the first 24 h (emax).
  constexpr std::string_view drop =
      R"("eini": 1000, "emax": [[2000, 870, 870, 870]])";
  SUBCASE("fall")
  {
    // fmax = 5 allows at most 120 hm³, but the drain takes the rest.
    const auto bound = vrate_solve({
        .demand = "[0, 0, 0, 0]",
        .reservoir =
            R"("eini": 1000, "emax": [[2000, 870, 870, 870]], "fmax": 5)",
    });
    REQUIRE(bound.optimal);
    CHECK(std::ranges::min(bound.rate) < -5.0 - 1e-6);

    const auto solve = [&](double limit)
    {
      return vrate_solve({
          .demand = "[0, 0, 0, 0]",
          .reservoir = drop,
          .limits = vrate_limit("net_drawdown", "block", limit),
      });
    };
    CHECK_FALSE(solve(5.0).optimal);
    const auto wide = solve(6.0);
    REQUIRE(wide.optimal);
    CHECK(std::ranges::min(wide.rate) >= -6.0 - 1e-6);
  }
  SUBCASE("rise")
  {
    // 30 m³/s arrive and the turbine has no demand.  fmin = -10 leaves
    // 20 m³/s without a way out; the net rise lets them spill.
    constexpr std::string_view flood = "[30, 0, 0, 0]";
    CHECK_FALSE(
        vrate_solve({
                        .demand = "[0, 0, 0, 0]",
                        .inflow = flood,
                        .reservoir = R"("eini": 0, "emax": 2000, "fmin": -10)",
                    })
            .optimal);
    const auto net = vrate_solve({
        .demand = "[0, 0, 0, 0]",
        .inflow = flood,
        .reservoir = R"("eini": 0, "emax": 2000)",
        .limits = vrate_limit("net_rise", "block", 10.0),
    });
    REQUIRE(net.optimal);
    CHECK(std::ranges::max(net.rate) <= 10.0 + 1e-6);
  }
}

TEST_CASE("Reservoir volume rate - rise")  // NOLINT
{
  // 360 hm³ arrive in block 1 and 360 MWh are needed in block 3.
  const auto solve = [](std::string_view stage, std::string limits)
  {
    return vrate_solve({
        .stage = stage,
        .demand = "[0, 0, 30, 0]",
        .inflow = "[30, 0, 0, 0]",
        .reservoir = R"("eini": 0, "emax": 2000)",
        .limits = std::move(limits),
    });
  };
  SUBCASE("no limit keeps all the water")
  {
    const auto r = solve(vrate_chronological, "");
    REQUIRE(r.optimal);
    CHECK(r.nrows == 0);
    CHECK(r.obj == doctest::Approx(0.0));
  }
  SUBCASE("per block: 120 hm³ stay")
  {
    for (const auto stage : {vrate_chronological, vrate_load_blocks}) {
      CAPTURE(stage);
      const auto r = solve(stage, vrate_limit("net_rise", "block", 10.0));
      REQUIRE(r.optimal);
      CHECK(r.nrows == 4);
      CHECK(r.obj == doctest::Approx(24000.0));
      CHECK(r.rate.front() == doctest::Approx(10.0));
    }
  }
  SUBCASE("per day: 240 hm³ stay")
  {
    const auto r =
        solve(vrate_chronological, vrate_limit("net_rise", "day", 10.0));
    REQUIRE(r.optimal);
    CHECK(r.nrows == 2);
    CHECK(r.obj == doctest::Approx(12000.0));
  }
  SUBCASE("per stage: one row on the mean of the stage")
  {
    // The water is used in block 3, so the mean of the stage is 0.
    const auto r =
        solve(vrate_chronological, vrate_limit("net_rise", "stage", 0.0));
    REQUIRE(r.optimal);
    CHECK(r.nrows == 1);
    CHECK(r.obj == doctest::Approx(0.0));
  }
  SUBCASE("a limit above the inflow does not bind")
  {
    const auto r =
        solve(vrate_chronological, vrate_limit("net_rise", "block", 30.0));
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(0.0));
  }
}

TEST_CASE("Reservoir volume rate - SDDP phases")  // NOLINT
{
  // The rise case in two phases of one day: 120 hm³ cross the boundary.
  PlanningLP planning_lp(parse_planning_json(vrate_json({
      .demand = "[0, 0, 30, 0]",
      .inflow = "[30, 0, 0, 0]",
      .reservoir = R"("eini": 0, "emax": 2000)",
      .limits = vrate_limit("net_rise", "block", 10.0),
      .two_phases = true,
  })));
  REQUIRE(planning_lp.systems().front().size() == 2);
  for (const auto& system : planning_lp.systems().front()) {
    const auto& rdl = system.elements<ReservoirDischargeLimitLP>().front();
    REQUIRE(rdl.limit_rows().size() == 1);
    CHECK(rdl.limit_rows().begin()->second.size() == 2);
  }

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1.0e-8;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  SDDPMethod sddp(planning_lp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(results->back().upper_bound == doctest::Approx(24000.0).epsilon(1e-6));
  CHECK(results->back().lower_bound == doctest::Approx(24000.0).epsilon(1e-6));
}

// ── 3. Week, end to end ─────────────────────────────────────────────────

TEST_CASE("Reservoir volume rate - a week equals user constraints")  // NOLINT
{
  const auto solve = [](bool native)
  {
    PlanningLP planning_lp(parse_planning_json(vrate_week_json(native)));
    REQUIRE(planning_lp.resolve().has_value());
    return planning_lp.systems()
        .front()
        .front()
        .linear_interface()
        .get_obj_value();
  };
  const auto native = solve(/*native=*/true);
  CHECK(native > 0.0);
  CHECK(native == doctest::Approx(solve(/*native=*/false)));
}
