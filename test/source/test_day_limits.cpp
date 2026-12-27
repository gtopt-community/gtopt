// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_day_limits.cpp
 * @brief     Limits that hold per day: `Fuel.max_offtake_day` and
 *            `ReservoirDischargeLimit.period = "day"`
 *
 * Three tiers: the day windows and the rows of the LP, small solved cases
 * with a known optimum in the three kinds of stage, and a week of hours
 * that must give the optimum of the same limits written as `daily_sum`
 * user constraints.  Helpers are prefixed `dlim_` for unity builds.
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/day_windows.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_fuel.hpp>
#include <gtopt/json/json_reservoir_discharge_limit.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_discharge_limit_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view dlim_chronological = R"("chronological": true)";
constexpr std::string_view dlim_typical_day =
    R"("chronological": true, "period_hours": 24)";
constexpr std::string_view dlim_typical_two_days =
    R"("chronological": true, "period_hours": 48)";
constexpr std::string_view dlim_load_blocks = R"("chronological": false)";

/// Cap [fuel unit/day] of the 48 h fixture: 400 until 06:00, then 1200.
constexpr std::string_view dlim_gas_day =
    R"(, "max_offtake_day": [[400, 1200, 1200, 1200, 1200, 1200, 1200, 1200]],
       "offtake_day_start_hour": 6)";

/// 8 blocks of 6 h, 50 MW of demand, a gas unit (heat rate 2 fuel
/// unit/MWh, 1 USD/fuel unit) and a backup at 100 USD/MWh.
[[nodiscard]] std::string dlim_fuel_json(std::string_view stage,
                                         std::string_view fuel)
{
  std::string blocks;
  for (int b = 1; b <= 8; ++b) {
    blocks +=
        std::format(R"({}{{"uid": {}, "duration": 6}})", b == 1 ? "" : ", ", b);
  }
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
      {{"uid": 1, "first_block": 0, "count_block": 8, {}}} ],
    "scenario_array": [ {{"uid": 1}} ]
  }},
  "system": {{
    "name": "day_limits",
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "capacity": 50}} ],
    "fuel_array": [ {{"uid": 1, "name": "gas", "price": 1 {}}} ],
    "generator_array": [
      {{"uid": 1, "name": "g_gas", "bus": 1, "gcost": 0, "capacity": 200,
        "fuel": 1, "heat_rate": 2}},
      {{"uid": 2, "name": "backup", "bus": 1, "gcost": 100,
        "capacity": 200}} ]
  }}
}})",
      blocks,
      stage,
      fuel);
}

struct DlimRow
{
  int block {0};  ///< uid of the key block
  double rhs {0.0};
  double dual {0.0};
};

struct DlimResult
{
  double obj {0.0};
  Index nrows {0};
  Index ncols {0};
  std::vector<DlimRow> rows {};
};

[[nodiscard]] DlimResult dlim_solve_fuel(const std::string& json)
{
  auto planning = parse_planning_json(json);
  REQUIRE(validate_planning(planning).errors.empty());
  const PlanningOptionsLP options {planning.options};
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp);
  auto& li = system_lp.linear_interface();
  const auto status = li.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);

  DlimResult r {
      .obj = li.get_obj_value(),
      .nrows = li.get_numrows(),
      .ncols = li.get_numcols(),
  };
  const auto upp = li.get_row_upp();
  const auto dual = li.get_row_dual();
  const auto& fuel = system_lp.elements<FuelLP>().front();
  for (const auto& [key, rows] : fuel.max_offtake_day_rows()) {
    for (const auto& [buid, row] : rows) {
      r.rows.push_back({
          .block = static_cast<int>(buid),
          .rhs = upp[row],
          .dual = dual[row],
      });
    }
  }
  std::ranges::sort(r.rows, {}, &DlimRow::block);
  return r;
}

