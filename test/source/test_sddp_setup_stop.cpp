// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_setup_stop.cpp
 * @brief     A stop request during the SDDP α / state-link setup
 * (`sddp_options.setup_honours_stop`)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Invariants:
 *
 *  - a stop (signal / ProcessControl, programmatic) seen during the setup
 *    cancels it: `solve()` / `ensure_initialized()` return
 *    `ErrorCode::Cancelled`, no cell is restored from its snapshot (no
 *    solver load), no cut exists;
 *  - a stop between the setup and the first iteration also ends the run
 *    with `Cancelled` (no simulation pass over the cut-free policy);
 *  - `setup_honours_stop = false`: the previous behaviour — the setup
 *    restores every cell, iteration 0 sees the stop, the run returns
 *    results;
 *  - a stop after a training iteration is unchanged: the cuts of that
 *    iteration are stored and saved, the run returns results;
 *  - both `low_memory_mode = off` and `compress`.
 */

#include <cstddef>
#include <filesystem>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/error.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/signal_manager.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// The 2-scene 10-phase two-reservoir SDDP fixture under @p mode.
[[nodiscard]] Planning make_setup_stop_planning(LowMemoryMode mode)
{
  auto planning = make_2scene_10phase_two_reservoir_planning();
  planning.options.method = MethodType::sddp;
  planning.options.sddp_options.low_memory_mode = mode;
  if (mode == LowMemoryMode::off) {
    // Keep `off` a genuine live-backend run (release_backends would turn
    // it into an uncompressed `compress`).
    planning.options.sddp_options.release_backends = false;
  }
  return planning;
}

[[nodiscard]] SDDPOptions make_setup_stop_options(const PlanningLP& plp)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 4;
  opts.enable_api = false;
  opts.low_memory_mode = plp.options().sddp_low_memory();
  return opts;
}

/// Solver loads (`load_flat`) over every forward cell: 0 means no cell was
/// restored from its snapshot (compress) after the build.
[[nodiscard]] std::size_t total_load_calls(PlanningLP& plp)
{
  std::size_t total = 0;
  const auto& sim = plp.simulation();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      total += plp.system(si, pi)
                   .linear_interface()
                   .solver_stats()
                   .load_problem_calls;
    }
  }
  return total;
}

/// Reset the process-wide stop state on entry and on exit.
struct StopStateGuard
{
  StopStateGuard() { ProcessControl::instance().reset_for_testing(); }
  StopStateGuard(const StopStateGuard&) = delete;
  StopStateGuard& operator=(const StopStateGuard&) = delete;
  StopStateGuard(StopStateGuard&&) = delete;
  StopStateGuard& operator=(StopStateGuard&&) = delete;
  ~StopStateGuard() { ProcessControl::instance().reset_for_testing(); }
};

}  // namespace

TEST_CASE("SDDP setup_honours_stop - option plumbing")  // NOLINT
{
  const SDDPOptions defaults;
  CHECK(defaults.setup_honours_stop);

  const PlanningOptionsLP unset {PlanningOptions {}};
  CHECK(unset.sddp_setup_honours_stop());

  PlanningOptions po;
  po.sddp_options.setup_honours_stop = false;
  const PlanningOptionsLP off {std::move(po)};
  CHECK_FALSE(off.sddp_setup_honours_stop());

  SddpOptions merged;
  SddpOptions other;
  other.setup_honours_stop = false;
  merged.merge(std::move(other));
  CHECK(merged.setup_honours_stop.has_value());
  CHECK_FALSE(merged.setup_honours_stop.value_or(true));
}

