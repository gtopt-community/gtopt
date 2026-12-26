/**
 * @file      test_sddp_async.hpp
 * @brief     Tests for asynchronous scene execution in SDDP solver
 * @date      2026-04-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Tests:
 *  1. SceneIterationTracker unit tests (report, query, release)
 *  2. Async spread observability (scenes run at different iterations)
 *  3. Spread limiting (max_async_spread=1 bounds the gap)
 *  4. Convergence correctness (async vs sync produce similar results)
 *  5. Cut sharing forces sync path (cut_sharing != none bypasses async)
 *  6. A scene's training ignores another scene's simulation pass: every
 *     scene's last training forward records its training states
 */

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_scene_tracker.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
// NOLINTBEGIN(bugprone-argument-comment)

// ─── SceneIterationTracker unit tests ──────────────────────────────────────

TEST_CASE("SceneIterationTracker - report and query")  // NOLINT
{
  SceneIterationTracker tracker(3, /*max_spread=*/2);

  CHECK(tracker.num_scenes() == 3);
  CHECK(tracker.max_spread() == 2);
  CHECK(tracker.min_completed_iteration() == IterationIndex {-1});
  CHECK(tracker.max_completed_iteration() == IterationIndex {-1});

  SUBCASE("report_complete updates scene state")
  {
    tracker.report_complete(
        first_scene_index(), IterationIndex {0}, 100.0, 80.0, true);
    CHECK(tracker.max_completed_iteration() == IterationIndex {0});
    CHECK(tracker.min_completed_iteration() == IterationIndex {-1});
    CHECK_FALSE(tracker.all_complete(IterationIndex {0}));

    tracker.report_complete(
        SceneIndex {1}, IterationIndex {0}, 110.0, 85.0, true);
    CHECK_FALSE(tracker.all_complete(IterationIndex {0}));

    tracker.report_complete(
        SceneIndex {2}, IterationIndex {0}, 105.0, 82.0, true);
    CHECK(tracker.all_complete(IterationIndex {0}));
    CHECK(tracker.min_completed_iteration() == IterationIndex {0});
  }

  SUBCASE("bounds_for_iteration returns correct per-scene data")
  {
    tracker.report_complete(
        first_scene_index(), IterationIndex {0}, 100.0, 80.0, true);
    tracker.report_complete(
        SceneIndex {1}, IterationIndex {0}, 110.0, 85.0, /*feasible=*/false);
    tracker.report_complete(
        SceneIndex {2}, IterationIndex {0}, 105.0, 82.0, true);

    auto bounds = tracker.bounds_for_iteration(IterationIndex {0});
    REQUIRE(bounds.size() == 3);

    CHECK(bounds[0].upper_bound == doctest::Approx(100.0));
    CHECK(bounds[0].lower_bound == doctest::Approx(80.0));
    CHECK(bounds[0].feasible);
    CHECK(bounds[0].iteration_index == IterationIndex {0});

    CHECK(bounds[1].upper_bound == doctest::Approx(110.0));
    CHECK(bounds[1].lower_bound == doctest::Approx(85.0));
    CHECK_FALSE(bounds[1].feasible);

    CHECK(bounds[2].upper_bound == doctest::Approx(105.0));
    CHECK(bounds[2].lower_bound == doctest::Approx(82.0));
  }

  SUBCASE("forward values travel with their own iteration")
  {
    // A scene that runs ahead reports iteration 1 before the others finish
    // iteration 0: the aggregation of iteration 0 must still see the
    // forward values of iteration 0 (never the scene's live state).
    tracker.report_complete(first_scene_index(),
                            IterationIndex {0},
                            100.0,
                            80.0,
                            true,
                            SceneForwardValues {
                                .agreement_rewards = 7.0,
                                .terminal_future_cost = 11.0,
                                .master_interior = true,
                            });
    tracker.report_complete(first_scene_index(),
                            IterationIndex {1},
                            90.0,
                            85.0,
                            true,
                            SceneForwardValues {
                                .agreement_rewards = 3.0,
                                .terminal_future_cost = 5.0,
                                .master_interior = false,
                            });
    tracker.report_complete(
        SceneIndex {1}, IterationIndex {0}, 110.0, 85.0, true);
    tracker.report_complete(
        SceneIndex {2}, IterationIndex {0}, 105.0, 82.0, true);

    const auto b0 = tracker.bounds_for_iteration(IterationIndex {0});
    REQUIRE(b0.size() == 3);
    CHECK(b0[0].forward.agreement_rewards == doctest::Approx(7.0));
    CHECK(b0[0].forward.terminal_future_cost == doctest::Approx(11.0));
    CHECK(b0[0].forward.master_interior);
    // Default (not given) = zero values, not interior.
    CHECK(b0[1].forward.agreement_rewards == doctest::Approx(0.0));
    CHECK_FALSE(b0[1].forward.master_interior);

    const auto b1 = tracker.bounds_for_iteration(IterationIndex {1});
    REQUIRE(b1.size() == 3);
    CHECK(b1[0].forward.agreement_rewards == doctest::Approx(3.0));
    CHECK(b1[0].forward.terminal_future_cost == doctest::Approx(5.0));
    CHECK_FALSE(b1[0].forward.master_interior);
  }

  SUBCASE("scene_iterations returns per-scene snapshot")
  {
    tracker.report_complete(
        first_scene_index(), IterationIndex {2}, 100.0, 80.0, true);
    tracker.report_complete(
        SceneIndex {1}, IterationIndex {0}, 110.0, 85.0, true);
    tracker.report_complete(
        SceneIndex {2}, IterationIndex {1}, 105.0, 82.0, true);

    auto iters = tracker.scene_iterations();
    REQUIRE(iters.size() == 3);
    CHECK(iters[0] == 2);
    CHECK(iters[1] == 0);
    CHECK(iters[2] == 1);
  }
}