/// 4 blocks of 12 h; a reservoir (1 hm³ per m³/s·h) with 1000 hm³ feeds a
/// 1 MW per m³/s turbine; backup at 100 USD/MWh.
[[nodiscard]] std::string dlim_hydro_json(std::string_view stage,
                                          std::string_view demand,
                                          std::string_view limit)
{
  return std::format(
      R"({{
  "options": {{
    "model_options": {{
      "demand_fail_cost": 1000, "use_single_bus": true, "scale_objective": 1
    }}
  }},
  "simulation": {{
    "block_array": [
      {{"uid": 1, "duration": 12}}, {{"uid": 2, "duration": 12}},
      {{"uid": 3, "duration": 12}}, {{"uid": 4, "duration": 12}} ],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 4, {}}} ],
    "scenario_array": [ {{"uid": 1}} ]
  }},
  "system": {{
    "name": "day_drawdown",
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": [{}]}} ],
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
    "reservoir_array": [
      {{"uid": 1, "name": "R", "junction": 1, "capacity": 2000,
        "emin": 0, "emax": 2000, "eini": 1000, "fmin": -100, "fmax": 100,
        "flow_conversion_rate": 1.0}} ],
    "reservoir_discharge_limit_array": [
      {{"uid": 1, "name": "down", "waterway": 1, "reservoir": 1, {}}} ],
    "turbine_array": [
      {{"uid": 1, "name": "T", "waterway": 1, "generator": 1,
        "production_factor": 1.0}} ]
  }}
}})",
      stage,
      demand,
      limit);
}

struct DlimHydro
{
  double obj {0.0};
  double efin {0.0};
  std::size_t nrows {0};
};

/// Solve the hydro case; with @p update_first the segments are selected
/// again from the first solution and the LP is solved a second time.
[[nodiscard]] DlimHydro dlim_solve_hydro(const std::string& json,
                                         bool update_first = false)
{
  auto planning = parse_planning_json(json);
  REQUIRE(validate_planning(planning).errors.empty());
  const PlanningOptionsLP options {planning.options};
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp);
  auto& li = system_lp.linear_interface();
  auto status = li.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);
  if (update_first) {
    CHECK(system_lp.update_lp() > 0);
    status = li.resolve();
    REQUIRE(status.has_value());
    REQUIRE(status.value() == 0);
  }

  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto& rdl = system_lp.elements<ReservoirDischargeLimitLP>().front();
  DlimHydro r {.obj = li.get_obj_value()};
  r.efin = li.get_col_sol()[rsv.efin_col_at(scenario, stage)];
  for (const auto& [key, rows] : rdl.limit_rows()) {
    r.nrows += rows.size();
  }
  return r;
}

constexpr std::string_view dlim_flat_limit =
    R"("segments": [{"volume": 0, "slope": 0, "intercept": 5}])";

/// Week of 168 hours: two units on one fuel, a demand that moves within
/// the day, and the daily gas limits of a gas day 06:00 -> 06:00, native
/// or as `daily_sum` user constraints.
[[nodiscard]] std::string dlim_week_json(bool native, std::string_view options)
{
  constexpr int hours = 168;
  // Total fuel of each gas day: 6 h, six whole days, 18 h.
  const std::vector<double> total {
      100.0,
      900.0,
      700.0,
      0.0,
      1100.0,
      500.0,
      900.0,
      450.0,
  };
  const std::vector<double> day_length {
      6.0,
      24.0,
      24.0,
      24.0,
      24.0,
      24.0,
      24.0,
      18.0,
  };
  std::string blocks;
  std::string demand;
  std::string caps;
  std::vector<std::string> members(total.size());
  for (int h = 0; h < hours; ++h) {
    const auto* const sep = h == 0 ? "" : ", ";
    blocks += std::format(R"({}{{"uid": {}, "duration": 1}})", sep, h + 1);
    demand += std::format("{}{}", sep, 40 + ((h * 7) % 24));
    const auto day = static_cast<std::size_t>((h + 18) / 24);
    caps += std::format("{}{}", sep, total[day] * 24.0 / day_length[day]);
    members[day] +=
        std::format("{}{}", members[day].empty() ? "" : ", ", h + 1);
  }
  const auto fuel = native
      ? std::format(
            R"(, "max_offtake_day": [[{}]], "offtake_day_start_hour": 6)", caps)
      : std::string {};
  std::string constraints;
  if (!native) {
    for (std::size_t d = 0; d < total.size(); ++d) {
      constraints += std::format(
          R"json({}{{"uid": {}, "name": "gas_day{}", "daily_sum": true,
             "constraint_type": "energy", "expression":
             "2 * generator('g1').generation + 3 * generator('g2').generation <= {}, for(block in {{{}}})"}})json",
          d == 0 ? "" : ", ",
          d + 1,
          d,
          total[d],
          members[d]);
    }
  }
  return std::format(
      R"({{
  "options": {{
    {}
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
    "name": "gas_week",
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": [[{}]]}} ],
    "fuel_array": [ {{"uid": 1, "name": "gas", "price": 1 {}}} ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 0, "capacity": 15,
        "fuel": 1, "heat_rate": 2}},
      {{"uid": 2, "name": "g2", "bus": 1, "gcost": 0, "capacity": 30,
        "fuel": 1, "heat_rate": 3}},
      {{"uid": 3, "name": "coal", "bus": 1, "gcost": 60, "capacity": 45}},
      {{"uid": 4, "name": "diesel", "bus": 1, "gcost": 200,
        "capacity": 200}} ],
    "user_constraint_array": [ {} ]
  }}
}})",
      options,
      blocks,
      demand,
      fuel,
      constraints);
}

}  // namespace

