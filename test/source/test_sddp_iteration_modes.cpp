// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_iteration_modes.cpp
 * @brief     SDDPMethod::solve / solve_async option paths: combined-cut
 *            persistence modes (keep / append / replace / unwritable),
 *            the async monitoring-API status file and the statistical
 *            CI convergence test.
 * @date      2026-12-01 (ported 2026-12-10)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every case runs the small 2-scene × 3-phase hydro fixture so the
 * synchronous (`max_async_spread = 0`) and asynchronous
 * (`max_async_spread > 0`) drivers can be exercised with the same LP.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

auto sim_slurp(const fs::path& p) -> std::string
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

auto sim_count_append_siblings(const fs::path& dir) -> int
{
  int n = 0;
  for (const auto& e : fs::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name.contains(".append-") && name.ends_with(".parquet")) {
      ++n;
    }
  }
  return n;
}

auto sim_base_options(int spread) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = spread;
  opts.enable_api = false;
  opts.save_per_iteration = false;
  return opts;
}

/// Run one SDDP solve on a fresh 2-scene fixture and return the number of
/// stored cuts (the solve must succeed).
auto sim_run_once(const SDDPOptions& opts) -> std::ptrdiff_t
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));
  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return sddp.num_stored_cuts();
}

/// Number of cuts a fresh fixture loads back from `file` (+ siblings).
auto sim_load_count(const fs::path& file) -> int
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));
  const LabelMaker lm {LpNamesLevel::all};
  auto loaded = load_cuts_parquet(planning_lp, file.string(), 1.0, lm);
  REQUIRE(loaded.has_value());
  return loaded->count;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP combined-cut persistence modes - sync and async drivers")
{
  for (const int spread : {0, 2}) {
    CAPTURE(spread);
    const auto dir = gtopt::test::unique_test_dir("sddp_iter_modes");
    const auto cuts_file = dir / "sddp_cuts.parquet";

    SUBCASE("none overwrites the combined file with every stored cut")
    {
      auto opts = sim_base_options(spread);
      opts.cuts_output_file = cuts_file.string();
      opts.cut_recovery_mode = HotStartMode::none;
      const auto n = sim_run_once(opts);
      REQUIRE(n > 0);
      REQUIRE(fs::exists(cuts_file));
      CHECK(sim_count_append_siblings(dir) == 0);
      const auto loaded = sim_load_count(cuts_file);
      CHECK(loaded >= 1);
      CHECK(loaded <= n);
    }

    SUBCASE("keep leaves a pre-existing combined file byte-identical")
    {
      {
        std::ofstream out(cuts_file, std::ios::binary);
        out << "operator-owned cut file";
      }
      auto opts = sim_base_options(spread);
      opts.cuts_output_file = cuts_file.string();
      opts.cut_recovery_mode = HotStartMode::keep;
      CHECK(sim_run_once(opts) > 0);
      CHECK(sim_slurp(cuts_file) == "operator-owned cut file");
      CHECK(sim_count_append_siblings(dir) == 0);
    }

    SUBCASE("append writes a sibling file the loader merges")
    {
      auto first = sim_base_options(spread);
      first.cuts_output_file = cuts_file.string();
      first.cut_recovery_mode = HotStartMode::replace;
      REQUIRE(sim_run_once(first) > 0);
      REQUIRE(fs::exists(cuts_file));
      const auto base_bytes = sim_slurp(cuts_file);
      const auto base_loaded = sim_load_count(cuts_file);
      REQUIRE(base_loaded >= 1);

      auto second = sim_base_options(spread);
      second.cuts_output_file = cuts_file.string();
      second.cut_recovery_mode = HotStartMode::append;
      REQUIRE(sim_run_once(second) > 0);

      // The base file is untouched; the new cuts live in a sibling.
      CHECK(sim_slurp(cuts_file) == base_bytes);
      CHECK(sim_count_append_siblings(dir) == 1);
      CHECK(sim_load_count(cuts_file) > base_loaded);
    }

    SUBCASE("an unwritable combined path is a warning, not a failure")
    {
      // A regular file where a directory is expected: the writer cannot
      // create `<blocker>/sub/sddp_cuts.parquet`.
      const auto blocker = dir / "blocker";
      {
        std::ofstream out(blocker);
        out << "x";
      }
      auto opts = sim_base_options(spread);
      opts.cuts_output_file = (blocker / "sub" / "sddp_cuts.parquet").string();
      opts.cut_recovery_mode = HotStartMode::replace;
      CHECK(sim_run_once(opts) > 0);
      CHECK(fs::is_regular_file(blocker));
      CHECK_FALSE(fs::exists(blocker / "sub"));
    }

    std::error_code ec;
    fs::remove_all(dir, ec);
  }
}