TEST_CASE(  // NOLINT
    "SceneIterationTracker - bounds are kept until released")
{
  // A scene far ahead of the slowest one (more than max_spread) must not
  // lose the bounds of iterations that are not aggregated yet.  The old
  // ring buffer (depth max_spread + 2) evicted them, so the aggregate of
  // iteration 0 saw scene 1 as an empty, infeasible entry.
  SceneIterationTracker tracker(2, /*max_spread=*/1);
  const auto s0 = first_scene_index();
  const auto s1 = next(s0);

  for (int i = 0; i < 8; ++i) {
    tracker.report_complete(
        s1, IterationIndex {i}, 100.0 + i, 80.0 + i, /*feasible=*/true);
  }
  CHECK_FALSE(tracker.all_complete(IterationIndex {0}));
  CHECK(tracker.held_bounds() == 8);

  tracker.report_complete(s0, IterationIndex {0}, 50.0, 40.0, true);
  REQUIRE(tracker.all_complete(IterationIndex {0}));
  const auto b0 = tracker.bounds_for_iteration(IterationIndex {0});
  REQUIRE(b0.size() == 2);
  CHECK(b0[0].upper_bound == doctest::Approx(50.0));
  CHECK(b0[0].lower_bound == doctest::Approx(40.0));
  CHECK(b0[1].feasible);
  CHECK(b0[1].upper_bound == doctest::Approx(100.0));
  CHECK(b0[1].lower_bound == doctest::Approx(80.0));

  // Releasing the aggregated iteration drops exactly its entries.
  tracker.release_through(IterationIndex {0});
  CHECK(tracker.held_bounds() == 7);
  CHECK_FALSE(tracker.all_complete(IterationIndex {0}));

  // Later iterations of the fast scene are still there.
  tracker.report_complete(s0, IterationIndex {1}, 51.0, 41.0, true);
  REQUIRE(tracker.all_complete(IterationIndex {1}));
  const auto b1 = tracker.bounds_for_iteration(IterationIndex {1});
  CHECK(b1[1].upper_bound == doctest::Approx(101.0));

  // Releasing past every reported iteration empties the history.
  tracker.release_through(IterationIndex {7});
  CHECK(tracker.held_bounds() == 0);
}

