// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_stop_resume.cpp
 * @brief     A cascade level cut short by a stop request is resumed, not
 *            skipped, by `--hot-start` / `--recover`
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Production run 2026-12-06: a SIGTERM stopped cascade level L0 at
 * iteration 4 of 8; the level was marked `done` in
 * `cascade_progress.json` and logged "stopped — max_iterations=8
 * reached", so the hot start skipped to L1 and lost L0's remaining
 * iterations.  A resumed level also ran its full `max_iterations` again
 * on top of the iterations its checkpoint already held.
 *
 * Pinned here:
 *   - a stop request mid-level leaves the level `in_progress` with its
 *     iteration count, and the log names the real reason;
 *   - the hot start resumes that level and runs only the iterations
 *     left under its cap;
 *   - a level that reached its cap is `done`, even when the stop request
 *     arrives right after its last iteration;
 *   - a stop DURING the backward pass of an iteration that would have met
 *     the convergence criterion leaves the level `in_progress` (gtopt
 *     1.5.0: it was recorded as `done` and converged).
 */

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/signal_manager.hpp>
#include <spdlog/sinks/callback_sink.h>

#include "cascade_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace test_cascade_stop_resume
{

namespace
{

/// L0's iteration cap; `min_iterations` = the cap keeps L0 from
/// converging before it, so the stop point decides how far it gets.
constexpr int l0_cap = 5;

/// Reset the process-wide stop state on entry and on exit.
struct CascadeStopGuard
{
  CascadeStopGuard() { ProcessControl::instance().reset_for_testing(); }
  CascadeStopGuard(const CascadeStopGuard&) = delete;
  CascadeStopGuard& operator=(const CascadeStopGuard&) = delete;
  CascadeStopGuard(CascadeStopGuard&&) = delete;
  CascadeStopGuard& operator=(CascadeStopGuard&&) = delete;
  ~CascadeStopGuard() { ProcessControl::instance().reset_for_testing(); }
};

struct StopScratch
{
  std::filesystem::path dir;
  std::string cuts_file;
  std::filesystem::path progress_path;

  StopScratch()
      : dir(gtopt::test::unique_test_dir("cascade_stop_resume"))
  {
    std::filesystem::create_directories(dir);
    cuts_file = (dir / "sddp_cuts.parquet").string();
    progress_path = dir / "cascade_progress.json";
  }
  StopScratch(const StopScratch&) = delete;
  StopScratch& operator=(const StopScratch&) = delete;
  StopScratch(StopScratch&&) = delete;
  StopScratch& operator=(StopScratch&&) = delete;
  ~StopScratch()
  {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

auto make_stop_cascade() -> CascadeOptions
{
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"uninodal"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {l0_cap},
                  .min_iterations = OptInt {l0_cap},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {0.01},
              },
      },
      CascadeLevel {
          .name = OptName {"full_network"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {false},
                  .use_kirchhoff = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {2},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {0.01},
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };
  return cascade;
}

auto make_stop_base_opts(const std::string& cuts_file,
                         RecoveryMode recovery_mode) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 0.01;
  opts.apertures = std::vector<Uid> {};
  opts.cuts_output_file = cuts_file;
  opts.recovery_mode = recovery_mode;
  opts.save_per_iteration = true;
  return opts;
}

/// Run the two-level cascade; @p stop_after > 0 raises a SIGTERM-style
/// stop request (ProcessControl, the production signal path) after that
/// many L0 iterations of this run.
auto run_stop_cascade(const StopScratch& scratch,
                      RecoveryMode recovery_mode,
                      int stop_after) -> std::vector<CascadeLevelStats>
{
  auto planning = make_3phase_2bus_hydro_planning();
  PlanningLP plp(std::move(planning));
  CascadePlanningMethod solver(
      make_stop_base_opts(scratch.cuts_file, recovery_mode),
      make_stop_cascade());
  if (stop_after > 0) {
    solver.set_level_iteration_callback(
        [stop_after, seen = 0](std::size_t level_idx,
                               const SDDPIterationResult& /*result*/) mutable
        {
          if (level_idx == 0 && ++seen == stop_after) {
            ProcessControl::instance().request_stop(StopLevel::graceful,
                                                    "SIGTERM");
          }
          return false;
        });
  }
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(plp, lp_opts).has_value());
  return solver.level_stats();
}

auto load_progress(const StopScratch& scratch) -> CascadeProgress
{
  REQUIRE(std::filesystem::exists(scratch.progress_path));
  auto loaded = load_cascade_progress(scratch.progress_path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->levels.size() == 2);
  return *loaded;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Cascade stop request mid-level keeps the level in_progress and the "
    "hot start resumes it with the remaining iterations")
{
  const CascadeStopGuard guard;
  const StopScratch scratch;
  constexpr int stop_at = 2;

  // ── First run: SIGTERM after L0's 2nd of 5 iterations ──
  {
    gtopt::test::LogCapture logs(1U << 16U);
    const auto first = run_stop_cascade(scratch, RecoveryMode::none, stop_at);

    // L0 stopped at its safe point; L1 was never started.
    REQUIRE(first.size() == 1);
    CHECK(first[0].name == "uninodal");
    CHECK(first[0].iterations == stop_at);
    CHECK_FALSE(first[0].converged);

    const auto progress = load_progress(scratch);
    CHECK(progress.levels[0].status == CascadeLevelStatus::in_progress);
    CHECK(progress.levels[0].iters == stop_at);
    CHECK_FALSE(progress.levels[0].converged);
    CHECK(progress.levels[1].status != CascadeLevelStatus::done);

    // The real reason, not "max_iterations reached".
    CHECK(logs.contains(
        "Cascade [uninodal]: stopped — stop requested (SIGTERM) after 2 of "
        "5 iteration(s)"));
    CHECK_FALSE(logs.contains("Cascade [uninodal]: stopped — max_iterations"));
    CHECK(logs.contains("level left in_progress"));
  }

  // ── Hot start: L0 is resumed (not skipped) and runs only 3 more ──
  ProcessControl::instance().reset_for_testing();
  {
    gtopt::test::LogCapture logs(1U << 16U);
    const auto second = run_stop_cascade(scratch, RecoveryMode::full, 0);

    REQUIRE(second.size() == 2);
    CHECK(second[0].name == "uninodal");
    CHECK(second[0].iterations == l0_cap - stop_at);
    CHECK(second[1].name == "full_network");
    CHECK(logs.contains(
        "Cascade [uninodal]: resuming after 2 iteration(s) already in the "
        "checkpoint, 3 of max_iterations=5 left"));
    CHECK_FALSE(logs.contains("skipping (already complete in checkpoint"));

    const auto progress = load_progress(scratch);
    CHECK(progress.levels[0].status == CascadeLevelStatus::done);
    // Iterations over both runs, not just this one.
    CHECK(progress.levels[0].iters == l0_cap);
    CHECK(progress.levels[1].status == CascadeLevelStatus::done);
  }
}

TEST_CASE(  // NOLINT
    "Cascade programmatic stop of a level reports a stop, not max_iterations")
{
  const CascadeStopGuard guard;
  const StopScratch scratch;
  gtopt::test::LogCapture logs(1U << 16U);

  auto planning = make_3phase_2bus_hydro_planning();
  PlanningLP plp(std::move(planning));
  CascadePlanningMethod solver(
      make_stop_base_opts(scratch.cuts_file, RecoveryMode::none),
      make_stop_cascade());
  // `true` from the observer = a stop request for that level.
  solver.set_level_iteration_callback(
      [](std::size_t level_idx, const SDDPIterationResult& /*result*/)
      { return level_idx == 0; });
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(plp, lp_opts).has_value());

  REQUIRE(solver.level_stats().size() == 1);
  CHECK(solver.level_stats()[0].iterations == 1);
  const auto progress = load_progress(scratch);
  CHECK(progress.levels[0].status == CascadeLevelStatus::in_progress);
  CHECK(progress.levels[0].iters == 1);
  CHECK(
      logs.contains("Cascade [uninodal]: stopped — stop requested (stop file / "
                    "programmatic) after 1 of 5 iteration(s)"));
}