TEST_CASE(
    "SDDP async - monitoring API writes the async status block")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sddp_async_api");
  const auto status_file = dir / "solver_status.json";

  auto opts = sim_base_options(2);
  opts.max_iterations = 4;
  opts.enable_api = true;
  opts.api_status_file = status_file.string();
  opts.api_update_interval = std::chrono::milliseconds {20};

  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));
  SDDPMethod sddp(planning_lp, opts);

  // The per-iteration async snapshot is written just before the iteration
  // callback fires; the terminal status written at the end of the solve
  // replaces it, so read it from inside the callback.
  std::vector<std::string> snapshots;
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& /*r*/)
      {
        snapshots.push_back(sim_slurp(status_file));
        return false;
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  REQUIRE_FALSE(snapshots.empty());
  for (const auto& json : snapshots) {
    CHECK(json.find("\"method\": \"sddp\"") != std::string::npos);
    CHECK(json.find("\"async\": {") != std::string::npos);
    CHECK(json.find("\"max_async_spread\": 2") != std::string::npos);
    CHECK(json.find("\"scene_iterations\": [") != std::string::npos);
    CHECK(json.find("\"scene_states\": [") != std::string::npos);
  }
  // The terminal document is still a valid status file with the history.
  REQUIRE(fs::exists(status_file));
  CHECK(sim_slurp(status_file).find("\"history\": [") != std::string::npos);

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "SDDP statistical convergence - CI test fires on a 2-scene fixture")
{
  // Heterogeneous scene probabilities give a non-trivial weighted σ̂.
  auto planning = make_2scene_3phase_hydro_planning(0.7, 0.3);
  PlanningLP planning_lp(std::move(planning));

  auto opts = sim_base_options(0);
  opts.max_iterations = 30;
  opts.convergence_mode = ConvergenceMode::statistical;
  opts.convergence_confidence = 0.95;
  // A negative tolerance makes the primary gap test unreachable.
  opts.convergence_tol = -1.0;

  // The training iteration that stopped the run (the result list ends
  // with the simulation-pass entry, which carries no stop flags).
  const auto stopping = [](const std::vector<SDDPIterationResult>& rs)
  {
    return std::ranges::find_if(
        rs, [](const SDDPIterationResult& r) { return r.converged; });
  };

  SUBCASE("pure CI: stationarity and the gap test disabled")
  {
    opts.stationary_tol = 0.0;
    SDDPMethod sddp(planning_lp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    const auto it = stopping(*results);
    REQUIRE(it != results->end());
    CHECK(it->statistical_converged);
    CHECK_FALSE(it->stationary_converged);
    REQUIRE(it->scene_upper_bounds.size() == 2);
    // The CI test only accepts a non-negative (up to FP noise) gap.
    CHECK(it->upper_bound - it->lower_bound
          >= -1e-6 * std::max(1.0, std::abs(it->upper_bound)));
    CHECK(std::ssize(*results) < opts.max_iterations);
  }

  SUBCASE("stationarity on: the CI fires before the stationary window")
  {
    // The default 4-iteration window is not yet complete when the CI
    // test accepts the gap, so the statistical stop decides.
    opts.stationary_tol = 0.5;
    SDDPMethod sddp(planning_lp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    const auto it = stopping(*results);
    REQUIRE(it != results->end());
    CHECK(it->statistical_converged);
    CHECK_FALSE(it->stationary_converged);
    CHECK(std::distance(std::as_const(*results).begin(), it) < 4);
  }
}

TEST_CASE(  // NOLINT
    "SDDP kappa_warning - save_lp / diagnose on a low threshold")
{
  const auto dir = gtopt::test::unique_test_dir("sddp_kappa_diag");

  for (const auto mode :
       {KappaWarningMode::save_lp, KappaWarningMode::diagnose})
  {
    CAPTURE(static_cast<int>(mode));
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.solver_options.kappa_mode = KappaMode::estimate;
    planning.simulation.kappa_warning = mode;
    // Every basis has κ ≥ 1, so a threshold below 1 always fires.
    planning.simulation.kappa_threshold = 0.5;
    PlanningLP planning_lp(std::move(planning));

    const auto log_dir = dir / std::format("m{}", static_cast<int>(mode));
    auto opts = sim_base_options(0);
    opts.max_iterations = 2;
    opts.cut_sharing = CutSharingMode::multicut;
    opts.log_directory = log_dir.string();

    gtopt::test::LogCapture logs;
    SDDPMethod sddp(planning_lp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());

    if (!logs.contains("high kappa")) {
      MESSAGE("backend reports no kappa — nothing to check");
      continue;
    }
    // save_lp and diagnose both persist the offending LP.
    int n_kappa_lp = 0;
    if (fs::exists(log_dir)) {
      for (const auto& e : fs::directory_iterator(log_dir)) {
        n_kappa_lp += e.path().filename().string().starts_with("kappa") ? 1 : 0;
      }
    }
    CHECK(n_kappa_lp >= 1);
    CHECK(logs.contains("Saved high-kappa LP"));
    if (mode == KappaWarningMode::diagnose) {
      // Phases with cut rows report them; phases without say so.
      CHECK((logs.contains("cut rows...")
             || logs.contains("no cut rows found for diagnosis")));
    } else {
      CHECK_FALSE(logs.contains("cut rows..."));
    }
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}
