// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_stall.cpp
 * @brief     A level whose only blocker is the same dropped apertures ends
 *            as "stalled", not converged
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt 1.5.0 review, finding S3: a cell whose apertures reach
 * `aperture_timeout` in every iteration never gets a cut, and its drops
 * refuse the stationary stop, so a daily run with flat bounds would have
 * gone on to `max_iterations` (93 more iterations of 27 min).  When the
 * stationary criterion is met in `stationary_window` consecutive
 * iterations and only dropped apertures refuse the stop, the training
 * ends as stalled.  The count is in iterations, never in wall time.
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace test_sddp_aperture_stall
{

namespace
{

constexpr int stall_window = 2;
constexpr int stall_max_iterations = 30;

/// Every aperture solve times out for the scope (reset on exit).
struct StallForcedTimeouts
{
  StallForcedTimeouts()
  {
    set_aperture_forced_timeouts_for_testing(std::numeric_limits<int>::max());
  }
  StallForcedTimeouts(const StallForcedTimeouts&) = delete;
  StallForcedTimeouts& operator=(const StallForcedTimeouts&) = delete;
  StallForcedTimeouts(StallForcedTimeouts&&) = delete;
  StallForcedTimeouts& operator=(StallForcedTimeouts&&) = delete;
  ~StallForcedTimeouts() { set_aperture_forced_timeouts_for_testing(0); }
};

/// Plain drops: no elastic retry, no value for a failed aperture.
auto stall_options(const std::filesystem::path& log_dir) -> SDDPOptions
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = stall_max_iterations;
  o.min_iterations = 1;
  o.stationary_window = stall_window;
  o.enable_api = false;
  o.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
  o.aperture_timeout = 30.0;
  o.aperture_timeout_retry = ApertureTimeoutRetry::none;
  o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  o.aperture_failure_dump = ApertureFailureDump::none;
  o.log_directory = log_dir.string();
  return o;
}

}  // namespace

TEST_CASE("stalled_on_aperture_drops counts consecutive iterations")  // NOLINT
{
  const auto it = [](bool blocked)
  {
    SDDPIterationResult r;
    r.stationary_drop_blocked = blocked;
    return r;
  };
  const std::vector<SDDPIterationResult> two {it(true), it(true)};
  const std::vector<SDDPIterationResult> broken {it(true), it(false)};

  CHECK(stalled_on_aperture_drops(it(true), two, 3));
  CHECK_FALSE(stalled_on_aperture_drops(it(true), two, 4));  // one short
  CHECK_FALSE(stalled_on_aperture_drops(it(true), broken, 3));
  CHECK_FALSE(stalled_on_aperture_drops(it(false), two, 3));
  CHECK(stalled_on_aperture_drops(it(true), {}, 1));
}

TEST_CASE("only dropped apertures make a stationary stop stall")  // NOLINT
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  const auto check = [&](int dropped, int fcuts)
  {
    ConvergenceCheck c;
    fill_convergence_gates(
        c, IterationIndex {5}, IterationIndex {0}, o, dropped, fcuts, 100);
    c.stationary_ok = true;
    return c;
  };
  CHECK(check(3, 0).stationary_drop_blocked());
  CHECK(check(3, 2).stationary_drop_blocked());
  CHECK_FALSE(check(0, 2).stationary_drop_blocked());  // converges

  // Feasibility cuts that block too can still change the next iteration.
  o.stationary_stop_with_fcuts = false;
  CHECK(check(3, 0).stationary_drop_blocked());
  CHECK_FALSE(check(3, 2).stationary_drop_blocked());
  CHECK_FALSE(check(0, 2).stationary_drop_blocked());

  // Not stationary: never.
  auto moving = check(3, 0);
  moving.stationary_ok = false;
  CHECK_FALSE(moving.stationary_drop_blocked());

  // Drops within the tolerance converge.
  o.aperture_drop_tolerance = 0.05;
  CHECK_FALSE(check(3, 0).stationary_drop_blocked());
}

