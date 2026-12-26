// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_sync_backward_stop.cpp
 * @brief     Phase-synchronized backward pass (cut sharing): stop
 *            requests and the scenes_done progress counter
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `run_backward_pass_synchronized` (every `cut_sharing` mode but `none`
 * and the lagged single-α modes) never checked `should_stop()`: a stop
 * requested during the backward pass still ran every remaining phase
 * step of every scene, while the per-scene paths (`backward_pass`,
 * `backward_pass_with_apertures`) stop at the next phase.  It also
 * counted `scenes_done` once per (scene, phase step) instead of once per
 * scene, so the progress / monitor value exceeded the scene count.
 *
 * gtopt 1.5.0 (review finding S2): an iteration whose backward pass a stop
 * cut short was still judged for convergence, on aperture counts of the
 * cells that ran only.  A daily run stopped with SIGTERM ended
 * "converged", so its cascade level was never resumed.
 */

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SDDPOptions sync_backward_opts(int max_iterations)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1e-12;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  // multicut → phase-synchronized backward pass.
  opts.cut_sharing = CutSharingMode::multicut;
  opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
  opts.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  return opts;
}

[[nodiscard]] std::string sync_backward_read_file(
    const std::filesystem::path& path)
{
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP synchronized backward pass - a stop request ends the pass at the "
    "next phase barrier")
{
  PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
  SDDPMethod sddp(plp, sync_backward_opts(/*max_iterations=*/3));

  std::vector<std::pair<SceneIndex, PhaseIndex>> visited;
  std::mutex visited_mutex;
  sddp.set_backward_phase_observer(
      [&](SceneIndex s, PhaseIndex p)
      {
        const std::scoped_lock lock(visited_mutex);
        visited.emplace_back(s, p);
        // Stop while the first phase step (last phase) is in flight.
        sddp.request_stop();
      });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // Only the phase step in flight when the stop arrived ran: phase 2
  // (the last), for both scenes.  Phase 1 was never visited.
  const auto last_phase = PhaseIndex {2};
  REQUIRE_FALSE(visited.empty());
  CHECK(visited.size() <= 2);
  for (const auto& [s, p] : visited) {
    CAPTURE(s);
    CHECK(p == last_phase);
  }

  // Partial results are consistent: the cuts of the finished step sit on
  // its source phase (phase 1) only; nothing reached phase 0.
  const auto src_uid = plp.simulation().uid_of(PhaseIndex {1});
  int n_opt = 0;
  for (const auto& c : sddp.stored_cuts()) {
    if (c.type != CutType::Optimality) {
      continue;
    }
    ++n_opt;
    CHECK(c.phase_uid == src_uid);
  }
  CHECK(n_opt > 0);
  for (const auto& r : *results) {
    CHECK(std::isfinite(r.lower_bound));
  }
}

TEST_CASE(  // NOLINT
    "SDDP synchronized backward pass - scenes_done counts scenes, not "
    "(scene, phase) steps")
{
  PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
  SDDPMethod sddp(plp, sync_backward_opts(/*max_iterations=*/2));

  std::vector<int> seen_done;
  std::mutex seen_mutex;
  sddp.set_backward_phase_observer(
      [&](SceneIndex /*s*/, PhaseIndex /*p*/)
      {
        const std::scoped_lock lock(seen_mutex);
        seen_done.push_back(sddp.scenes_done());
      });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // Under the phase barrier no scene finishes its backward pass while a
  // phase step is still to run: the counter stays 0 at every step (it
  // read 2 at the phase-1 step when each step counted as a scene).
  REQUIRE_FALSE(seen_done.empty());
  for (const auto done : seen_done) {
    CHECK(done == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP iteration cut short by a stop request is not judged for "
    "convergence")
{
  // Gap test only, with a tolerance every iteration meets: iteration 1
  // converges unless its backward pass is cut short.  Both backward paths:
  // phase-synchronized (multicut) and per scene (none).
  for (const auto sharing : {CutSharingMode::multicut, CutSharingMode::none}) {
    CAPTURE(static_cast<int>(sharing));
    auto opts = sync_backward_opts(/*max_iterations=*/3);
    opts.cut_sharing = sharing;
    opts.min_iterations = 1;
    opts.convergence_tol = 1e9;

    {
      // Control: without a stop the first iteration converges.
      PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
      SDDPMethod sddp(plp, opts);
      const auto results = sddp.solve();
      REQUIRE(results.has_value());
      REQUIRE(results->size() == 2);  // 1 training + simulation
      CHECK(results->front().converged);
      CHECK_FALSE(results->front().backward_cancelled);
      CHECK(sddp.has_converged());
    }
    {
      // Stop while the last phase (index 2) is in flight: phase 1 is
      // never reached.
      PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
      SDDPMethod sddp(plp, opts);
      sddp.set_backward_phase_observer([&](SceneIndex /*s*/, PhaseIndex /*p*/)
                                       { sddp.request_stop(); });
      const auto results = sddp.solve();
      REQUIRE(results.has_value());
      REQUIRE(results->size() == 2);
      CHECK(results->front().backward_cancelled);
      CHECK_FALSE(results->front().converged);
      CHECK_FALSE(results->back().converged);
      CHECK_FALSE(sddp.has_converged());
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP stopped run ends as stopped, not as simulation_ub_mismatch")
{
  // Thermal cost 50, 50 and 500 USD/MWh in the three phases (4 blocks of
  // 1 h, demand 80 MW, water 100 + 32 per phase, hydro 5 USD/MWh).  The
  // cut-free forward empties the reservoir early:
  //   phase 0: 132*5 + 188*50  =  10060
  //   phase 1:  32*5 + 288*50  =  14560
  //   phase 2:  32*5 + 288*500 = 144160   -> training UB 168780 USD.
  // The stop lands in the first backward step, which leaves a cut on
  // phase 1 only: the simulation keeps the 32 units of phase 1 for phase
  // 2 and saves 32*(500 - 50) = 14400 USD (8.5 %), so the simulated bound
  // departs because the training was cut short.
  using Vec = std::vector<Real>;
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.system.generator_array.back().gcost = std::vector<Vec> {
      Vec(4, 50.0),
      Vec(4, 50.0),
      Vec(4, 500.0),
  };
  PlanningLP plp(std::move(planning));

  const auto dir = gtopt::test::unique_test_dir("sddp_stop_status");
  std::filesystem::create_directories(dir);
  auto opts = sync_backward_opts(/*max_iterations=*/3);
  opts.convergence_tol = 1e-6;
  opts.enable_api = true;
  opts.api_status_file = (dir / "solver_status.json").string();

  SDDPMethod sddp(plp, opts);
  sddp.set_backward_phase_observer([&](SceneIndex /*s*/, PhaseIndex /*p*/)
                                   { sddp.request_stop(); });
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE(results->size() == 2);
  CHECK(results->front().upper_bound
        == doctest::Approx(168780.0).epsilon(1e-3));
  CHECK(results->back().upper_bound == doctest::Approx(154380.0).epsilon(1e-3));
  CHECK(sddp.simulation_ub_mismatch());

  const auto status = sync_backward_read_file(opts.api_status_file);
  CHECK(status.contains("\"stopped\""));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