TEST_CASE("SceneIterationTracker - multiple iterations with spread")  // NOLINT
{
  SceneIterationTracker tracker(2, /*max_spread=*/2);

  // Scene 0 runs ahead (iter 0, 1, 2), scene 1 is behind (iter 0)
  tracker.report_complete(
      first_scene_index(), IterationIndex {0}, 100.0, 80.0, true);
  tracker.report_complete(
      SceneIndex {1}, IterationIndex {0}, 110.0, 85.0, true);

  CHECK(tracker.all_complete(IterationIndex {0}));
  CHECK(tracker.min_completed_iteration() == IterationIndex {0});

  tracker.report_complete(
      first_scene_index(), IterationIndex {1}, 98.0, 82.0, true);
  tracker.report_complete(
      first_scene_index(), IterationIndex {2}, 95.0, 84.0, true);

  CHECK(tracker.max_completed_iteration() == IterationIndex {2});
  CHECK(tracker.min_completed_iteration() == IterationIndex {0});

  // Iteration 1 is not complete (scene 1 hasn't done it)
  CHECK_FALSE(tracker.all_complete(IterationIndex {1}));
  CHECK_FALSE(tracker.all_complete(IterationIndex {2}));

  // Now scene 1 catches up
  tracker.report_complete(
      SceneIndex {1}, IterationIndex {1}, 108.0, 87.0, true);
  CHECK(tracker.all_complete(IterationIndex {1}));
  CHECK_FALSE(tracker.all_complete(IterationIndex {2}));

  tracker.report_complete(
      SceneIndex {1}, IterationIndex {2}, 106.0, 88.0, true);
  CHECK(tracker.all_complete(IterationIndex {2}));
  CHECK(tracker.min_completed_iteration() == IterationIndex {2});
}

// ─── Integration tests: async SDDP solving ────────────────────────────────

TEST_CASE("SDDPMethod async - convergence matches sync")  // NOLINT
{
  // Run the same 2-scene problem with sync (max_async_spread=0) and
  // async (max_async_spread=3), then compare final bounds.
  auto planning_sync = make_2scene_3phase_hydro_planning(0.5, 0.5);
  auto planning_async = make_2scene_3phase_hydro_planning(0.5, 0.5);

  // ── Synchronous baseline ──
  PlanningLP plp_sync(std::move(planning_sync));
  SDDPOptions sync_opts = gtopt::test::engine_sddp_options();
  sync_opts.max_iterations = 20;
  sync_opts.convergence_tol = 1e-4;
  sync_opts.cut_sharing = CutSharingMode::none;
  sync_opts.max_async_spread = 0;  // explicit sync

  SDDPMethod sddp_sync(plp_sync, sync_opts);
  auto sync_results = sddp_sync.solve();
  REQUIRE(sync_results.has_value());
  REQUIRE_FALSE(sync_results->empty());
  CHECK(sync_results->back().converged);

  // ── Asynchronous ──
  PlanningLP plp_async(std::move(planning_async));
  SDDPOptions async_opts = gtopt::test::engine_sddp_options();
  async_opts.max_iterations = 20;
  async_opts.convergence_tol = 1e-4;
  async_opts.cut_sharing = CutSharingMode::none;
  async_opts.max_async_spread = 3;

  SDDPMethod sddp_async(plp_async, async_opts);
  auto async_results = sddp_async.solve();
  REQUIRE(async_results.has_value());
  REQUIRE_FALSE(async_results->empty());
  CHECK(async_results->back().converged);

  // Bounds should be similar (not bit-identical due to solve order)
  const auto& sync_last = sync_results->back();
  const auto& async_last = async_results->back();
  CHECK(async_last.upper_bound
        == doctest::Approx(sync_last.upper_bound).epsilon(0.05));
  CHECK(async_last.lower_bound
        == doctest::Approx(sync_last.lower_bound).epsilon(0.05));

  SPDLOG_INFO("Sync  UB={:.4f} LB={:.4f} iters={}",
              sync_last.upper_bound,
              sync_last.lower_bound,
              sync_results->size());
  SPDLOG_INFO("Async UB={:.4f} LB={:.4f} iters={}",
              async_last.upper_bound,
              async_last.lower_bound,
              async_results->size());
}

TEST_CASE("SDDPMethod async - scene_iterations populated")  // NOLINT
{
  // In async mode, SDDPIterationResult::scene_iterations should be populated
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 2;

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // All results should have scene_iterations with 2 entries (async mode).
  // Each scene does its own simulation inline — no separate simulation entry.
  for (const auto& r : *results) {
    REQUIRE(r.scene_iterations.size() == 2);
    CHECK(r.scene_iterations[0] >= 0);
    CHECK(r.scene_iterations[1] >= 0);
  }
}