TEST_CASE("aperture_cells_text and dropped_cells name the cells")  // NOLINT
{
  ApertureDropTracker tracker;
  const std::vector<Uid> both {Uid {1}, Uid {2}};
  const auto rec = [&](int s, int p, int iter)
  {
    std::ignore = tracker.record(
        make_uid<Scene>(s), make_uid<Phase>(p), IterationIndex {iter}, both);
  };
  rec(1, 2, 0);  // solved again in iteration 1: not listed there
  rec(2, 2, 0);
  rec(2, 2, 1);
  rec(1, 3, 1);
  const auto cells = tracker.dropped_cells(IterationIndex {1});
  CHECK(aperture_cells_text(cells) == "s1 p3, s2 p2");
  CHECK(aperture_cells_text(cells, 1) == "s1 p3 (+1 more)");
  CHECK(aperture_cells_text({}) == "-");
}

TEST_CASE(  // NOLINT
    "SDDP ends as stalled when every aperture times out in every iteration")
{
  // 2 scenes x 3 phases.  No backward solve finishes, so no cut is ever
  // built and every iteration repeats the cut-free forward pass: UB and LB
  // are constant, i.e. stationary, and the 4 cells (2 scenes x phases 2
  // and 3) drop their apertures every time.
  const StallForcedTimeouts forced;
  const auto dir = gtopt::test::unique_test_dir("sddp_stall");
  std::filesystem::create_directories(dir);
  auto opts = stall_options(dir);
  opts.enable_api = true;
  opts.api_status_file = (dir / "solver_status.json").string();

  const gtopt::test::LogCapture logs;
  PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE(results->size() >= 2);

  // Training iterations + the simulation pass, far below the cap.
  const auto training = results->size() - 1;
  CHECK(training < static_cast<std::size_t>(stall_max_iterations));
  const auto& last = (*results)[training - 1];
  CHECK(last.stalled);
  CHECK(last.apertures_dropped > 0);
  CHECK(std::ranges::count_if(*results, &SDDPIterationResult::stalled) == 1);
  // Exactly `stationary_window` blocked iterations, the last ones.
  CHECK(std::ranges::count_if(*results,
                              &SDDPIterationResult::stationary_drop_blocked)
        == stall_window);
  CHECK(std::ranges::none_of(*results, &SDDPIterationResult::converged));
  CHECK_FALSE(sddp.has_converged());

  // The warning names the cells and the time limit in force.
  CHECK(logs.contains("STALLED, not converged"));
  CHECK(logs.contains("s1 p2, s1 p3, s2 p2, s2 p3"));
  CHECK(logs.contains("aperture_timeout in force: 30 s"));

  // Time-outs are not reported as infeasibilities, and no text claims a
  // renormalised cut: every cut was skipped.
  CHECK_FALSE(logs.contains("persistent aperture infeasibility"));
  CHECK_FALSE(logs.contains("cuts renormalised"));
  CHECK(logs.contains("persistent aperture solve failure"));

  std::ifstream in(opts.api_status_file);
  const std::string status {std::istreambuf_iterator<char>(in),
                            std::istreambuf_iterator<char>()};
  CHECK(status.contains("\"stalled\""));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Cascade goes on after a stalled level")  // NOLINT
{
  const StallForcedTimeouts forced;
  const auto dir = gtopt::test::unique_test_dir("cascade_stall");
  std::filesystem::create_directories(dir);
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"first"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {stall_max_iterations},
              },
      },
      CascadeLevel {
          .name = OptName {"second"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {stall_max_iterations},
              },
      },
  };
  const gtopt::test::LogCapture logs;
  PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
  CascadePlanningMethod solver(stall_options(dir), std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(plp, lp_opts).has_value());

  const auto& levels = solver.level_stats();
  REQUIRE(levels.size() == 2);
  CHECK(levels[0].iterations < stall_max_iterations);
  CHECK_FALSE(levels[0].converged);
  CHECK(logs.contains(
      "Cascade [first]: stopped — stalled on dropped apertures after"));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

}  // namespace test_sddp_aperture_stall
