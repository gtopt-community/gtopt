// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_fuel_group.cpp
 * @brief     FuelGroup: one daily cap on the burn of several fuels
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Three tiers:
 *  1. unit: JSON contract, input errors, no change without a cap;
 *  2. a case solved by hand in the three kinds of stage.  48 h, demand
 *     50 MW.  gA burns 2 t/MWh of fuel A (1 USD/t), at most 20 MW; gB burns
 *     4 m³/MWh of fuel B (1 USD/m³); a backup costs 100 USD/MWh.  Fuel B
 *     weighs 0.5 t/m³, so both units burn 2 t/MWh and gA is used first;
 *  3. a week of hours that must give the optimum of the same caps written
 *     as `daily_sum` user constraints, with the output files.
 *
 * A larger case is the CEN PCP week converted with `--fuel-day-limits
 * native` (`Diesel_OffTakeDay`: 42 to 54 fuels); it needs `GTOPT_CASES_DIR`
 * and is not run here.  Helpers are prefixed `fgrp_` for unity builds.
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/fuel_group.hpp>
#include <gtopt/fuel_group_lp.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_fuel_group.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view fgrp_chronological = R"("chronological": true)";

/// Cap [t/day]: 400 until 06:00, then 1200; the day starts at 06:00.
constexpr std::string_view fgrp_cap =
    R"(, "max_offtake_day": [[400, 1200, 1200, 1200, 1200, 1200, 1200, 1200]],
       "offtake_day_start_hour": 6)";
constexpr std::string_view fgrp_members =
    R"("fuels": ["A", 2], "coefficients": [1, 0.5])";

[[nodiscard]] std::string fgrp_group(std::string_view members,
                                     std::string_view cap)
{
  return std::format(
      R"("fuel_group_array": [
        {{"uid": 1, "name": "G", {}{}}} ],)",
      members,
      cap);
}

/// The hand-solved case: 8 blocks of 6 h.  @p fuel_a are extra fields of
/// fuel A (with a leading comma), @p arrays extra system arrays (with a
/// trailing comma).
[[nodiscard]] std::string fgrp_json(std::string_view stage,
                                    std::string_view arrays,
                                    std::string_view fuel_a = "")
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
    "name": "fuel_group",
    {}
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "capacity": 50}} ],
    "fuel_array": [
      {{"uid": 1, "name": "A", "price": 1{}}},
      {{"uid": 2, "name": "B", "price": 1}} ],
    "generator_array": [
      {{"uid": 1, "name": "gA", "bus": 1, "gcost": 0, "capacity": 20,
        "fuel": 1, "heat_rate": 2}},
      {{"uid": 2, "name": "gB", "bus": 1, "gcost": 0, "capacity": 100,
        "fuel": "B", "heat_rate": 4}},
      {{"uid": 3, "name": "backup", "bus": 1, "gcost": 100,
        "capacity": 200}} ]
  }}
}})",
      blocks,
      stage,
      arrays,
      fuel_a);
}

struct FgrpRow
{
  int block {0};  ///< uid of the last block of the day
  double rhs {0.0};  ///< [t]
  double dual {0.0};  ///< [USD/t]
};

struct FgrpResult
{
  double obj {0.0};
  Index nrows {0};
  Index ncols {0};
  std::vector<FgrpRow> rows {};
};

[[nodiscard]] FgrpResult fgrp_solve(const std::string& json)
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

  FgrpResult r {
      .obj = li.get_obj_value(),
      .nrows = li.get_numrows(),
      .ncols = li.get_numcols(),
  };
  const auto upp = li.get_row_upp();
  const auto dual = li.get_row_dual();
  const auto collect = [&](const auto& holder)
  {
    for (const auto& [key, rows] : holder) {
      for (const auto& [buid, row] : rows) {
        r.rows.push_back({
            .block = static_cast<int>(buid),
            .rhs = upp[row],
            .dual = dual[row],
        });
      }
    }
  };
  for (const auto& group : system_lp.elements<FuelGroupLP>()) {
    collect(group.max_offtake_day_rows());
  }
  for (const auto& fuel : system_lp.elements<FuelLP>()) {
    collect(fuel.max_offtake_day_rows());
  }
  std::ranges::sort(r.rows, {}, &FgrpRow::block);
  return r;
}