TEST_CASE("day_windows - one window per day of each kind of stage")  // NOLINT
{
  SUBCASE("chronological week, gas day from 06:00")
  {
    const std::vector<double> hours(168, 1.0);
    const auto w = day_windows(hours, 0.0, 6.0, StageKind::Chronological);
    REQUIRE(w.size() == 8);
    CHECK(w.front().size() == 6);
    CHECK(w[1].front() == 6);
    CHECK(w[1].size() == 24);
    CHECK(w.back().size() == 18);
    CHECK(w.back().back() == 167);
  }
  SUBCASE("the stage starts at its own hour")
  {
    const std::vector<double> hours(36, 1.0);
    const auto w = day_windows(hours, 12.0, 0.0, StageKind::Chronological);
    REQUIRE(w.size() == 2);
    CHECK(w.front().size() == 12);
    CHECK(w.back().size() == 24);
  }
  SUBCASE("blocks longer than a day keep one window each")
  {
    const std::vector<double> hours(3, 72.0);
    CHECK(day_windows(hours, 0.0, 0.0, StageKind::Chronological).size() == 3);
  }
  SUBCASE("a typical day is one window for every start hour")
  {
    const std::vector<double> hours(12, 2.0);
    for (const double start : {0.0, 6.0, 23.0}) {
      const auto w = day_windows(hours, 0.0, start, StageKind::TypicalPeriod);
      REQUIRE(w.size() == 1);
      CHECK(w.front().size() == 12);
    }
  }
  SUBCASE("a typical week has 7 days and wraps")
  {
    const std::vector<double> hours(84, 2.0);
    const auto w = day_windows(hours, 0.0, 6.0, StageKind::TypicalPeriod);
    REQUIRE(w.size() == 7);
    for (const auto& day : w) {
      CHECK(day.size() == 12);
    }
    CHECK(w.front().front() == 0);
    CHECK(w.front().back() == 83);
  }
  SUBCASE("load blocks and broken periods: the whole stage")
  {
    const std::vector<double> hours(5, 30.0);
    CHECK(day_windows(hours, 0.0, 6.0, StageKind::LoadBlocks).size() == 1);
    CHECK(day_windows(hours, 0.0, 6.0, StageKind::TypicalPeriod).size() == 1);
    CHECK(day_windows({}, 0.0, 6.0, StageKind::Chronological).empty());
  }
}

TEST_CASE("Day limits - JSON round trip")  // NOLINT
{
  const auto fuel = daw::json::from_json<Fuel>(std::string_view {
      R"({"uid": 1, "name": "gas", "max_offtake_day": 500,
          "max_offtake_day_cost": 10, "offtake_day_start_hour": 6})"});
  const auto again =
      daw::json::from_json<Fuel>(std::string {daw::json::to_json(fuel)});
  CHECK(again.max_offtake_day.has_value());
  CHECK(again.max_offtake_day_cost.has_value());
  CHECK(again.offtake_day_start_hour.value_or(-1.0) == doctest::Approx(6.0));

  const auto rdl =
      daw::json::from_json<ReservoirDischargeLimit>(std::string_view {
          R"({"uid": 1, "name": "l", "reservoir": 1, "period": "day",
              "applies_to": "net_drawdown", "segments": []})"});
  const auto rdl2 = daw::json::from_json<ReservoirDischargeLimit>(
      std::string {daw::json::to_json(rdl)});
  CHECK(rdl2.period.value_or("") == "day");
  CHECK(rdl2.applies_to.value_or("") == "net_drawdown");
}

TEST_CASE("Day limits - validation")  // NOLINT
{
  const auto errors = [](const std::string& json)
  {
    auto planning = parse_planning_json(json);
    return validate_planning(planning).errors.size();
  };
  CHECK(errors(dlim_fuel_json(dlim_chronological, dlim_gas_day)) == 0);
  CHECK(errors(dlim_fuel_json(dlim_chronological,
                              R"(, "offtake_day_start_hour": 24)"))
        == 1);
  CHECK(errors(dlim_fuel_json(dlim_chronological, R"(, "max_offtake_day": -1)"))
        == 1);
  const auto limit = std::format(R"("period": "week", {})", dlim_flat_limit);
  CHECK(errors(dlim_hydro_json(dlim_chronological, "[1, 1, 1, 1]", limit))
        == 1);
}