TEST_CASE(  // NOLINT
    "Cascade level that reaches max_iterations is done, even with a stop "
    "request after its last iteration")
{
  const CascadeStopGuard guard;

  SUBCASE("no stop: every level done, the reason is the cap")
  {
    const StopScratch scratch;
    gtopt::test::LogCapture logs(1U << 16U);
    const auto run = run_stop_cascade(scratch, RecoveryMode::none, 0);
    REQUIRE(run.size() == 2);
    CHECK(run[0].iterations == l0_cap);

    const auto progress = load_progress(scratch);
    CHECK(progress.levels[0].status == CascadeLevelStatus::done);
    CHECK(progress.levels[0].iters == l0_cap);
    CHECK(progress.levels[1].status == CascadeLevelStatus::done);
    CHECK_FALSE(logs.contains("stop requested"));
    // min_iterations = the cap: L0 either hit the cap or converged on its
    // last iteration — never a stop.
    CHECK((logs.contains("Cascade [uninodal]: stopped — max_iterations=5 "
                         "reached after 5 iteration(s)")
           || logs.contains("Cascade [uninodal]: stopped — converged")));
  }

  SUBCASE("stop after the last iteration: L0 done, L1 not started")
  {
    const StopScratch scratch;
    {
      const auto first = run_stop_cascade(scratch, RecoveryMode::none, l0_cap);
      REQUIRE(first.size() == 1);
      CHECK(first[0].iterations == l0_cap);

      const auto progress = load_progress(scratch);
      CHECK(progress.levels[0].status == CascadeLevelStatus::done);
      CHECK(progress.levels[0].iters == l0_cap);
      CHECK(progress.levels[1].status != CascadeLevelStatus::done);
    }

    // The hot start skips the finished L0 and solves only L1.
    ProcessControl::instance().reset_for_testing();
    const auto second = run_stop_cascade(scratch, RecoveryMode::full, 0);
    REQUIRE(second.size() == 1);
    CHECK(second[0].name == "full_network");
  }
}