/// Week of 168 hours with the caps of a calendar day on fuels in two
/// units, native or as `daily_sum` user constraints.
[[nodiscard]] std::string fgrp_week_json(bool native, std::string_view options)
{
  const std::vector<double> cap {900, 700, 0, 1100, 500, 900, 600};
  std::string blocks;
  std::string demand;
  std::string caps;
  for (int h = 0; h < 168; ++h) {
    const auto* const sep = h == 0 ? "" : ", ";
    blocks += std::format(R"({}{{"uid": {}, "duration": 1}})", sep, h + 1);
    demand += std::format("{}{}", sep, 40 + ((h * 7) % 24));
    caps += std::format("{}{}", sep, cap[static_cast<std::size_t>(h / 24)]);
  }
  const auto limit = native
      ? std::format(R"("fuel_group_array": [ {{"uid": 1, "name": "G",
          "fuels": ["A", "B"], "coefficients": [1, 0.5],
          "max_offtake_day": [[{}]]}} ],)",
                    caps)
      : std::format(R"json("user_constraint_array": [ {{"uid": 1,
          "name": "cap", "daily_sum": true, "constraint_type": "energy",
          "rhs": [[{}]], "expression":
          "2 * generator('g1').generation + 1.5 * generator('g2').generation <= 0"}} ],)json",
                    caps);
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
    "name": "diesel_week",
    {}
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": [[{}]]}} ],
    "fuel_array": [
      {{"uid": 1, "name": "A", "price": 1}},
      {{"uid": 2, "name": "B", "price": 2}} ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 0, "capacity": 15,
        "fuel": 1, "heat_rate": 2}},
      {{"uid": 2, "name": "g2", "bus": 1, "gcost": 0, "capacity": 30,
        "fuel": 2, "heat_rate": 3}},
      {{"uid": 3, "name": "coal", "bus": 1, "gcost": 60, "capacity": 45}},
      {{"uid": 4, "name": "peak", "bus": 1, "gcost": 200,
        "capacity": 200}} ]
  }}
}})",
      options,
      blocks,
      limit,
      demand);
}

}  // namespace

// ── 1. Unit ─────────────────────────────────────────────────────────────

TEST_CASE("FuelGroup - class name and JSON round trip")  // NOLINT
{
  CHECK(std::string_view {FuelGroup::class_name.full_name()} == "FuelGroup");
  CHECK(std::string_view {FuelGroup::class_name.snake_case()} == "fuel_group");

  constexpr std::string_view input = R"({
    "uid": 1, "name": "diesel", "description": "one supply",
    "fuels": ["A", 2], "coefficients": [1, 0.5],
    "max_offtake_day": 9277, "max_offtake_day_cost": 10,
    "offtake_day_start_hour": 6})";
  const auto first = daw::json::from_json<FuelGroup>(input, StrictParsePolicy);
  const auto again = daw::json::from_json<FuelGroup>(daw::json::to_json(first),
                                                     StrictParsePolicy);
  for (const auto& g : {first, again}) {
    CHECK(g.uid == Uid {1});
    CHECK(g.name == "diesel");
    CHECK(g.description.value_or("") == "one supply");
    REQUIRE(g.fuels.size() == 2);
    CHECK(std::get<Name>(g.fuels[0]) == "A");
    CHECK(std::get<Uid>(g.fuels[1]) == Uid {2});
    REQUIRE(g.coefficients.size() == 2);
    CHECK(g.coefficients[1] == doctest::Approx(0.5));
    CHECK(g.max_offtake_day.has_value());
    CHECK(g.max_offtake_day_cost.has_value());
    CHECK(g.offtake_day_start_hour.value_or(-1.0) == doctest::Approx(6.0));
  }
}

TEST_CASE("FuelGroup - input errors")  // NOLINT
{
  const auto valid = [](std::string_view members, std::string_view cap)
  {
    auto planning = parse_planning_json(
        fgrp_json(fgrp_chronological, fgrp_group(members, cap)));
    return validate_planning(planning).errors.empty();
  };
  const auto build = [](std::string_view members)
  {
    return PlanningLP(parse_planning_json(
        fgrp_json(fgrp_chronological, fgrp_group(members, fgrp_cap))));
  };
  CHECK(valid(fgrp_members, fgrp_cap));
  for (const std::string_view members :
       {
           R"("fuels": ["A", "nope"])",
           R"("fuels": ["A", "B"], "coefficients": [1])",
       })
  {
    CAPTURE(members);
    CHECK_FALSE(valid(members, fgrp_cap));
    CHECK_THROWS((void)build(members));
  }
  for (const std::string_view members :
       {
           R"("fuels": [])",
           R"("fuels": ["A", 1])",
           R"("fuels": ["A"], "coefficients": [0])",
           R"("fuels": ["A"], "coefficients": [-1])",
       })
  {
    CAPTURE(members);
    CHECK_FALSE(valid(members, fgrp_cap));
  }
  CHECK_FALSE(valid(fgrp_members, R"(, "max_offtake_day": -1)"));
  CHECK_FALSE(valid(fgrp_members, R"(, "offtake_day_start_hour": 24)"));
}

