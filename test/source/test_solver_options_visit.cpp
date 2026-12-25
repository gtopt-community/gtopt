// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_options_visit.cpp
 * @brief     Every SolverOptions block is reached by the option passes
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: the `param_file` resolution, the deterministic mode and the
 * `advanced_basis` reset listed the blocks by hand and skipped the ones of
 * the cascade levels (a level `param_file` was ignored without a message,
 * `--deterministic` kept the level's solver threads).
 */

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/solver_options_visit.hpp>
#include <gtopt/solver_param_file.hpp>
#include <gtopt/validate_option_ranges.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// The option paths of all the blocks of `sov_all_blocks`.
constexpr std::array<std::string_view, 9> sov_paths {
    "solver_options",
    "monolithic_options.solver_options",
    "monolithic_options.mip_start.relax.solver_options",
    "sddp_options.forward_solver_options",
    "sddp_options.backward_solver_options",
    "cascade_options.sddp_options.forward_solver_options",
    "cascade_options.sddp_options.backward_solver_options",
    "cascade_options.level_array.1.sddp_options.forward_solver_options",
    "cascade_options.level_array.1.sddp_options.backward_solver_options",
};

/// Options with @p so in every place that holds a solver block.  Level 0
/// has no `sddp_options`, level 1 has both blocks.
[[nodiscard]] PlanningOptions sov_all_blocks(const SolverOptions& so)
{
  PlanningOptions o;
  o.solver_options = so;
  o.monolithic_options.solver_options = so;
  MipStartOptions mip_start;
  mip_start.relax.solver_options = so;
  o.monolithic_options.mip_start = std::move(mip_start);
  o.sddp_options.forward_solver_options = so;
  o.sddp_options.backward_solver_options = so;
  o.cascade_options.sddp_options.forward_solver_options = so;
  o.cascade_options.sddp_options.backward_solver_options = so;
  CascadeLevelMethod method;
  method.forward_solver_options = so;
  method.backward_solver_options = so;
  CascadeLevel with_method;
  with_method.sddp_options = std::move(method);
  o.cascade_options.level_array.emplace_back();
  o.cascade_options.level_array.push_back(std::move(with_method));
  return o;
}

constexpr std::string_view sov_case_json = R"({
  "options": {
    "output_compression": "uncompressed",
    "model_options": {"demand_fail_cost": 1000},
    "solver_options": {"threads": 2},
    "cascade_options": {
      "level_array": [
        {"uid": 1, "name": "l0", "sddp_options": {"max_iterations": 1}},
        {"uid": 2, "name": "l1", "sddp_options": {
          "forward_solver_options": {"threads": 2},
          "backward_solver_options": {"threads": 2}
        }}
      ]
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "sov",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
})";

}  // namespace

TEST_CASE("for_each_solver_options visits every block once")  // NOLINT
{
  std::vector<std::string> seen;
  const auto record =
      [&seen](const SolverOptions& /*so*/, std::string_view path)
  { seen.emplace_back(path); };

  auto options = sov_all_blocks(SolverOptions {});
  for_each_solver_options(options, record);
  CHECK(std::ranges::equal(seen, sov_paths));

  // const options: const blocks
  seen.clear();
  for_each_solver_options(std::as_const(options), record);
  CHECK(std::ranges::equal(seen, sov_paths));

  // unset blocks are skipped; the global block always exists
  seen.clear();
  PlanningOptions empty;
  for_each_solver_options(empty, record);
  CHECK(seen == std::vector<std::string> {"solver_options"});
}

TEST_CASE("clamp_solver_threads reaches every solver block")  // NOLINT
{
  auto options = sov_all_blocks(SolverOptions {.threads = 100000});
  clamp_solver_threads(options);
  for_each_solver_options(options,
                          [](const SolverOptions& so, std::string_view path)
                          {
                            CAPTURE(path);
                            CHECK(so.threads < 100000);
                            CHECK(so.threads >= 1);
                          });
}

TEST_CASE("PlanningOptionsLP drops advanced_basis of every block")  // NOLINT
{
  const PlanningOptionsLP lp {
      sov_all_blocks(SolverOptions {.advanced_basis = true})};
  // The accessors return the cleaned blocks (global + cascade levels).
  CHECK_FALSE(lp.solver_options().advanced_basis);
  CHECK_FALSE(lp.sddp_forward_solver_options().advanced_basis);
  const auto& levels = lp.cascade_levels();
  REQUIRE(levels.size() == 2);
  const auto method = levels[1].sddp_options.value_or(CascadeLevelMethod {});
  REQUIRE(method.forward_solver_options.has_value());
  REQUIRE(method.backward_solver_options.has_value());
  CHECK_FALSE(
      method.forward_solver_options.value_or(SolverOptions {}).advanced_basis);
  CHECK_FALSE(
      method.backward_solver_options.value_or(SolverOptions {}).advanced_basis);
}

TEST_CASE("resolve_solver_param_files reaches the cascade levels")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sov_prm");
  std::ofstream {dir / "level.opt"} << "simplex_iteration_limit = 5\n";

  SUBCASE("a file of the case directory: resolved in all nine blocks")
  {
    SolverOptions so;
    so.param_file = "level.opt";
    auto options = sov_all_blocks(so);
    options.input_directory = dir.string();
    CHECK(resolve_solver_param_files(options) == 0);
    for_each_solver_options(
        options,
        [&dir](const SolverOptions& block, std::string_view path)
        {
          CAPTURE(path);
          const std::filesystem::path got {block.param_file.value_or("")};
          CHECK(got.is_absolute());
          CHECK(got.filename() == "level.opt");
          CHECK(std::filesystem::equivalent(got, dir / "level.opt"));
        });
  }

  SUBCASE("a missing file of one level is counted")
  {
    PlanningOptions options;
    options.input_directory = dir.string();
    SolverOptions so;
    so.param_file = "missing.opt";
    CascadeLevelMethod method;
    method.forward_solver_options = so;
    CascadeLevel level;
    level.sddp_options = std::move(method);
    options.cascade_options.level_array.push_back(std::move(level));
    CHECK(resolve_solver_param_files(options) == 1);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("--deterministic sets one thread in the cascade levels")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sov_det");
  const auto json = dir / "case.json";
  std::ofstream {json} << sov_case_json;

  std::ostringstream captured;
  auto* const old = std::cout.rdbuf(captured.rdbuf());
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {json.string()},
      .check_options = true,
      .deterministic = true,
  });
  std::cout.rdbuf(old);
  REQUIRE(rc.has_value());
  CHECK(rc.value_or(-1) == 0);
  // `--check-options` prints the effective `options` object.
  const auto effective =
      parse_planning_json(std::format(R"({{"options": {}}})", captured.str()));

  // The case gives threads = 2 to the global block and to the two blocks
  // of level 1; the deterministic mode sets all three to 1.  A block the
  // text does not give is read back empty (threads = 0, inherit).
  std::vector<std::string> single;
  for_each_solver_options(
      effective.options,
      [&single](const SolverOptions& so, std::string_view path)
      {
        CAPTURE(path);
        CHECK(so.threads <= 1);
        if (so.threads == 1) {
          single.emplace_back(path);
        }
      });
  for (const std::string_view path :
       {
           "solver_options",
           "cascade_options.level_array.1.sddp_options.forward_solver_options",
           "cascade_options.level_array.1.sddp_options.backward_solver_options",
       })
  {
    CAPTURE(path);
    CHECK(std::ranges::contains(single, path));
  }
  std::filesystem::remove_all(dir);
}