TEST_CASE("Fuel.max_offtake_day - rows of a chronological stage")  // NOLINT
{
  // Gas day from 06:00: windows of 6, 24 and 18 h, caps 400·6/24,
  // 1200·24/24 and 1200·18/24.  Gas saves 98 USD/MWh, 49 USD/fuel unit.
  const auto r =
      dlim_solve_fuel(dlim_fuel_json(dlim_chronological, dlim_gas_day));
  REQUIRE(r.rows.size() == 3);
  CHECK(r.rows[0].block == 1);
  CHECK(r.rows[1].block == 5);
  CHECK(r.rows[2].block == 8);
  CHECK(r.rows[0].rhs == doctest::Approx(100.0));
  CHECK(r.rows[1].rhs == doctest::Approx(1200.0));
  CHECK(r.rows[2].rhs == doctest::Approx(900.0));
  for (const auto& row : r.rows) {
    CHECK(row.dual == doctest::Approx(-49.0));
  }
  // 2200 fuel units = 1100 MWh of gas, 1300 MWh of backup.
  CHECK(r.obj == doctest::Approx(2200.0 + (1300.0 * 100.0)));
}

TEST_CASE("Fuel.max_offtake_day - the other kinds of stage")  // NOLINT
{
  // The stage total is the same (2200), so is the cost.
  const double cost = 2200.0 + (1300.0 * 100.0);
  SUBCASE("typical day: one row, the mean day")
  {
    const auto r =
        dlim_solve_fuel(dlim_fuel_json(dlim_typical_day, dlim_gas_day));
    REQUIRE(r.rows.size() == 1);
    CHECK(r.rows[0].rhs == doctest::Approx(2200.0));
    CHECK(r.obj == doctest::Approx(cost));
  }
  SUBCASE("typical period of two days: the gas day wraps")
  {
    const auto r =
        dlim_solve_fuel(dlim_fuel_json(dlim_typical_two_days, dlim_gas_day));
    REQUIRE(r.rows.size() == 2);
    CHECK(r.rows[0].block == 5);
    CHECK(r.rows[0].rhs == doctest::Approx(1200.0));
    CHECK(r.rows[1].block == 8);
    CHECK(r.rows[1].rhs == doctest::Approx(1000.0));
    CHECK(r.obj == doctest::Approx(cost));
  }
  SUBCASE("load blocks: one row, the mean day")
  {
    const auto r =
        dlim_solve_fuel(dlim_fuel_json(dlim_load_blocks, dlim_gas_day));
    REQUIRE(r.rows.size() == 1);
    CHECK(r.rows[0].rhs == doctest::Approx(2200.0));
    CHECK(r.obj == doctest::Approx(cost));
  }
}

TEST_CASE("Fuel.max_offtake_day - soft with a cost")  // NOLINT
{
  // 10 USD/fuel unit above the cap is cheaper than the backup: all gas,
  // 4800 fuel units, 2600 of them above the caps.
  const auto r = dlim_solve_fuel(dlim_fuel_json(
      dlim_chronological,
      std::format(R"({}, "max_offtake_day_cost": 10)", dlim_gas_day)));
  CHECK(r.rows.size() == 3);
  CHECK(r.obj == doctest::Approx(4800.0 + 26000.0));
}

TEST_CASE("Day limits - unset fields leave the LP as it was")  // NOLINT
{
  const auto base = dlim_solve_fuel(dlim_fuel_json(dlim_chronological, ""));
  CHECK(base.rows.empty());
  CHECK(base.obj == doctest::Approx(4800.0));
  // A start hour or a cost without a cap writes nothing.
  const auto same = dlim_solve_fuel(dlim_fuel_json(
      dlim_chronological,
      R"(, "offtake_day_start_hour": 6, "max_offtake_day_cost": 5)"));
  CHECK(same.nrows == base.nrows);
  CHECK(same.ncols == base.ncols);
  // Only the 3 rows are new with a hard cap.
  const auto capped =
      dlim_solve_fuel(dlim_fuel_json(dlim_chronological, dlim_gas_day));
  CHECK(capped.nrows == base.nrows + 3);
  CHECK(capped.ncols == base.ncols);
}