TEST_CASE("FuelGroup - without a cap the LP is the same")  // NOLINT
{
  const auto base = fgrp_solve(fgrp_json(fgrp_chronological, ""));
  // gA 960 MWh at 2 USD/MWh, gB 1440 MWh at 4 USD/MWh.
  CHECK(base.obj == doctest::Approx((960.0 * 2.0) + (1440.0 * 4.0)));
  for (const std::string_view cap :
       {
           "",
           R"(, "offtake_day_start_hour": 6, "max_offtake_day_cost": 5)",
           R"(, "active": 0, "max_offtake_day": 1)",
       })
  {
    CAPTURE(cap);
    const auto r = fgrp_solve(
        fgrp_json(fgrp_chronological, fgrp_group(fgrp_members, cap)));
    CHECK(r.rows.empty());
    CHECK(r.nrows == base.nrows);
    CHECK(r.ncols == base.ncols);
    CHECK(r.obj == doctest::Approx(base.obj));
  }
  // A hard cap adds its 3 rows and no column.
  const auto capped = fgrp_solve(
      fgrp_json(fgrp_chronological, fgrp_group(fgrp_members, fgrp_cap)));
  CHECK(capped.nrows == base.nrows + 3);
  CHECK(capped.ncols == base.ncols);
}

// ── 2. Solved by hand ───────────────────────────────────────────────────

TEST_CASE("FuelGroup - rows of a chronological stage")  // NOLINT
{
  // Days of 6, 24 and 18 h: 400·6/24, 1200 and 1200·18/24 t.
  const auto r = fgrp_solve(
      fgrp_json(fgrp_chronological, fgrp_group(fgrp_members, fgrp_cap)));
  REQUIRE(r.rows.size() == 3);
  CHECK(r.rows[0].block == 1);
  CHECK(r.rows[1].block == 5);
  CHECK(r.rows[2].block == 8);
  CHECK(r.rows[0].rhs == doctest::Approx(100.0));
  CHECK(r.rows[1].rhs == doctest::Approx(1200.0));
  CHECK(r.rows[2].rhs == doctest::Approx(900.0));
  // Day 0: 50 MWh of gA, a ton saves (100 - 2) / 2 USD.  The other days
  // use gA fully and gB at the margin: (100 - 4) / 2 USD/t.
  CHECK(r.rows[0].dual == doctest::Approx(-49.0));
  CHECK(r.rows[1].dual == doctest::Approx(-48.0));
  CHECK(r.rows[2].dual == doctest::Approx(-48.0));
  // gA 50 + 480 + 360 MWh, gB 120 + 90 MWh, backup 1300 MWh.
  CHECK(r.obj == doctest::Approx((890.0 * 2.0) + (210.0 * 4.0) + 130000.0));
}

TEST_CASE("FuelGroup - the other kinds of stage")  // NOLINT
{
  // 2200 t in all: gA 960 MWh, gB 140 MWh, backup 1300 MWh.
  const double cost = (960.0 * 2.0) + (140.0 * 4.0) + 130000.0;
  const auto solve = [](std::string_view stage)
  { return fgrp_solve(fgrp_json(stage, fgrp_group(fgrp_members, fgrp_cap))); };

  SUBCASE("typical day and load blocks: one row, the mean day")
  {
    for (const std::string_view stage :
         {
             R"("chronological": true, "period_hours": 24)",
             R"("chronological": false)",
         })
    {
      CAPTURE(stage);
      const auto r = solve(stage);
      REQUIRE(r.rows.size() == 1);
      CHECK(r.rows[0].rhs == doctest::Approx(2200.0));
      CHECK(r.rows[0].dual == doctest::Approx(-48.0));
      CHECK(r.obj == doctest::Approx(cost));
    }
  }
  SUBCASE("typical period of two days: the day wraps")
  {
    const auto r = solve(R"("chronological": true, "period_hours": 48)");
    REQUIRE(r.rows.size() == 2);
    CHECK(r.rows[0].block == 5);
    CHECK(r.rows[0].rhs == doctest::Approx(1200.0));
    CHECK(r.rows[1].block == 8);
    CHECK(r.rows[1].rhs == doctest::Approx(1000.0));
    CHECK(r.obj == doctest::Approx(cost));
  }
}