TEST_CASE(  // NOLINT
    "SDDP setup_honours_stop - a stop before the setup cancels it")
{
  const StopStateGuard guard;
  auto& pc = ProcessControl::instance();

  for (const auto mode : {LowMemoryMode::compress, LowMemoryMode::off}) {
    CAPTURE(mode);
    pc.reset_for_testing();
    PlanningLP plp(make_setup_stop_planning(mode));
    const auto loads_after_build = total_load_calls(plp);
    SDDPMethod sddp(plp, make_setup_stop_options(plp));

    pc.request_stop(StopLevel::graceful, "test");
    auto results = sddp.solve();
    REQUIRE_FALSE(results.has_value());
    CHECK(results.error().code == ErrorCode::Cancelled);
    // No cell was restored / loaded by the setup, nothing was solved.
    CHECK(total_load_calls(plp) == loads_after_build);
    CHECK(sddp.num_stored_cuts() == 0);
    if (mode == LowMemoryMode::compress) {
      CHECK(loads_after_build == 0);
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP setup_honours_stop - ensure_initialized reports the cancel")
{
  const StopStateGuard guard;
  PlanningLP plp(make_setup_stop_planning(LowMemoryMode::compress));
  SDDPMethod sddp(plp, make_setup_stop_options(plp));

  SUBCASE("a programmatic stop")
  {
    sddp.request_stop();
    auto init = sddp.ensure_initialized();
    REQUIRE_FALSE(init.has_value());
    CHECK(init.error().code == ErrorCode::Cancelled);
    CHECK(total_load_calls(plp) == 0);
  }

  SUBCASE("a signal stop")
  {
    ProcessControl::instance().request_stop(StopLevel::graceful, "SIGTERM");
    auto init = sddp.ensure_initialized();
    REQUIRE_FALSE(init.has_value());
    CHECK(init.error().code == ErrorCode::Cancelled);
    CHECK(total_load_calls(plp) == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP setup_honours_stop - a stop after the setup, before iteration 1")
{
  const StopStateGuard guard;
  PlanningLP plp(make_setup_stop_planning(LowMemoryMode::compress));
  SDDPMethod sddp(plp, make_setup_stop_options(plp));

  REQUIRE(sddp.ensure_initialized().has_value());
  // The setup restored the cells (α columns added).
  CHECK(total_load_calls(plp) > 0);
  const auto loads_after_setup = total_load_calls(plp);

  ProcessControl::instance().request_stop(StopLevel::graceful, "test");
  auto results = sddp.solve();
  REQUIRE_FALSE(results.has_value());
  CHECK(results.error().code == ErrorCode::Cancelled);
  // No iteration and no simulation pass: no further cell loads.
  CHECK(total_load_calls(plp) == loads_after_setup);
  CHECK(sddp.num_stored_cuts() == 0);
}

TEST_CASE(  // NOLINT
    "SDDP setup_honours_stop = false - the previous behaviour")
{
  const StopStateGuard guard;
  PlanningLP plp(make_setup_stop_planning(LowMemoryMode::compress));
  auto opts = make_setup_stop_options(plp);
  opts.setup_honours_stop = false;
  SDDPMethod sddp(plp, opts);

  ProcessControl::instance().request_stop(StopLevel::graceful, "test");
  auto results = sddp.solve();
  // The whole setup ran, iteration 0 saw the stop, the simulation pass
  // ran: the run returns results.
  REQUIRE(results.has_value());
  CHECK(total_load_calls(plp) > 0);
  CHECK(sddp.num_stored_cuts() == 0);
}

TEST_CASE(  // NOLINT
    "SDDP setup_honours_stop - a stop after an iteration saves its cuts")
{
  const StopStateGuard guard;
  const auto dir = gtopt::test::unique_test_dir("sddp_setup_stop_cuts");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  for (const bool honours : {true, false}) {
    CAPTURE(honours);
    ProcessControl::instance().reset_for_testing();
    std::filesystem::remove(cuts_file);
    PlanningLP plp(make_setup_stop_planning(LowMemoryMode::compress));
    auto opts = make_setup_stop_options(plp);
    opts.setup_honours_stop = honours;
    opts.min_iterations = 3;  // keep training past iteration 0
    opts.convergence_mode = ConvergenceMode::gap_only;
    opts.cuts_output_file = cuts_file;
    SDDPMethod sddp(plp, opts);
    sddp.set_iteration_callback(
        [](const SDDPIterationResult& /*result*/) -> bool
        {
          // A SIGTERM after the first training iteration.
          ProcessControl::instance().request_stop(StopLevel::graceful, "test");
          return false;
        });

    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    CHECK(sddp.num_stored_cuts() > 0);
    CHECK(std::filesystem::exists(cuts_file));
  }
  std::filesystem::remove_all(dir);
}