TEST_CASE("ReservoirDischargeLimit.period = day - daily mean")  // NOLINT
{
  // 5 m³/s: 120 hm³ a day.  Day 1 asks 240 MWh, day 2 asks 48 MWh.
  constexpr std::string_view demand = "[20, 0, 4, 0]";
  const auto solve = [&](std::string_view stage, std::string_view extra)
  {
    return dlim_solve_hydro(dlim_hydro_json(
        stage, demand, std::format("{}{}", extra, dlim_flat_limit)));
  };
  constexpr std::string_view day = R"("period": "day", )";
  constexpr std::string_view day_net =
      R"("period": "day", "applies_to": "net_drawdown", )";
  constexpr std::string_view net = R"("applies_to": "net_drawdown", )";

  SUBCASE("each day of a chronological stage")
  {
    for (const auto extra : {day, day_net}) {
      const auto r = solve(dlim_chronological, extra);
      CHECK(r.nrows == 2);
      CHECK(r.obj == doctest::Approx(120.0 * 100.0));
    }
  }
  SUBCASE("the default rows do not change")
  {
    // Every block <= 5 m³/s; the stage mean <= 5 m³/s.
    const auto block = solve(dlim_chronological, "");
    CHECK(block.nrows == 4);
    CHECK(block.obj == doctest::Approx(180.0 * 100.0));
    const auto stage = solve(dlim_chronological, net);
    CHECK(stage.nrows == 1);
    CHECK(stage.obj == doctest::Approx(48.0 * 100.0));
    const auto named = solve(dlim_chronological, R"("period": "stage", )");
    CHECK(named.nrows == 4);
    CHECK(named.obj == doctest::Approx(block.obj));
  }
  SUBCASE("load blocks and a typical day: the stage mean")
  {
    for (const auto kind : {dlim_load_blocks, dlim_typical_day}) {
      const auto r = solve(kind, day_net);
      CHECK(r.nrows == 1);
      CHECK(r.obj == doctest::Approx(48.0 * 100.0));
    }
  }
}

TEST_CASE("ReservoirDischargeLimit.period = day - follows the volume")
{
  // Mean flow <= 0.01 · V at the end of the day:
  // V1 = 1000 / 1.24 and V2 = V1 / 1.24.
  constexpr std::string_view demand = "[20, 20, 20, 20]";
  constexpr double v2 = 1000.0 / (1.24 * 1.24);
  SUBCASE("one segment")
  {
    const auto r = dlim_solve_hydro(
        dlim_hydro_json(dlim_chronological,
                        demand,
                        R"("period": "day", "applies_to": "net_drawdown",
           "segments": [{"volume": 0, "slope": 0.01, "intercept": 0}])"));
    CHECK(r.nrows == 2);
    CHECK(r.efin == doctest::Approx(v2));
  }
  SUBCASE("update_lp selects the segment of the new volume")
  {
    // At 1000 hm³ the cap is 3 m³/s; the stage mean volume falls to
    // 928 hm³, below 950, where the cap is 0.01 · V.
    const auto json =
        dlim_hydro_json(dlim_chronological,
                        demand,
                        R"("period": "day", "applies_to": "net_drawdown",
           "segments": [{"volume": 0, "slope": 0.01, "intercept": 0},
                        {"volume": 950, "slope": 0, "intercept": 3}])");
    CHECK(dlim_solve_hydro(json).efin == doctest::Approx(1000.0 - 144.0));
    CHECK(dlim_solve_hydro(json, /*update_first=*/true).efin
          == doctest::Approx(v2));
  }
}

TEST_CASE("Day limits - gas week equals the daily_sum constraints")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("day_limits_week");
  const auto options = std::format(
      R"("output_format": "csv", "output_compression": "uncompressed",
         "output_directory": "{}",)",
      dir.generic_string());

  const auto solve = [](const std::string& json, bool write)
  {
    PlanningLP planning_lp(parse_planning_json(json));
    const auto res = planning_lp.resolve();
    REQUIRE(res.has_value());
    if (write) {
      planning_lp.write_out();
    }
    return planning_lp.systems()
        .front()
        .front()
        .linear_interface()
        .get_obj_value();
  };
  const auto native = solve(dlim_week_json(/*native=*/true, options), true);
  const auto rows = solve(dlim_week_json(/*native=*/false, ""), false);
  CHECK(native == doctest::Approx(rows));

  bool has_dual = false;
  for (const auto& e : std::filesystem::directory_iterator(dir / "Fuel")) {
    has_dual = has_dual
        || e.path().filename().string().starts_with("max_offtake_day_dual");
  }
  CHECK(has_dual);
}
