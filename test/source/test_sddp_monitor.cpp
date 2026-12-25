/**
 * @file      test_solver_status.hpp
 * @brief     Unit tests for the SDDP monitoring API
 * @date      2026-03-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Tests:
 *  1. SolverStatusSnapshot default construction
 *  2. SDDPIterationResult default construction
 *  3. write_solver_status produces valid JSON with expected keys
 *  4. write_solver_status handles empty results vector
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/build_info.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/solver_status_document.hpp>
#include <unistd.h>

#include "log_capture.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Value at @p path (daw_json_link member path, e.g. `history[0].gap`) of
/// a status document: the tests read the JSON, they never match its text.
template<typename T>
[[nodiscard]] T monitor_json_value(const std::string& json, const char* path)
{
  return daw::json::from_json<T>(json, path);
}

}  // namespace

// ─── SolverStatusSnapshot tests
// ───────────────────────────────────────────────

TEST_CASE("SolverStatusSnapshot default construction")  // NOLINT
{
  using namespace gtopt;

  const SolverStatusSnapshot snap {};

  CHECK(snap.iteration_index == 0);
  CHECK(snap.gap == doctest::Approx(0.0));
  CHECK(snap.lower_bound == doctest::Approx(0.0));
  CHECK(snap.upper_bound == doctest::Approx(0.0));
  CHECK_FALSE(snap.converged);
  CHECK(snap.max_iterations == 0);
  CHECK(snap.min_iterations == 0);
  CHECK(snap.current_pass == 0);
  CHECK(snap.scenes_done == 0);
}

TEST_CASE("SolverStatusSnapshot with custom values")  // NOLINT
{
  using namespace gtopt;

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {5},
      .gap = 0.01,
      .lower_bound = 1000.0,
      .upper_bound = 1010.0,
      .converged = true,
      .max_iterations = 100,
      .min_iterations = 2,
      .current_pass = 1,
      .scenes_done = 3,
  };

  CHECK(snap.iteration_index == 5);
  CHECK(snap.gap == doctest::Approx(0.01));
  CHECK(snap.lower_bound == doctest::Approx(1000.0));
  CHECK(snap.upper_bound == doctest::Approx(1010.0));
  CHECK(snap.converged);
  CHECK(snap.max_iterations == 100);
  CHECK(snap.min_iterations == 2);
  CHECK(snap.current_pass == 1);
  CHECK(snap.scenes_done == 3);
}

// ─── SDDPIterationResult default construction ───────────────────────────────

TEST_CASE("SDDPIterationResult default construction")  // NOLINT
{
  using namespace gtopt;

  const SDDPIterationResult result {};

  CHECK(result.iteration_index == IterationIndex {0});
  CHECK(result.lower_bound == doctest::Approx(0.0));
  CHECK(result.upper_bound == doctest::Approx(0.0));
  CHECK(result.gap == doctest::Approx(0.0));
  CHECK_FALSE(result.converged);
  CHECK(result.cuts_added == 0);
  CHECK_FALSE(result.feasibility_issue);
  CHECK(result.forward_pass_s == doctest::Approx(0.0));
  CHECK(result.backward_pass_s == doctest::Approx(0.0));
  CHECK(result.iteration_s == doctest::Approx(0.0));
  CHECK(result.infeasible_cuts_added == 0);
  CHECK(result.scene_upper_bounds.empty());
  CHECK(result.scene_lower_bounds.empty());
  CHECK(result.scene_feasible.empty());
}

// ─── Scene-feasibility headline propagation ─────────────────────────────────
//
// `SDDPIterationResult::scene_feasible` is the structural backing for the
// `feasible=K/N` clause in the per-iteration log headline (sddp_iteration.cpp
// commit 4dd87e17).  It is populated by copy from
// `ForwardPassOutcome::scene_feasible` so that downstream code can still
// read the outcome's own copy after `ir` takes its snapshot.  These tests
// pin the propagation contract and the K/N-count semantics that the log
// formatter depends on.

TEST_CASE(  // NOLINT
    "SDDPIterationResult scene_feasible — populated by copy from "
    "ForwardPassOutcome")
{
  using namespace gtopt;

  // Synthesise a forward outcome with a 4-scene mix:  s0 / s2 / s3 feasible,
  // s1 infeasible.  The training-pass code path in
  // `sddp_iteration.cpp::solve` sets `ir.scene_feasible = fwd->scene_feasible`
  // (copy, not move — see commit 4dd87e17).  Mimic that here.
  ForwardPassOutcome fwd {};
  fwd.scene_feasible = std::vector<uint8_t> {1, 0, 1, 1};
  fwd.scene_upper_bounds = {100.0, 0.0, 200.0, 300.0};

  SDDPIterationResult ir {};
  ir.scene_feasible = fwd.scene_feasible;  // mirrors the copy in solve()
  ir.scene_upper_bounds = fwd.scene_upper_bounds;

  // Forward outcome's vector must survive the copy — many downstream call
  // sites (`run_backward_pass_all_scenes`, `save_cuts_for_iteration`, the
  // sim-pass `output_skipped` loop) still read `fwd->scene_feasible` after
  // `ir` is populated.  An earlier draft moved instead of copying and
  // crashed on `std::span` out-of-bounds when the bounds-computation read
  // the moved-from vector.
  REQUIRE(fwd.scene_feasible.size() == 4);
  CHECK(fwd.scene_feasible[0] == 1);
  CHECK(fwd.scene_feasible[1] == 0);
  CHECK(fwd.scene_feasible[2] == 1);
  CHECK(fwd.scene_feasible[3] == 1);

  // Result mirrors the source.
  REQUIRE(ir.scene_feasible.size() == 4);
  CHECK(ir.scene_feasible[0] == 1);
  CHECK(ir.scene_feasible[1] == 0);
  CHECK(ir.scene_feasible[2] == 1);
  CHECK(ir.scene_feasible[3] == 1);
}

TEST_CASE(  // NOLINT
    "SDDPIterationResult scene_feasible — K/N count semantics for the "
    "feasible=K/N log clause")
{
  using namespace gtopt;

  // The log headline emits ``feasible=K/N`` only when K < N.  K is computed
  // as ``std::ranges::count(scene_feasible, uint8_t{1})``; N is
  // ``scene_feasible.size()``.  Pin both edge cases the formatter cares
  // about.

  SUBCASE("all-feasible — clause suppressed (K == N)")
  {
    SDDPIterationResult ir {};
    ir.scene_feasible = {1, 1, 1};
    const auto n_total = ir.scene_feasible.size();
    const auto n_feasible = static_cast<std::size_t>(
        std::ranges::count(ir.scene_feasible, uint8_t {1}));
    CHECK(n_feasible == 3);
    CHECK(n_total == 3);
    // Clause-suppression condition is `n_total > 0 && n_feasible < n_total`
    // → false here, so the headline stays terse.
    CHECK_FALSE(n_feasible < n_total);
  }

  SUBCASE("partial — clause present (K < N), CEN-scale 7/16")
  {
    SDDPIterationResult ir {};
    // Mirror the large hydrothermal case 2026-05-02 trace_30 single-bus: 7/16
    // feasible.
    ir.scene_feasible = {0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0, 0};
    // Wait — that's 5/16.  Use the trace_30 mix: feasible scenes were
    // s2, s4, s5, s6, s8, s9, s14 → 7 of 16.
    ir.scene_feasible = {0, 0, 1, 0, 1, 1, 1, 0, 1, 1, 0, 0, 0, 0, 1, 0};
    const auto n_total = ir.scene_feasible.size();
    const auto n_feasible = static_cast<std::size_t>(
        std::ranges::count(ir.scene_feasible, uint8_t {1}));
    CHECK(n_total == 16);
    CHECK(n_feasible == 7);
    CHECK(n_feasible < n_total);  // clause emitted
  }

  SUBCASE("all-infeasible — clause present (K = 0)")
  {
    SDDPIterationResult ir {};
    ir.scene_feasible = {0, 0, 0, 0};
    const auto n_total = ir.scene_feasible.size();
    const auto n_feasible = static_cast<std::size_t>(
        std::ranges::count(ir.scene_feasible, uint8_t {1}));
    CHECK(n_total == 4);
    CHECK(n_feasible == 0);
    CHECK(n_feasible < n_total);
  }

  SUBCASE("empty (no scenes recorded) — clause suppressed")
  {
    // Async-mode path can leave `scene_feasible` empty (scenes complete
    // out-of-order with no aggregate snapshot).  The formatter must emit
    // no clause in this case — `n_total > 0` guards against it.
    SDDPIterationResult ir {};
    REQUIRE(ir.scene_feasible.empty());
    const auto n_total = ir.scene_feasible.size();
    CHECK(n_total == 0);
    // Headline condition `n_total > 0 && n_feasible < n_total` short-circuits
    // → no clause.
    CHECK_FALSE(n_total > 0);
  }
}

// ─── write_solver_status tests ────────────────────────────────────────────

TEST_CASE("write_solver_status produces valid JSON")  // NOLINT
{
  using namespace gtopt;

  const auto tmp_file =
      (std::filesystem::temp_directory_path() / "gtopt_test_sddp_status.json")
          .string();

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {3},
      .gap = 0.05,
      .lower_bound = 950.0,
      .upper_bound = 1000.0,
      .converged = false,
      .max_iterations = 100,
      .min_iterations = 2,
      .current_pass = 1,
      .scenes_done = 4,
      .aperture_solves = 72,
      .aperture_infeasible = 5,
      .aperture_failed = 1,
      .aperture_dropped_last_iteration = 2,
      .aperture_fcuts_last_iteration = 3,
      .aperture_fcuts = 4,
      .aperture_fcut_fallbacks = 1,
      .aperture_fcut_switched = 2,
  };

  std::vector<SDDPIterationResult> results;
  results.push_back(SDDPIterationResult {
      .iteration_index = IterationIndex {1},
      .lower_bound = 800.0,
      .upper_bound = 1200.0,
      .gap = 0.33,
      .converged = false,
      .cuts_added = 2,
      .feasibility_issue = false,
      .forward_pass_s = 0.5,
      .backward_pass_s = 0.3,
      .iteration_s = 0.8,
      .infeasible_cuts_added = 0,
      .scene_upper_bounds =
          {
              1200.0,
          },
      .scene_lower_bounds =
          {
              800.0,
          },
  });
  results.push_back(SDDPIterationResult {
      .iteration_index = IterationIndex {2},
      .lower_bound = 900.0,
      .upper_bound = 1050.0,
      .gap = 0.14,
      .converged = false,
      .cuts_added = 2,
      .feasibility_issue = false,
      .apertures_dropped = 3,
      .forward_pass_s = 0.4,
      .backward_pass_s = 0.2,
      .iteration_s = 0.6,
      .infeasible_cuts_added = 0,
      .scene_upper_bounds =
          {
              1050.0,
          },
      .scene_lower_bounds =
          {
              900.0,
          },
  });

  // Default-constructed SolverMonitor (no background thread started)
  SolverMonitor monitor;

  write_solver_status(tmp_file, results, 2.5, snap, monitor);
  CHECK(std::filesystem::exists(tmp_file));

  // Read the file content
  const std::ifstream ifs(tmp_file);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const auto content = oss.str();

  // Verify key JSON fields (parsed, not matched as text)
  CHECK(monitor_json_value<int>(content, "version") == 1);
  CHECK(monitor_json_value<int>(content, "iteration") == 3);
  CHECK(monitor_json_value<double>(content, "gap") == doctest::Approx(0.05));
  CHECK_FALSE(monitor_json_value<bool>(content, "converged"));
  CHECK(monitor_json_value<int>(content, "max_iterations") == 100);
  CHECK(monitor_json_value<int>(content, "min_iterations") == 2);
  CHECK(monitor_json_value<double>(content, "lower_bound")
        == doctest::Approx(950.0));
  CHECK(monitor_json_value<double>(content, "upper_bound")
        == doctest::Approx(1000.0));
  CHECK(monitor_json_value<std::string>(content, "status") == "running");
  CHECK(monitor_json_value<int>(content, "current_pass") == 1);
  CHECK(monitor_json_value<int>(content, "scenes_done") == 4);

  // The gtopt build that wrote the file
  const auto build = build_info();
  CHECK(monitor_json_value<std::string>(content, "gtopt_version")
        == build.version);
  CHECK(monitor_json_value<std::string>(content, "gtopt_revision")
        == build.git_revision);

  // Verify history array is present with iteration entries
  CHECK(monitor_json_value<int>(content, "history[0].iteration") == 1);
  CHECK(monitor_json_value<int>(content, "history[1].iteration") == 2);
  // Per-iteration dropped-aperture count (issue #551).
  CHECK(monitor_json_value<int>(content, "history[0].apertures_dropped") == 0);
  CHECK(monitor_json_value<int>(content, "history[1].apertures_dropped") == 3);
  CHECK(monitor_json_value<double>(content, "history[1].scene_upper_bounds[0]")
        == doctest::Approx(1050.0));
  CHECK(monitor_json_value<int>(content, "aperture_summary.solves") == 72);
  CHECK(monitor_json_value<int>(content, "aperture_summary.infeasible") == 5);
  CHECK(monitor_json_value<int>(content, "aperture_summary.failed") == 1);
  CHECK(monitor_json_value<int>(content,
                                "aperture_summary.dropped_last_iteration")
        == 2);
  CHECK(
      monitor_json_value<int>(content, "aperture_summary.fcuts_last_iteration")
      == 3);
  CHECK(monitor_json_value<int>(content, "aperture_summary.fcuts") == 4);
  CHECK(monitor_json_value<int>(content, "aperture_summary.fcut_fallbacks")
        == 1);
  CHECK(monitor_json_value<int>(content, "aperture_summary.fcut_switched")
        == 2);

  // Verify realtime monitoring block is present
  CHECK(content.find("\"realtime\"") != std::string::npos);

  // Clean up
  gtopt::test::remove_test_path(tmp_file);
}

TEST_CASE("write_solver_status handles empty results")  // NOLINT
{
  using namespace gtopt;

  const auto tmp_file = (std::filesystem::temp_directory_path()
                         / "gtopt_test_sddp_status_empty.json")
                            .string();

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {0},
      .converged = false,
      .max_iterations = 50,
  };

  const std::vector<SDDPIterationResult> results;
  SolverMonitor monitor;

  write_solver_status(tmp_file, results, 0.0, snap, monitor);
  CHECK(std::filesystem::exists(tmp_file));

  const std::ifstream ifs(tmp_file);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const auto content = oss.str();

  // With iteration=0, status should be "initializing"
  CHECK(monitor_json_value<std::string>(content, "status") == "initializing");
  CHECK(content.find("\"history\": [") != std::string::npos);

  gtopt::test::remove_test_path(tmp_file);
}

TEST_CASE(
    "write_solver_status shows converged status when "
    "converged")  // NOLINT
{
  using namespace gtopt;

  const auto tmp_file = (std::filesystem::temp_directory_path()
                         / "gtopt_test_sddp_status_converged.json")
                            .string();

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {10},
      .gap = 1e-5,
      .lower_bound = 999.99,
      .upper_bound = 1000.0,
      .converged = true,
      .max_iterations = 100,
      .min_iterations = 2,
  };

  const std::vector<SDDPIterationResult> results;
  SolverMonitor monitor;

  write_solver_status(tmp_file, results, 5.0, snap, monitor);

  const std::ifstream ifs(tmp_file);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const auto content = oss.str();

  CHECK(content.find("\"status\": \"converged\"") != std::string::npos);
  CHECK(content.find("\"converged\": true") != std::string::npos);

  gtopt::test::remove_test_path(tmp_file);
}

// ─── Split iteration/realtime status tests ─────────────────────────────────

TEST_CASE(
    "build_iteration_status leaves the realtime/pool members "
    "to the monitor")  // NOLINT
{
  using namespace gtopt;

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {2},
      .gap = 0.1,
      .lower_bound = 900.0,
      .upper_bound = 1000.0,
      .max_iterations = 50,
  };
  const std::vector<SDDPIterationResult> results;

  const auto doc = build_iteration_status(results, 1.0, snap);

  // Iteration scalars present.
  CHECK(doc.version == 1);
  CHECK(doc.iteration.value_or(-1) == 2);
  CHECK(doc.history.has_value());

  // Realtime + pool block NOT yet present (monitor-owned).
  CHECK_FALSE(doc.realtime.has_value());
  CHECK_FALSE(doc.pool_process_rss_mb.has_value());

  // Serialised: one complete JSON object, without the monitor members.
  const auto json = solver_status_to_json(doc);
  CHECK(monitor_json_value<int>(json, "iteration") == 2);
  CHECK_FALSE(json.contains("\"realtime\""));
  CHECK_FALSE(json.contains("\"pool_process_rss_mb\""));
}

TEST_CASE(
    "fill_realtime completes the document with "
    "pool/realtime keys")  // NOLINT
{
  using namespace gtopt;

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {1},
      .max_iterations = 10,
  };
  const std::vector<SDDPIterationResult> results;

  auto doc = build_iteration_status(results, 0.5, snap);

  SolverMonitor monitor;  // no thread started; empty ring
  monitor.fill_realtime(doc);

  // Full schema restored: pool_* scalars + realtime block.
  CHECK(doc.pool_memory_percent.has_value());
  CHECK(doc.pool_process_rss_mb.has_value());
  CHECK(doc.pool_available_memory_mb.has_value());
  CHECK(doc.realtime.has_value());

  const auto json = solver_status_to_json(doc);
  CHECK(json.contains("\"pool_memory_percent\""));
  CHECK(json.contains("\"pool_process_rss_mb\""));
  CHECK(json.contains("\"pool_available_memory_mb\""));
  CHECK(json.contains("\"realtime\""));
  CHECK(json.contains("\"cpu_loads\""));
  CHECK(json.contains("\"active_workers\""));
  CHECK(monitor_json_value<int>(json, "iteration") == 1);
}

TEST_CASE("solver_status_to_json writes non-finite bounds as absent")  // NOLINT
{
  using namespace gtopt;

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {1},
      .gap = std::numeric_limits<double>::quiet_NaN(),
      .lower_bound = -std::numeric_limits<double>::infinity(),
      .upper_bound = std::numeric_limits<double>::infinity(),
      .max_iterations = 10,
  };
  const auto doc = build_iteration_status({}, 0.5, snap);
  CHECK_FALSE(doc.gap.has_value());
  CHECK_FALSE(doc.lower_bound.has_value());
  CHECK_FALSE(doc.upper_bound.has_value());
  // Still a valid document (daw_json_link refuses inf / nan).
  const auto json = solver_status_to_json(doc);
  REQUIRE_FALSE(json.empty());
  CHECK_FALSE(json.contains("\"gap\""));
  // No non-finite VALUE (a bare "inf" also matches plugin paths such as
  // a build dir under ".../wt-infra-.../plugins").
  for (const auto* token : {": inf", ": -inf", ": nan", ": NaN", ": Infinity"})
  {
    CHECK_FALSE(json.contains(token));
  }
  CHECK(monitor_json_value<int>(json, "iteration") == 1);
}

TEST_CASE(  // NOLINT
    "solver_status_to_json: non-finite history arrays and boundary")
{
  using namespace gtopt;
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  constexpr double inf = std::numeric_limits<double>::infinity();

  SDDPIterationResult r {};
  r.iteration_index = IterationIndex {3};
  r.lower_bound = nan;
  r.upper_bound = 10.0;
  r.forward_pass_s = nan;  // non-optional timing: written as 0
  r.scene_upper_bounds = {1.5, nan, inf};
  r.scene_lower_bounds = {-inf, 2.5};
  r.boundary.active = true;
  r.boundary.terminal_future_cost = nan;
  r.boundary.alpha_offset = 4.0;
  r.boundary.corrected_gap = -inf;
  r.boundary.terminal_in_ub = true;

  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {3},
      .max_iterations = 10,
  };
  const auto doc = build_iteration_status({r}, 1.0, snap);
  const auto json = solver_status_to_json(doc);
  // Serialised (daw refuses NaN / inf, so a raw one would give "").
  REQUIRE_FALSE(json.empty());

  // Per-scene arrays keep every position: a non-finite bound is null.
  using OptD = std::optional<double>;
  CHECK(monitor_json_value<OptD>(json, "history[0].scene_upper_bounds[0]")
            .value_or(0.0)
        == doctest::Approx(1.5));
  CHECK_FALSE(
      monitor_json_value<OptD>(json, "history[0].scene_upper_bounds[1]"));
  CHECK_FALSE(
      monitor_json_value<OptD>(json, "history[0].scene_upper_bounds[2]"));
  CHECK_FALSE(
      monitor_json_value<OptD>(json, "history[0].scene_lower_bounds[0]"));
  CHECK(monitor_json_value<OptD>(json, "history[0].scene_lower_bounds[1]")
            .value_or(0.0)
        == doctest::Approx(2.5));
  const auto history = doc.history.value_or(std::vector<StatusHistoryEntry> {});
  REQUIRE(history.size() == 1);
  CHECK(history.front().scene_upper_bounds.size() == 3);

  // Scalars: a non-finite optional is left out, a non-finite timing is 0.
  CHECK_FALSE(monitor_json_value<OptD>(json, "history[0].lower_bound"));
  CHECK(monitor_json_value<double>(json, "history[0].upper_bound")
        == doctest::Approx(10.0));
  CHECK(monitor_json_value<double>(json, "history[0].forward_pass_s")
        == doctest::Approx(0.0));

  // The boundary block: non-finite members left out, the rest written.
  const auto bd = history.front().boundary.value_or(StatusBoundary {
      .terminal_future_cost = 1.0,
      .corrected_gap = 1.0,
  });
  CHECK(history.front().boundary.has_value());
  CHECK_FALSE(bd.terminal_future_cost.has_value());
  CHECK_FALSE(bd.corrected_gap.has_value());
  CHECK_FALSE(monitor_json_value<OptD>(
      json, "history[0].boundary.terminal_future_cost"));
  CHECK_FALSE(
      monitor_json_value<OptD>(json, "history[0].boundary.corrected_gap"));
  CHECK(monitor_json_value<double>(json, "history[0].boundary.alpha_offset")
        == doctest::Approx(4.0));
  CHECK(monitor_json_value<bool>(json, "history[0].boundary.terminal_in_ub"));
}

TEST_CASE(  // NOLINT
    "solver_status_to_json: a NaN in a non-optional member is a logged skip")
{
  using namespace gtopt;
  gtopt::test::LogCapture logs;

  // A successful serialisation first: the warning is per run of failures.
  const SolverStatusDocument good {.status = "running"};
  REQUIRE_FALSE(solver_status_to_json(good).empty());

  // Built directly, bypassing status_rounded / status_number: daw refuses
  // NaN, so the document is skipped (never invalid JSON) and a warning
  // says so.
  SolverStatusDocument bad {
      .elapsed_s = std::numeric_limits<double>::quiet_NaN(),
      .status = "running",
  };
  CHECK(solver_status_to_json(bad).empty());
  CHECK(logs.contains("cannot be serialised"));

  // Repeated failures do not repeat the warning ...
  logs.clear();
  CHECK(solver_status_to_json(bad).empty());
  bad.lp_task_stats = StatusLpTaskStats {
      .dispatched = 1,
      .avg_cpu_pct = std::numeric_limits<double>::infinity(),
  };
  CHECK(solver_status_to_json(bad).empty());
  CHECK_FALSE(logs.contains("cannot be serialised"));

  // ... until a success re-arms it.
  REQUIRE_FALSE(solver_status_to_json(good).empty());
  CHECK(solver_status_to_json(bad).empty());
  CHECK(logs.contains("cannot be serialised"));

  // The writer skips an empty document: the previous file stays.
  const auto tmp_file =
      (std::filesystem::temp_directory_path()
       / std::format("gtopt_test_status_nan_{}.json", ::getpid()))
          .string();
  SolverMonitor::write_status(solver_status_to_json(good), tmp_file);
  SolverMonitor::write_status(solver_status_to_json(bad), tmp_file);
  const std::ifstream ifs(tmp_file);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  CHECK(monitor_json_value<std::string>(oss.str(), "status") == "running");
  gtopt::test::remove_test_path(tmp_file);
}

TEST_CASE("StatusLpTaskStats::dispatched is written unsigned")  // NOLINT
{
  using namespace gtopt;
  const SolverStatusDocument doc {
      .status = "running",
      .lp_task_stats =
          StatusLpTaskStats {
              .dispatched = std::uint64_t {1} << 40U,
          },
  };
  const auto json = solver_status_to_json(doc);
  CHECK(monitor_json_value<std::uint64_t>(json, "lp_task_stats.dispatched")
        == (std::uint64_t {1} << 40U));
}

TEST_CASE("solver_status_to_json escapes strings")  // NOLINT
{
  using namespace gtopt;

  SolverStatusDocument doc {
      .status = "running",
      .solver = std::string {"odd \"name\"\\path\n"},
  };
  const auto json = solver_status_to_json(doc);
  CHECK(monitor_json_value<std::string>(json, "solver")
        == "odd \"name\"\\path\n");
}

TEST_CASE(
    "update_status drives a periodic refresh write off "
    "the cached iteration document")  // NOLINT
{
  using namespace gtopt;

  const auto tmp_file = (std::filesystem::temp_directory_path()
                         / "gtopt_test_sddp_status_periodic.json")
                            .string();
  gtopt::test::remove_test_path(tmp_file);
  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {7},
      .max_iterations = 20,
  };
  const std::vector<SDDPIterationResult> results;
  const auto iter = build_iteration_status(results, 3.0, snap);

  SolverMonitor monitor;
  monitor.update_status(iter, tmp_file);

  // Simulate one monitor tick: it should write the cached iteration data
  // plus a fresh realtime/pool block, producing a complete document.
  auto doc = iter;
  monitor.fill_realtime(doc);
  SolverMonitor::write_status(solver_status_to_json(doc), tmp_file);

  REQUIRE(std::filesystem::exists(tmp_file));
  const std::ifstream ifs(tmp_file);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const auto content = oss.str();
  CHECK(monitor_json_value<int>(content, "iteration") == 7);
  CHECK(content.find("\"realtime\"") != std::string::npos);
  CHECK(content.find("\"pool_process_rss_mb\"") != std::string::npos);

  gtopt::test::remove_test_path(tmp_file);
}

namespace
{
/// Minimal pool stand-in: SolverMonitor::start() only needs
/// get_statistics() with these five fields.
struct FakeMonitorPool
{
  struct Statistics
  {
    double current_cpu_load {12.5};
    int active_threads {3};
    double current_memory_percent {40.0};
    double process_rss_mb {100.0};
    double available_memory_mb {1000.0};
  };

  mutable std::atomic<int> calls {0};

  [[nodiscard]] Statistics get_statistics() const noexcept
  {
    calls.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
};
}  // namespace

TEST_CASE(
    "SolverMonitor destructor joins the sampler before tearing down "
    "history")  // NOLINT
{
  using namespace gtopt;
  using namespace std::chrono_literals;

  // Regression for a ThreadSanitizer report: m_thread_ is declared before
  // m_history_ / the status strings, so the implicit destructor destroyed
  // them while the sampler thread could still be appending.  Under TSan
  // this loop reproduces the race on every run; in a plain build it checks
  // that the sampler is stopped once the monitor is gone.
  for (int round = 0; round < 20; ++round) {
    FakeMonitorPool pool;
    int calls_at_destruction = 0;
    {
      SolverMonitor monitor(SolverMonitor::Interval {0});
      monitor.start(pool, std::chrono::steady_clock::now(), "TestMonitor");
      while (pool.calls.load() < 3) {
        std::this_thread::sleep_for(100us);
      }
      CHECK_FALSE(monitor.history().empty());
      if (round % 2 == 0) {
        monitor.stop();  // non-blocking: destructor must still join
      }
    }
    calls_at_destruction = pool.calls.load();
    std::this_thread::sleep_for(1ms);
    CHECK(pool.calls.load() == calls_at_destruction);
  }
}

TEST_CASE(
    "SolverMonitor stop wakes the sampler without waiting out the "
    "interval")  // NOLINT
{
  using namespace gtopt;
  using namespace std::chrono_literals;

  // The sampler used to sleep a full interval (default 500 ms) between
  // ticks, so destroying a monitor blocked up to one interval: every
  // in-process solve paid it.  With a 30 s interval, stop + join must
  // return long before the interval ends.
  for (int round = 0; round < 3; ++round) {
    FakeMonitorPool pool;
    const auto t0 = std::chrono::steady_clock::now();
    {
      SolverMonitor monitor(SolverMonitor::Interval {30'000});
      monitor.start(pool, std::chrono::steady_clock::now(), "TestMonitor");
      while (pool.calls.load() < 1) {
        std::this_thread::sleep_for(100us);
      }
      if (round == 1) {
        monitor.stop();
      }
    }
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    CHECK(pool.calls.load() == 1);
    CHECK(elapsed < 10s);
  }
}

TEST_CASE(  // NOLINT
    "write_solver_status final_status is terminal: label written and "
    "never overwritten by the periodic refresh")
{
  using namespace gtopt;
  using namespace std::chrono_literals;

  const auto tmp_file =
      (std::filesystem::temp_directory_path()
       / std::format("gtopt_test_sddp_status_final_{}.json", ::getpid()))
          .string();

  FakeMonitorPool pool;
  SolverMonitor monitor(SolverMonitor::Interval {0});
  monitor.start(pool, std::chrono::steady_clock::now(), "TestMonitor");

  const std::vector<SDDPIterationResult> results;
  const SolverStatusSnapshot live {
      .iteration_index = IterationIndex {3},
      .converged = false,
      .max_iterations = 3,
  };
  write_solver_status(tmp_file, results, 1.0, live, monitor);

  const auto read_file = [&tmp_file]
  {
    const std::ifstream ifs(tmp_file);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
  };
  CHECK(read_file().find("\"status\": \"running\"") != std::string::npos);

  const SolverStatusSnapshot final_snap {
      .iteration_index = IterationIndex {3},
      .converged = false,
      .max_iterations = 3,
      .final_status = "max_iterations",
  };
  write_solver_status(tmp_file, results, 2.0, final_snap, monitor);

  // Let the sampler run several more ticks: the terminal document must
  // survive them (it used to be replaced by the cached "running" one).
  const int calls_after_final = pool.calls.load();
  while (pool.calls.load() < calls_after_final + 5) {
    std::this_thread::sleep_for(100us);
  }
  monitor.stop();

  const auto content = read_file();
  CHECK(content.find("\"status\": \"max_iterations\"") != std::string::npos);
  CHECK(content.find("\"status\": \"running\"") == std::string::npos);
  CHECK(content.find("\"converged\": false") != std::string::npos);

  gtopt::test::remove_test_path(tmp_file);
}

TEST_CASE(  // NOLINT
    "write_solver_status iteration writes never leave an empty or partial "
    "status file under a continuous periodic refresh ")
{
  using namespace gtopt;

  const auto tmp_file =
      (std::filesystem::temp_directory_path()
       / std::format("gtopt_test_sddp_status_race_{}.json", ::getpid()))
          .string();

  // Interval 0: the sampler rewrites the status file continuously, so it
  // overlaps the iteration-boundary writes as much as possible.  Before
  // the fix both writers shared `<path>.tmp` without a common lock, and a
  // read right after write_solver_status() could see an empty file.
  FakeMonitorPool pool;
  SolverMonitor monitor(SolverMonitor::Interval {0});
  monitor.start(pool, std::chrono::steady_clock::now(), "TestMonitor");

  const auto read_file = [&tmp_file]
  {
    const std::ifstream ifs(tmp_file);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
  };

  const std::vector<SDDPIterationResult> results;
  constexpr int kWrites = 2000;
  int bad = 0;
  std::string first_bad;
  // From iteration 1: iteration 0 is labelled "initializing", not
  // "running" (build_iteration_status_json), so starting at 0 made this
  // check fail on every run regardless of any race.
  for (int i = 1; i <= kWrites; ++i) {
    const SolverStatusSnapshot live {
        .iteration_index = IterationIndex {i},
        .converged = false,
        .max_iterations = kWrites,
    };
    write_solver_status(tmp_file, results, 1.0, live, monitor);
    const auto content = read_file();
    const bool ok = content.contains(R"("status": "running")")
        && content.rfind('}') != std::string::npos;
    if (!ok && bad++ == 0) {
      first_bad = std::format(
          "i={} size={} head={}", i, content.size(), content.substr(0, 160));
    }
  }
  monitor.stop();

  CAPTURE(first_bad);
  CHECK(bad == 0);
  CHECK(pool.calls.load() > 0);

  gtopt::test::remove_test_path(tmp_file);
}

TEST_CASE(  // NOLINT
    "SolverMonitor: a failing status write only logs and the monitor keeps "
    "running")
{
  using namespace gtopt;
  using namespace std::chrono_literals;
  namespace fs = std::filesystem;

  // The status path lies below a regular file: every write fails.
  const auto dir = fs::temp_directory_path()
      / std::format("gtopt_test_monitor_fail_{}", ::getpid());
  fs::create_directories(dir);
  const auto blocker = dir / "not_a_dir";
  std::ofstream(blocker) << "x";
  const auto bad_path = (blocker / "status.json").string();

  // the static writer: no exception, nothing created
  CHECK_NOTHROW(SolverMonitor::write_status("{}", bad_path));
  CHECK_FALSE(fs::exists(bad_path));

  FakeMonitorPool pool;
  SolverMonitor monitor(SolverMonitor::Interval {5});
  monitor.start(pool, std::chrono::steady_clock::now(), "TestMonFail");
  const std::vector<SDDPIterationResult> results;
  for (int i = 0; i < 20; ++i) {
    const SolverStatusSnapshot live {
        .iteration_index = IterationIndex {i},
        .converged = false,
        .max_iterations = 20,
    };
    CHECK_NOTHROW(write_solver_status(bad_path, results, 1.0, live, monitor));
  }
  // the sampler keeps ticking (and failing to write) without stopping
  // Poll instead of one fixed sleep: on a loaded host the 5 ms sampler
  // can miss a 50 ms window.
  const auto before = pool.calls.load();
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (pool.calls.load() <= before
         && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(5ms);
  }
  CHECK(pool.calls.load() > before);
  monitor.stop();

  std::size_t tmp_left = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    if (e.path().extension() == ".tmp") {
      ++tmp_left;
    }
  }
  CHECK(tmp_left == 0);
  gtopt::test::remove_test_path(dir);
}
