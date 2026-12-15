// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_validate_option_ranges.cpp
 * @brief     Option values out of the schema ranges are input errors
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression tests of the 1.4.0 option-range review: values such as
 * `scale_objective = -1` (objective sign flipped), `demand_fail_cost = -1`
 * (load shedding paid), `threads = -3` and `max_iterations = -5` ran and
 * silently changed the results.  They are now rejected before any heavy
 * work with exit code 2 and a message naming the option, the value, the
 * allowed range and the input layer that set it.
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/hardware_info.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/validate_option_ranges.hpp>

#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr auto optrange_case_json = R"({
  "options": {
    "output_compression": "uncompressed",
    "output_format": "csv",
    "model_options": {"demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "optrange",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
})";

/// The case written to a fresh dir; returns the stem gtopt_main takes.
[[nodiscard]] std::filesystem::path optrange_write_case(std::string_view tag)
{
  const auto dir = gtopt::test::unique_test_dir(tag);
  const auto file = dir / "case.json";
  std::ofstream ofs(file);
  ofs << optrange_case_json;
  ofs.close();
  return dir / "case";
}

/// One layer per input source, as configure_planning builds them.
[[nodiscard]] std::vector<OptionLayer> optrange_layers(
    const PlanningOptions& json, const PlanningOptions& set)
{
  return {
      {.name = "the planning JSON", .json = planning_options_to_json(json)},
      {.name = "the config file", .json = planning_options_to_json(json)},
      {.name = "--set", .json = planning_options_to_json(set)},
      {.name = "a command-line flag", .json = planning_options_to_json(set)},
  };
}

[[nodiscard]] std::vector<std::string> optrange_check(
    const PlanningOptions& opts)
{
  return check_option_ranges(optrange_layers(opts, opts));
}

[[nodiscard]] double optrange_obj(const std::filesystem::path& out_dir)
{
  auto table = read_csv_table_file(out_dir / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  REQUIRE(tbl->num_rows() >= 1);
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(obj != nullptr);
  return test_helpers::chunk_value_at(obj->chunk(0), 0);
}

}  // namespace

TEST_CASE("check_option_ranges - values out of the schema ranges")  // NOLINT
{
  SUBCASE("defaults and boundary values are accepted")
  {
    CHECK(optrange_check(PlanningOptions {}).empty());
    PlanningOptions o;
    o.model_options.scale_objective = 1.0;
    o.model_options.demand_fail_cost = 0.0;
    o.solver_options.threads = 0;
    o.sddp_options.max_iterations = 0;
    CHECK(optrange_check(o).empty());
  }

  SUBCASE("scale_objective <= 0 is rejected")
  {
    for (const double v : {-1.0, 0.0}) {
      PlanningOptions o;
      o.model_options.scale_objective = v;
      const auto errs = optrange_check(o);
      REQUIRE(errs.size() == 1);
      CHECK(errs.front().contains("model_options.scale_objective"));
      CHECK(errs.front().contains("> 0"));
      CHECK(errs.front().contains("Invalid"));
    }
  }

  SUBCASE("negative demand_fail_cost is rejected")
  {
    PlanningOptions o;
    o.model_options.demand_fail_cost = -1.0;
    const auto errs = optrange_check(o);
    REQUIRE(errs.size() == 1);
    CHECK(errs.front().contains("model_options.demand_fail_cost = -1"));
    CHECK(errs.front().contains("in [0, 1e+12]"));
  }

  SUBCASE("negative sddp max_iterations, solver threads and tolerances")
  {
    PlanningOptions o;
    o.sddp_options.max_iterations = -5;
    o.solver_options.threads = -3;
    o.solver_options.optimal_eps = 0.0;
    o.solver_options.mip_gap = -0.1;
    const auto errs = optrange_check(o);
    REQUIRE(errs.size() == 4);
    const auto has = [&errs](std::string_view s)
    {
      return std::ranges::any_of(
          errs, [s](const std::string& e) { return e.contains(s); });
    };
    CHECK(has("sddp_options.max_iterations = -5"));
    CHECK(has("solver_options.threads = -3"));
    CHECK(has("solver_options.optimal_eps = 0"));
    CHECK(has("solver_options.mip_gap = -0.1"));
  }

  SUBCASE("huge costs and future-cost bounds are rejected")
  {
    PlanningOptions o;
    o.model_options.demand_fail_cost = 9.22e18;
    o.sddp_options.alpha_min = 1e20;
    auto errs = optrange_check(o);
    REQUIRE(errs.size() == 2);
    CHECK(errs[0].contains("model_options.demand_fail_cost"));
    CHECK(errs[1].contains("sddp_options.alpha_min = 1e+20"));
    PlanningOptions ok;
    ok.model_options.demand_fail_cost = 1e6;
    ok.sddp_options.alpha_min = -1e15;
    CHECK(optrange_check(ok).empty());
  }

  SUBCASE("cascade level overrides are checked too")
  {
    PlanningOptions o;
    o.cascade_options.level_array.resize(2);
    o.cascade_options.level_array[1].model_options = ModelOptions {
        .demand_fail_cost = -2.0,
    };
    const auto errs = optrange_check(o);
    REQUIRE(errs.size() == 1);
    CHECK(errs.front().contains(
        "cascade_options.level_array.1.model_options.demand_fail_cost"));
  }

  SUBCASE("the message names the layer that set the value")
  {
    PlanningOptions json;
    json.model_options.demand_fail_cost = -1.0;
    PlanningOptions set = json;
    auto errs = check_option_ranges(optrange_layers(json, set));
    REQUIRE(errs.size() == 1);
    CHECK(errs.front().contains("set by the planning JSON"));

    PlanningOptions good;
    errs = check_option_ranges(optrange_layers(good, set));
    REQUIRE(errs.size() == 1);
    CHECK(errs.front().contains("set by --set"));
  }
}