TEST_CASE("SDDPMethod async - spread limited by max_async_spread=1")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 15;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 1;

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // At every convergence-check point, spread should be <= 1
  for (const auto& r : *results) {
    REQUIRE(r.scene_iterations.size() == 2);
    const int spread = std::abs(r.scene_iterations[0] - r.scene_iterations[1]);
    CHECK(spread <= 1);
  }

  CHECK(results->back().converged);
}

TEST_CASE("SDDPMethod async - cut_sharing != none uses sync path")  // NOLINT
{
  // When cut_sharing is enabled, the async path should NOT be used,
  // so scene_iterations should be empty (sync path doesn't populate it).
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 15;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::multicut;
  opts.max_async_spread = 3;  // Should be ignored

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(results->back().converged);

  // Sync path: scene_iterations not populated
  CHECK(results->back().scene_iterations.empty());
}

TEST_CASE("SceneIterationTracker - per-scene convergence tracking")  // NOLINT
{
  SceneIterationTracker tracker(3, /*max_spread=*/5);

  CHECK_FALSE(tracker.is_converged(first_scene_index()));
  CHECK_FALSE(tracker.all_converged());
  CHECK(tracker.num_converged() == 0);

  tracker.mark_converged(SceneIndex {1}, IterationIndex {3});
  CHECK(tracker.is_converged(SceneIndex {1}));
  CHECK(tracker.converged_iteration(SceneIndex {1}) == IterationIndex {3});
  CHECK_FALSE(tracker.is_converged(first_scene_index()));
  CHECK_FALSE(tracker.all_converged());
  CHECK(tracker.num_converged() == 1);

  tracker.mark_converged(first_scene_index(), IterationIndex {5});
  tracker.mark_converged(SceneIndex {2}, IterationIndex {4});
  CHECK(tracker.all_converged());
  CHECK(tracker.num_converged() == 3);
}

TEST_CASE(
    "SDDPMethod async - unlimited spread (max_async_spread >= max_iter)")  // NOLINT
{
  // When max_async_spread >= max_iterations, scenes should never wait
  // for each other.  This is the "no waiting at all" mode.
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 100;  // >> max_iterations: no spread limit

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // Should converge (same problem as other tests)
  CHECK(results->back().converged);
}

TEST_CASE("SDDPMethod async - iteration callback fires")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 3;

  SDDPMethod sddp(planning_lp, opts);

  int callback_count = 0;
  sddp.set_iteration_callback(
      [&callback_count](const SDDPIterationResult& r)
      {
        ++callback_count;
        CHECK(r.scene_iterations.size() == 2);
        return false;  // don't stop
      });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(callback_count > 0);
  // Callback should fire once per aggregate iteration result
  CHECK(callback_count == static_cast<int>(results->size()));
}

TEST_CASE(
    "SDDPMethod async - max_iterations hit without convergence")  // NOLINT
{
  // Use impossibly tight tolerance so it never converges.
  // Both scenes should still complete training + simulation.
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 3;
  opts.convergence_tol = 1e-20;  // impossible to meet
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 5;

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // Should NOT have converged (tolerance too tight)
  // Note: this problem might converge exactly — check gap first
  const auto& last = results->back();
  if (last.gap > 1e-20) {
    CHECK_FALSE(last.converged);
  }

  // Should have run the expected number of iterations
  CHECK(results->size() >= 1);

  // All results should have scene_iterations
  for (const auto& r : *results) {
    CHECK(r.scene_iterations.size() == 2);
  }
}

TEST_CASE("SDDPMethod async - per-scene output writing")  // NOLINT
{
  // Set an output directory and verify files are created
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);

  // Create a temp output directory
  const auto tmp_dir = gtopt::test::unique_test_path("gtopt_async_test_output");
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  planning.options.output_directory = OptName {tmp_dir.string()};
  planning.options.output_format = DataFormat::csv;

  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 5;

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  // SDDP now defers per-cell writes to PlanningLP::write_out's chunked
  // flush — matches production callers (see gtopt_lp_runner.cpp:676).
  // Without this explicit call no files would land on disk, regardless
  // of whether the solve itself succeeded.  The architecture change
  // landed in commit 4b68e93f0 ("write_out parallel chunked dispatch
  // + integer fixation duals refactor"); this test was authored before
  // that refactor and was failing on master ever since.
  planning_lp.write_out();

  // Verify that output files were created in the temp directory.
  // Each scene × phase should have written output.
  // Check for at least some output files (generator, demand, etc.)
  bool has_output_files = false;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(tmp_dir))
  {
    if (entry.is_regular_file()) {
      has_output_files = true;
      break;
    }
  }
  CHECK(has_output_files);

  // Cleanup
  std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("SDDPMethod async - callback can request early stop")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 50;
  opts.convergence_tol = 1e-20;  // won't converge naturally
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 5;

  SDDPMethod sddp(planning_lp, opts);

  // Request stop after first callback
  sddp.set_iteration_callback([](const SDDPIterationResult& /*r*/)
                              { return true; });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  // Should have stopped after very few iterations (1-2)
  CHECK(results->size() <= 3);
}