TEST_CASE(  // NOLINT
    "Cascade stop during the backward pass of a converging iteration keeps "
    "the level in_progress")
{
  // L0 stops on a gap test every iteration meets, from its 2nd iteration
  // on.  The stop arrives when that iteration's backward pass starts, so
  // the pass visits no phase and the iteration must not be judged.
  const CascadeStopGuard guard;
  const StopScratch scratch;
  constexpr int stop_at = 2;

  const auto run = [&](RecoveryMode recovery_mode, bool stop)
  {
    gtopt::test::LogCapture logs(1U << 16U);
    if (stop) {
      auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
          [seen = 0](const spdlog::details::log_msg& msg) mutable
          {
            const std::string_view text {msg.payload.data(),
                                         msg.payload.size()};
            if (text.starts_with("SDDP Backward [")
                && text.contains("dispatching") && ++seen == stop_at)
            {
              ProcessControl::instance().request_stop(StopLevel::graceful,
                                                      "SIGTERM");
            }
          });
      // Removed with the capture's sinks at the end of the scope.
      spdlog::default_logger()->sinks().push_back(std::move(sink));
    }
    auto cascade = make_stop_cascade();
    auto& l0 = cascade.level_array.front().sddp_options;
    REQUIRE(l0.has_value());
    if (l0) {
      l0->min_iterations = OptInt {stop_at};
      l0->convergence_tol = OptReal {1e9};
    }
    auto opts = make_stop_base_opts(scratch.cuts_file, recovery_mode);
    opts.stationary_tol = 0.0;  // the gap test is the criterion
    PlanningLP plp(make_3phase_2bus_hydro_planning());
    CascadePlanningMethod solver(std::move(opts), std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(solver.solve(plp, lp_opts).has_value());
    return solver.level_stats();
  };

  const auto first = run(RecoveryMode::none, /*stop=*/true);
  REQUIRE(first.size() == 1);
  CHECK(first[0].iterations == stop_at);
  CHECK_FALSE(first[0].converged);
  {
    const auto progress = load_progress(scratch);
    CHECK(progress.levels[0].status == CascadeLevelStatus::in_progress);
    CHECK_FALSE(progress.levels[0].converged);
  }

  // The hot start resumes L0 instead of skipping it, and finishes it.
  ProcessControl::instance().reset_for_testing();
  const auto second = run(RecoveryMode::full, /*stop=*/false);
  REQUIRE(second.size() == 2);
  CHECK(second[0].name == "uninodal");
  CHECK(second[0].converged);
  const auto progress = load_progress(scratch);
  CHECK(progress.levels[0].status == CascadeLevelStatus::done);
}

}  // namespace test_cascade_stop_resume
