// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_coverage_gaps_solver_status_async.cpp
 * @brief     solver-status JSON: async block, lp_task_stats, scene arrays
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coverage audit 2026-11-22: the async-mode block (`max_async_spread >
 * 0`), the `lp_task_stats` block and the per-result `scene_iterations`
 * array of `build_iteration_status` had zero hits.  `gtopt_monitor` /
 * `run_gtopt` parse this file with a strict JSON parser, so the tests
 * parse the serialised document back (daw_json_link) instead of
 * matching its text.
 */

#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/solver_status_document.hpp>

using namespace gtopt;

namespace
{

/// Value at @p path (daw_json_link member path) of a status document.
template<typename T>
[[nodiscard]] T async_status_value(const std::string& json, const char* path)
{
  return daw::json::from_json<T>(json, path);
}

}  // namespace

TEST_CASE("build_iteration_status emits async + lp_task_stats blocks")
{
  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {3},
      .gap = 0.02,
      .lower_bound = 980.0,
      .upper_bound = 1000.0,
      .max_iterations = 50,
      .min_iterations = 2,
      .solver = "highs/1.15",
      .method = "sddp",
      .scene_iterations = {3, 4, 2},
      .scene_states = {"training", "simulation", "done"},
      .converged_scenes = 1,
      .spread = 2,
      .max_async_spread = 3,
      .pool_tasks_pending = 5,
      .pool_tasks_active = 4,
      .pool_cpu_load = 87.5,
      .lp_tasks_dispatched = 42,
      .avg_lp_task_cpu_pct = 95.25,
      .avg_lp_task_rss_delta_mb = 12.5,
  };

  std::vector<SDDPIterationResult> results(2);
  results[0].iteration_index = IterationIndex {1};
  results[0].scene_upper_bounds = {1.0, 2.0};
  results[0].scene_lower_bounds = {0.5, 1.5};
  results[0].scene_iterations = {1, 1, 1};
  results[1].iteration_index = IterationIndex {2};
  results[1].scene_iterations = {2, 3, 1};

  auto doc = build_iteration_status(results, 2.5, snap);
  SolverMonitor monitor;  // no thread started
  monitor.fill_realtime(doc);
  const auto json = solver_status_to_json(doc);
  REQUIRE_FALSE(json.empty());

  SUBCASE("async block content")
  {
    CHECK(async_status_value<int>(json, "async.max_async_spread") == 3);
    CHECK(async_status_value<int>(json, "async.converged_scenes") == 1);
    CHECK(async_status_value<int>(json, "async.spread") == 2);
    CHECK(async_status_value<int>(json, "async.pool_tasks_pending") == 5);
    CHECK(async_status_value<int>(json, "async.pool_tasks_active") == 4);
    CHECK(async_status_value<double>(json, "async.pool_cpu_load")
          == doctest::Approx(87.5));
    CHECK(async_status_value<std::vector<int>>(json, "async.scene_iterations")
          == std::vector<int> {3, 4, 2});
    CHECK(
        async_status_value<std::vector<std::string>>(json, "async.scene_states")
        == std::vector<std::string> {"training", "simulation", "done"});
  }

  SUBCASE("lp_task_stats block content")
  {
    CHECK(async_status_value<int>(json, "lp_task_stats.dispatched") == 42);
    // Rounded to one decimal, as the status file always carried it.
    CHECK(async_status_value<double>(json, "lp_task_stats.avg_cpu_pct")
          == doctest::Approx(95.3));
    CHECK(async_status_value<double>(json, "lp_task_stats.avg_rss_delta_mb")
          == doctest::Approx(12.5));
  }

  SUBCASE("per-result scene_iterations arrays")
  {
    CHECK(async_status_value<std::vector<int>>(json,
                                               "history[0].scene_iterations")
          == std::vector<int> {1, 1, 1});
    CHECK(async_status_value<std::vector<int>>(json,
                                               "history[1].scene_iterations")
          == std::vector<int> {2, 3, 1});
    CHECK(async_status_value<std::vector<double>>(
              json, "history[0].scene_upper_bounds")
          == std::vector<double> {1.0, 2.0});
  }

  SUBCASE("monitor members present")
  {
    CHECK(json.contains("\"realtime\""));
    CHECK(json.contains("\"pool_memory_percent\""));
  }
}

TEST_CASE("build_iteration_status omits async / lp_task_stats when idle")
{
  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {1},
      .max_iterations = 10,
  };
  auto doc = build_iteration_status({}, 0.0, snap);
  CHECK_FALSE(doc.async.has_value());
  CHECK_FALSE(doc.lp_task_stats.has_value());
  SolverMonitor monitor;
  monitor.fill_realtime(doc);
  const auto json = solver_status_to_json(doc);
  CHECK_FALSE(json.contains("\"async\""));
  CHECK_FALSE(json.contains("\"lp_task_stats\""));
  CHECK(async_status_value<int>(json, "max_iterations") == 10);
}
