// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_forward_aperture_paths.cpp
 * @brief     SDDP forward-pass failure branches (attempt / cycle caps,
 *            elastic LP dumps) and backward-aperture option paths
 *            (lp_debug dumps, non-positive aperture weights, timeouts).
 * @date      2026-12-01 (ported 2026-12-10)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Forward fixtures: `make_forced_infeasibility_planning` (phase 1 is
 * infeasible at the inherited trial state, so the forward pass must
 * backtrack) and `make_backtracking_no_recovery_planning` (the cascade
 * bottoms out at phase 0: the scene is declared infeasible).
 *
 * Aperture fixture: `make_4aperture_10phase_two_reservoir_planning`
 * with a soft efin (relatively complete recourse: every aperture LP
 * is feasible when solved to completion).
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

auto sfa_forward_options() -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.elastic_filter_mode = ElasticFilterMode::single_cut;
  opts.multi_cut_threshold = -1;
  opts.enable_api = false;
  return opts;
}

auto sfa_count_files(const fs::path& dir, std::string_view prefix) -> int
{
  if (!fs::exists(dir)) {
    return 0;
  }
  int n = 0;
  for (const auto& e : fs::directory_iterator(dir)) {
    if (e.path().filename().string().starts_with(prefix)) {
      ++n;
    }
  }
  return n;
}

auto sfa_aperture_options() -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 2;
  opts.convergence_tol = 1e-4;
  opts.enable_api = false;
  opts.apertures = std::nullopt;  // per-phase aperture lists
  opts.aperture_solve_mode = ApertureSolveMode::warm;
  return opts;
}

}  // namespace

// ─── Forward pass ──────────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "SDDP forward - forward_max_attempts=1 declares the scene infeasible")
{
  auto planning = make_forced_infeasibility_planning();
  PlanningLP plp(std::move(planning));

  auto opts = sfa_forward_options();
  opts.forward_max_attempts = 1;

  gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  [[maybe_unused]] auto results = sddp.solve();

  // Phase 0 is the only attempt the cap allows: phase 1 is never solved,
  // so no elastic repair runs and no feasibility cut is installed.
  CHECK(logs.contains("exceeded forward_max_attempts=1"));
  CHECK_FALSE(logs.contains("backtrack→p"));
  int n_feas = 0;
  for (const auto& c : sddp.stored_cuts()) {
    n_feas += c.type == CutType::Feasibility ? 1 : 0;
  }
  CHECK(n_feas == 0);
}

TEST_CASE(  // NOLINT
    "SDDP forward - PLP fact_max_cycles caps phase re-entries per pass")
{
  auto planning = make_forced_infeasibility_planning();
  PlanningLP plp(std::move(planning));

  auto opts = sfa_forward_options();
  opts.elastic_filter_mode = ElasticFilterMode::state_repair;
  opts.fact_max_cycles = 1;
  opts.forward_max_attempts = 100;

  gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  [[maybe_unused]] auto results = sddp.solve();

  // Re-entering phase 0 after the state-repair cut is its 2nd cycle.
  CHECK(logs.contains("exceeded fact_max_cycles=1"));
  // The attempt budget was NOT the binding cap.
  CHECK_FALSE(logs.contains("exceeded forward_max_attempts"));
}

TEST_CASE(  // NOLINT
    "SDDP forward - lp_debug dumps the pre-elastic LP of the infeasible phase")
{
  const auto dir = gtopt::test::unique_test_dir("sddp_fwd_preelastic");
  auto planning = make_forced_infeasibility_planning();
  PlanningLP plp(std::move(planning));

  auto opts = sfa_forward_options();
  opts.lp_debug = true;
  opts.log_directory = (dir / "logs").string();

  SDDPMethod sddp(plp, opts);
  [[maybe_unused]] auto results = sddp.solve();

  CHECK(sfa_count_files(dir / "logs", "preelastic_s") >= 1);

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "SDDP forward - an unwritable log_directory only warns on LP dumps")
{
  const auto dir = gtopt::test::unique_test_dir("sddp_fwd_badlogdir");
  const auto blocker = dir / "blocker";
  {
    std::ofstream out(blocker);
    out << "not a directory";
  }

  SUBCASE("pre-elastic dump")
  {
    auto planning = make_forced_infeasibility_planning();
    PlanningLP plp(std::move(planning));
    auto opts = sfa_forward_options();
    opts.lp_debug = true;
    opts.log_directory = (blocker / "logs").string();

    gtopt::test::LogCapture logs;
    SDDPMethod sddp(plp, opts);
    [[maybe_unused]] auto results = sddp.solve();
    CHECK(logs.contains("failed to save pre-elastic LP"));
  }

  SUBCASE("error-LP dump of an unrecoverable scene")
  {
    auto planning = make_backtracking_no_recovery_planning();
    PlanningLP plp(std::move(planning));
    auto opts = sfa_forward_options();
    opts.max_iterations = 1;
    opts.forward_max_attempts = 500;
    opts.lp_error = true;
    opts.log_directory = (blocker / "logs").string();

    gtopt::test::LogCapture logs;
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    CHECK(logs.contains("elastic filter produced no feasibility cut"));
    CHECK(logs.contains("failed to save error LP"));
    // A scene that cannot be repaired is reported, never a silent success.
    if (results.has_value()) {
      REQUIRE_FALSE(results->empty());
      CHECK_FALSE(results->back().converged);
    }
  }

  CHECK(fs::is_regular_file(blocker));
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// ─── Backward apertures ────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "SDDP apertures - lp_debug dumps one LP per aperture clone")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("sddp_ap_lpdebug");
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  auto opts = sfa_aperture_options();
  opts.max_iterations = 1;
  opts.lp_debug = true;
  opts.lp_debug_passes = "aperture";
  opts.lp_debug_phase_min = 2;
  opts.lp_debug_phase_max = 2;
  opts.log_directory = (dir / "logs").string();

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  // Only phase 2's aperture clones are inside the window; each scene
  // dumps one file per distinct aperture (4).
  const auto n = sfa_count_files(dir / "logs", "gtopt_aperture_s");
  CHECK(n >= 4);
  for (const auto& e : fs::directory_iterator(dir / "logs")) {
    const auto name = e.path().filename().string();
    if (name.starts_with("gtopt_aperture_s")) {
      CHECK(name.find("_p2_") != std::string::npos);
    }
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "SDDP apertures - non-positive probability_factor falls back to 1.0")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available");
    return;
  }
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = solver;
  REQUIRE(planning.simulation.aperture_array.size() == 4);
  planning.simulation.aperture_array[1].probability_factor = 0.0;
  PlanningLP plp(std::move(planning));

  gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, sfa_aperture_options());
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(logs.contains("non-positive probability_factor"));
  // The fallback weight keeps the expected cut finite: bounds stay finite
  // and ordered.
  const auto& last = results->back();
  CHECK(std::isfinite(last.lower_bound));
  CHECK(std::isfinite(last.upper_bound));
  CHECK(last.lower_bound
        <= last.upper_bound + (1e-6 * std::max(1.0, last.upper_bound)));
}