TEST_CASE("SDDPMethod async - single scene falls back to sync")  // NOLINT
{
  // With only 1 scene, async mode should not activate
  // (the branch check requires num_scenes > 1)
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 15;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 3;

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(results->back().converged);

  // Single scene → sync path → scene_iterations not populated
  CHECK(results->back().scene_iterations.empty());
}

TEST_CASE(  // NOLINT
    "SDDPMethod async - training overlapping another scene's simulation")
{
  // `solve_async` starts a scene's simulation pass as soon as that scene
  // ends its training, while the other scenes may still train.  The
  // simulation flag used to be global, so a training forward pass that
  // overlapped another scene's simulation ran as a simulation: no
  // training states, no forward basis for the next backward solve.  The
  // warm starts then depended on the scene timing, and on a degenerate
  // phase the simulation landed on another optimal vertex from run to
  // run (HiGHS: cell objective 3017.16 vs 1532.16 at phase 9, scene UB
  // 9110.00 vs 9687.16), which made "solution cache storage - SDDP
  // identical across storages" fail.  Whatever the timing, every scene's
  // last training forward pass must record its training states.
  for (int run = 0; run < 3; ++run) {
    CAPTURE(run);
    auto planning =
        make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
    planning.options.method = MethodType::sddp;
    const auto out = gtopt::test::unique_test_dir("sddp_async_sim_overlap");
    planning.options.output_directory = out.string();
    PlanningLP planning_lp(std::move(planning));

    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 4;
    opts.min_iterations = 4;
    opts.convergence_tol = 0.0;
    opts.enable_api = false;
    opts.cut_sharing = CutSharingMode::none;
    opts.max_async_spread = 2;
    opts.basis_cross_mode = BasisCrossMode::full_cross;
    opts.apertures = std::vector<Uid> {};  // pure Benders

    SDDPMethod sddp(planning_lp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    // Async ran: the per-scene iterations are reported.
    CHECK_FALSE(results->back().scene_iterations.empty());
    const auto last = results->back().iteration_index;

    const auto& all_states = sddp.all_scene_phase_states();
    REQUIRE(all_states.size() == 2);
    int scene = 0;
    for (const auto& scene_states : all_states) {
      CAPTURE(scene);
      ++scene;
      std::size_t linked = 0;
      for (const auto& st : scene_states) {
        if (st.outgoing_links.empty()) {
          continue;
        }
        ++linked;
        CHECK(st.training_state_iteration.value_or(IterationIndex {-1})
              == last);
        CHECK(st.training_state_values.size() == st.outgoing_links.size());
      }
      CHECK(linked > 0);
    }
    // After the solve no scene is left simulating.
    CHECK_FALSE(sddp.scene_in_simulation(first_scene_index()));
    std::filesystem::remove_all(out);
  }
}

TEST_CASE("SDDPMethod async - upper_bound_net mirrors the sync path")  // NOLINT
{
  // Regression: the async aggregation set `upper_bound` but never
  // `agreement_rewards` / `upper_bound_net`, so every async iteration
  // reported UB_net = 0 (solver_status.json `upper_bound_net`).  The
  // sync `compute_iteration_bounds` sets UB_net = UB - rewards.
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1e-4;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = 2;

  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  for (const auto& r : *results) {
    REQUIRE(r.scene_iterations.size() == 2);  // async aggregation
    CHECK(r.upper_bound > 0.0);
    // The fixture has no water-right rewards.
    CHECK(r.agreement_rewards == doctest::Approx(0.0));
    CHECK(r.upper_bound_net
          == doctest::Approx(r.upper_bound - r.agreement_rewards));
  }
}

// NOLINTEND(bugprone-argument-comment)