TEST_CASE("FuelGroup - soft cap, weights and members")  // NOLINT
{
  SUBCASE("the excess pays its cost per group unit")
  {
    // 10 USD/t is 20 USD/MWh, cheaper than the backup: 4800 t burnt,
    // 2600 t above the caps.
    const auto r = fgrp_solve(fgrp_json(
        fgrp_chronological,
        fgrp_group(
            fgrp_members,
            std::format(R"({}, "max_offtake_day_cost": 10)", fgrp_cap))));
    CHECK(r.rows.size() == 3);
    CHECK(r.obj == doctest::Approx((960.0 * 2.0) + (1440.0 * 4.0) + 26000.0));
  }
  SUBCASE("no coefficients: 1 for every fuel")
  {
    // gB counts 4 per MWh: 60 and 45 MWh in the two long days.
    const auto r = fgrp_solve(fgrp_json(
        fgrp_chronological, fgrp_group(R"("fuels": ["A", "B"])", fgrp_cap)));
    CHECK(r.obj == doctest::Approx((890.0 * 2.0) + (105.0 * 4.0) + 140500.0));
    CHECK(r.rows.back().dual == doctest::Approx(-24.0));
  }
  SUBCASE("a group of one fuel is Fuel.max_offtake_day")
  {
    const auto group = fgrp_solve(fgrp_json(
        fgrp_chronological, fgrp_group(R"("fuels": ["A"])", fgrp_cap)));
    const auto fuel = fgrp_solve(fgrp_json(fgrp_chronological, "", fgrp_cap));
    CHECK(group.obj == doctest::Approx(fuel.obj));
    REQUIRE(group.rows.size() == fuel.rows.size());
    for (std::size_t i = 0; i < fuel.rows.size(); ++i) {
      CHECK(group.rows[i].rhs == doctest::Approx(fuel.rows[i].rhs));
      CHECK(group.rows[i].dual == doctest::Approx(fuel.rows[i].dual));
    }
  }
  SUBCASE("PAMPL reads the burn of the block")
  {
    // 100 t per block of 6 h: 50 MWh of gA, 250 MWh of backup, 8 times.
    const auto r = fgrp_solve(
        fgrp_json(fgrp_chronological,
                  std::format(R"({} "user_constraint_array": [ {{"uid": 1,
              "name": "uc", "constraint_type": "raw",
              "expression": "fuel_group('G').offtake <= 100"}} ],)",
                              fgrp_group(fgrp_members, ""))));
    CHECK(r.obj == doctest::Approx(8.0 * ((50.0 * 2.0) + (250.0 * 100.0))));
  }
}

TEST_CASE("FuelGroup - each phase has the rows of its own days")  // NOLINT
{
  // Two phases of one day (4 blocks of 6 h), cap 1200 t/day in each one:
  // gA 480 MWh, gB 120 MWh, backup 600 MWh per day.
  auto planning = parse_planning_json(
      fgrp_json(fgrp_chronological,
                fgrp_group(fgrp_members, R"(, "max_offtake_day": 1200)")));
  auto& sim = planning.simulation;
  const auto stage = sim.stage_array.front();
  sim.stage_array.clear();
  sim.phase_array.clear();
  for (int p = 0; p < 2; ++p) {
    auto s = stage;
    s.uid = Uid {p + 1};
    s.first_block = Size {4} * static_cast<Size>(p);
    s.count_block = 4;
    sim.stage_array.push_back(std::move(s));
    sim.phase_array.push_back({
        .uid = Uid {p + 1},
        .first_stage = static_cast<Size>(p),
        .count_stage = 1,
    });
  }
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  REQUIRE(planning_lp.systems().front().size() == 2);
  for (auto& system : planning_lp.systems().front()) {
    CHECK(system.linear_interface().get_obj_value()
          == doctest::Approx((480.0 * 2.0) + (120.0 * 4.0) + 60000.0));
  }
}

// ── 3. Week, end to end ─────────────────────────────────────────────────

TEST_CASE("FuelGroup - a week equals the daily_sum constraint")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("fuel_group_week");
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
  const auto native = solve(fgrp_week_json(/*native=*/true, options), true);
  const auto rows = solve(fgrp_week_json(/*native=*/false, ""), false);
  CHECK(native == doctest::Approx(rows));

  bool has_dual = false;
  for (const auto& e : std::filesystem::directory_iterator(dir / "FuelGroup")) {
    has_dual = has_dual
        || e.path().filename().string().starts_with("max_offtake_day_dual");
  }
  CHECK(has_dual);
}