TEST_CASE(  // NOLINT
    "SDDP apertures - a vanishing aperture_timeout drops timed-out solves")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available");
    return;
  }
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  auto opts = sfa_aperture_options();
  opts.max_iterations = 1;
  opts.aperture_timeout = 1e-9;
  opts.aperture_infeasibility = ApertureInfeasibilityMode::drop;

  gtopt::test::LogCapture logs;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  const auto sum = sddp.aperture_drop_tracker().summary();
  CHECK(sum.solves > 0);
  if (logs.contains("timed out")) {
    // Every timed-out aperture is dropped and counted as a solver
    // failure, never as a proven infeasibility.
    CHECK(sum.failed > 0);
    // The drops are on the training rows; the simulation-pass row
    // (back()) never carries them.
    CHECK(std::ranges::any_of(
        *results, [](const auto& r) { return r.apertures_dropped > 0; }));
    CHECK_FALSE(results->back().converged);
  } else {
    // The backend finished each LP before checking its clock: nothing
    // may then be reported as dropped.
    CHECK(sum.failed == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP apertures - only-infeasible aperture set falls back to bcuts")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available");
    return;
  }
  // Hard efin: the dry aperture (uid 3) is infeasible in late phases.
  // Restricting the backward pass to that aperture alone leaves no
  // feasible aperture there, so the expected cut is empty and the
  // single-cut Benders fallback (bcut) is installed instead.
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/false);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  auto opts = sfa_aperture_options();
  opts.max_iterations = 2;
  opts.apertures = std::vector<Uid> {Uid {3}};
  opts.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  opts.backward_resolve_target = true;

  std::vector<std::pair<SceneIndex, PhaseIndex>> visited;
  std::mutex visited_mutex;

  SDDPMethod sddp(plp, opts);
  sddp.set_backward_phase_observer(
      [&](SceneIndex s, PhaseIndex p)
      {
        const std::scoped_lock lock(visited_mutex);
        visited.emplace_back(s, p);
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // Some aperture was dropped, yet every backward step still produced
  // an optimality cut: the cut store holds at least one optimality cut
  // per scene per (non-first) phase of the first iteration.
  CHECK(sddp.aperture_drop_tracker().total_drops() > 0);
  int n_opt = 0;
  for (const auto& c : sddp.stored_cuts()) {
    n_opt += c.type == CutType::Optimality ? 1 : 0;
  }
  CHECK(n_opt >= 9);
  for (const auto& r : *results) {
    CHECK(std::isfinite(r.lower_bound));
  }

  // The observer saw only backward phases (never phase 0) of both scenes.
  REQUIRE_FALSE(visited.empty());
  for (const auto& [s, p] : visited) {
    CHECK(p > PhaseIndex {0});
    CHECK(s < SceneIndex {2});
  }
}

TEST_CASE(  // NOLINT
    "SDDP apertures - feasibility cuts under low_memory compress release cells")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available");
    return;
  }
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/false);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  auto opts = sfa_aperture_options();
  opts.max_iterations = 4;
  opts.aperture_infeasibility = ApertureInfeasibilityMode::feasibility_cut;
  opts.aperture_fcut_after_drops = 0;  // cut from the first drop
  opts.low_memory_mode = LowMemoryMode::compress;

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // The dry aperture is proven infeasible and cut, not dropped.
  const auto sum = sddp.aperture_drop_tracker().summary();
  CHECK(sum.fcuts > 0);
  int n_feas = 0;
  for (const auto& c : sddp.stored_cuts()) {
    n_feas += c.type == CutType::Feasibility ? 1 : 0;
  }
  CHECK(n_feas > 0);
  // Released cells reload with the cut rows replayed: the lower bound
  // stays finite and positive across iterations.
  for (const auto& r : *results) {
    CHECK(std::isfinite(r.lower_bound));
    CHECK(r.lower_bound > 0.0);
  }
}