TEST_CASE("clamp_solver_threads - absurd thread counts")  // NOLINT
{
  const int hw = std::max({
      1,
      static_cast<int>(std::thread::hardware_concurrency()),
      static_cast<int>(detected_physical_concurrency()),
  });
  PlanningOptions o;
  o.solver_options.threads = 100000;
  o.sddp_options.forward_solver_options = SolverOptions {.threads = 100000};
  o.monolithic_options.solver_options = SolverOptions {.threads = 1};
  clamp_solver_threads(o);
  CHECK(o.solver_options.threads == hw);
  CHECK(o.sddp_options.forward_solver_options.value_or(SolverOptions {}).threads
        == hw);
  CHECK(o.monolithic_options.solver_options.value_or(SolverOptions {}).threads
        == 1);

  PlanningOptions z;
  clamp_solver_threads(z);
  CHECK(z.solver_options.threads == 0);  // 0 = automatic, kept
}

TEST_CASE("gtopt_main - option values out of range exit 2")  // NOLINT
{
  const auto check_rejected = [](const MainOptions& opts,
                                 std::string_view option,
                                 std::string_view origin)
  {
    const auto result = gtopt_main(opts);
    REQUIRE_FALSE(result.has_value());
    CHECK(classify_error_exit_code(result.error()) == 2);
    CHECK(result.error().contains(option));
    CHECK(result.error().contains(origin));
  };

  const auto stem = optrange_write_case("optrange_bad");
  const auto out = gtopt::test::unique_test_path("optrange_bad_out");

  SUBCASE("--set model_options.scale_objective=-1")
  {
    check_rejected(
        MainOptions {
            .planning_files = {stem.string()},
            .output_directory = out.string(),
            .set_options = {"model_options.scale_objective=-1"},
        },
        "model_options.scale_objective = -1",
        "set by --set");
  }
  SUBCASE("--set model_options.demand_fail_cost=-1")
  {
    check_rejected(
        MainOptions {
            .planning_files = {stem.string()},
            .output_directory = out.string(),
            .set_options = {"model_options.demand_fail_cost=-1"},
        },
        "model_options.demand_fail_cost = -1",
        "set by --set");
  }
  SUBCASE("--threads -4")
  {
    check_rejected(
        MainOptions {
            .planning_files = {stem.string()},
            .output_directory = out.string(),
            .threads = -4,
        },
        "solver_options.threads = -4",
        "set by a command-line flag");
  }
  SUBCASE("--set sddp_options.max_iterations=-5")
  {
    check_rejected(
        MainOptions {
            .planning_files = {stem.string()},
            .output_directory = out.string(),
            .set_options = {"sddp_options.max_iterations=-5"},
        },
        "sddp_options.max_iterations = -5",
        "set by --set");
  }
}

TEST_CASE(  // NOLINT
    "gtopt_main - boundary option values solve with the same objective")
{
  const auto run = [](std::string_view tag,
                      std::vector<std::string> sets,
                      std::optional<int> threads = {})
  {
    const auto stem = optrange_write_case(tag);
    const auto out = gtopt::test::unique_test_path(std::string {tag} + "_o");
    const auto result = gtopt_main(MainOptions {
        .planning_files = {stem.string()},
        .output_directory = out.string(),
        .threads = threads,
        .set_options = std::move(sets),
    });
    REQUIRE(result.has_value());
    CHECK(result.value_or(-1) == 0);
    return optrange_obj(out);
  };

  // 50 MW x 1 h x 10 USD/MWh = 500 USD, whatever the scale.
  const double base = run("optrange_base", {});
  CHECK(base == doctest::Approx(500.0));
  CHECK(run("optrange_scale1", {"model_options.scale_objective=1"})
        == doctest::Approx(base));
  // demand_fail_cost = 0 is valid: shedding is free, so the solver sheds
  // the whole load (0 USD) instead of being paid for it (-1 gave < 0).
  CHECK(run("optrange_dfc0", {"model_options.demand_fail_cost=0"})
        == doctest::Approx(0.0));
  CHECK(run("optrange_threads0", {}, 0) == doctest::Approx(base));
  CHECK(run("optrange_threads_big", {"solver_options.threads=100000"})
        == doctest::Approx(base));
}
