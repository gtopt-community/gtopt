/**
 * @file      sddp_iteration_async.cpp
 * @brief     SDDPMethod::solve_async -- the asynchronous SDDP iteration loop
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of sddp_iteration.cpp (pure move).  The synchronous loop
 * `SDDPMethod::solve` stays there; the log helpers both loops share are
 * declared in sddp_iteration_detail.hpp.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/enum_option.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/log_format.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/saturating.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/sddp_algorithm_switch.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_iteration_detail.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_stats.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/strong_index_vector.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

auto SDDPMethod::solve_async(SDDPWorkPool& pool,
                             const SolverOptions& fwd_opts,
                             const SolverOptions& bwd_opts)
    -> std::expected<std::vector<SDDPIterationResult>, Error>
{
  // See `solve()`: a cut-less start's first iteration is not counted in
  // the stationarity window.
  const std::size_t async_first_cut_iteration =
      (num_stored_cuts() > 0 || m_boundary_cuts_loaded_) ? 0 : 1;
  const auto num_scenes = planning_lp().simulation().scene_count();
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto max_spread = m_options_.max_async_spread;
  // `solve()` dispatches here only with at least one iteration left.
  const auto last_iteration_index = previous(training_iteration_end());

  SPDLOG_INFO("SDDP async: {} scene(s), max_spread={}, iterations [{}, {}]",
              num_scenes,
              max_spread,
              m_iteration_offset_,
              last_iteration_index);
  SPDLOG_WARN(
      "SDDP async: max_async_spread = {} is EXPERIMENTAL: a graceful stop "
      "(SIGTERM, stop file) loses the output of the scenes that have not run "
      "their simulation pass, runs are not reproducible (cuts and bounds "
      "depend on the task timing), saving the cuts of an iteration can race "
      "with a running scene, and a solver exception can abort the run.  Use "
      "max_async_spread = 0 (the default) "
      "for production runs",
      max_spread);

  // Mixed LP algorithm schedule (`algorithm_switch_iteration`): scenes run
  // at different iterations here, so each task derives its own options
  // from its iteration, and the basis reuse mode the switch needs is set
  // once, before any task runs (`solve()` restores the configured one).
  const auto async_pass_opts =
      [this](const SolverOptions& base, IterationIndex iteration_index)
  {
    return switched_pass_options(
        base,
        algorithm_switch_stage(
            m_options_.algorithm_switch_iteration,
            static_cast<long long>(iteration_relative(
                iteration_index,
                m_options_.iteration_cap_base.value_or(m_iteration_offset_)))),
        m_options_.algorithm_after_switch);
  };
  if (m_options_.algorithm_switch_iteration > 0) {
    m_options_.basis_cross_mode = switched_basis_cross_mode(
        m_options_.basis_cross_mode, AlgorithmSwitchStage::seed);
  }

  // Monitoring setup (same as synchronous path)
  const auto solve_start = std::chrono::steady_clock::now();
  const std::string& status_file = m_options_.api_status_file;
  SolverMonitor monitor(m_options_.api_update_interval);
  if (m_options_.enable_api && !status_file.empty()) {
    monitor.start(pool, solve_start, "SDDPAsyncMonitor");
  }
  const auto status_reporter = ProcessControl::instance().add_status_reporter(
      [this] { return signal_status_line(); });

  // ── Per-scene state machine ──
  //
  // Each scene progresses independently through:
  //   idle → forward_running → backward_running → [check convergence]
  //     ↓ (converged or max_iterations)     ↓ (not converged)
  //     simulation_running                  idle (next iteration)
  //     ↓
  //     done (scene finished, outputs written)

  enum class SceneState : uint8_t
  {
    idle,
    forward_running,
    backward_running,
    simulation_running,
    done,
  };

  struct SceneProgress
  {
    SceneState state {SceneState::idle};
    IterationIndex current_iteration_index {};
    std::future<std::expected<double, Error>> fwd_future {};
    std::future<std::expected<int, Error>> bwd_future {};
    double upper_bound {};
    double lower_bound {};
    bool feasible {true};
    bool scene_converged {false};
    /// This scene's forward values of `current_iteration_index`, taken
    /// when its forward future became ready (see `SceneForwardValues`).
    SceneForwardValues forward_values {};
    /// Size of this scene's cut store when its last task (forward,
    /// backward or simulation) was dispatched.  Read and written by the
    /// orchestrating thread only, while no task of the scene runs; the
    /// stop-boundary snapshot of a scene with a task in flight uses it
    /// (that task may be appending cuts).
    std::size_t cuts_at_dispatch {};
  };

  // Per-scene simulation flag (`scene_in_simulation`): a scene simulates
  // while others may still train.  Cleared on every exit so a later
  // synchronous solve sees every scene simulating again.  Declared
  // before `progress`, so the scene futures go first.
  m_async_sim_scenes_.assign(static_cast<std::size_t>(num_scenes), 0);
  const ScopeExit clear_async_sim_scenes {[this]
                                          { m_async_sim_scenes_.clear(); }};

  StrongIndexVector<SceneIndex, SceneProgress> progress(
      static_cast<std::size_t>(num_scenes));
  for (auto& sp : progress) {
    sp.current_iteration_index = m_iteration_offset_;
  }

  SceneIterationTracker tracker(num_scenes, max_spread);
  std::vector<SDDPIterationResult> results;
  results.reserve(static_cast<std::size_t>(m_options_.max_iterations) + 1);

  // Per-iter accumulator for Benders cuts added across all scenes.  The
  // synchronous `iterate()` path sets `ir.cuts_added = bwd.total_cuts`
  // from `run_backward_pass_all_scenes`, but in the async path the
  // backward pass is dispatched per-scene as a future and the per-scene
  // counts (the `int` carried by `bwd_future`) had nowhere to land —
  // every iteration result reported `cuts_added = 0` and downstream
  // consumers (cascade `new_cuts=...` log, level_stats, regression
  // tests) silently lost the count.  Indexed by `iteration_relative()`
  // to stay aligned with the async tracker's per-iter sparse fills.
  std::vector<int> async_cuts_per_iter(
      static_cast<std::size_t>(m_options_.max_iterations) + 1, 0);

  auto next_converge_iteration_index = m_iteration_offset_;
  const bool use_apertures = m_options_.apertures_requested();

  // Probability mode for scene weights
  const auto prob_mode =
      planning_lp().planning().simulation.probability_rescale.value_or(
          ProbabilityRescaleMode::runtime);

  // ── Per-scene convergence helper ──
  // A scene is individually converged when its own gap passes the gap
  // test past `min_iterations` — only where that test stops the
  // synchronous run too (`gap_stop_enabled`).
  const auto check_scene_convergence = [&](SceneIndex scene_index,
                                           IterationIndex iteration_index,
                                           double ub,
                                           double lb) -> bool
  {
    if (!tracker.is_converged(scene_index)) {
      // Boundary cuts: the scene UB strips the terminal α its LB carries,
      // so test the corrected per-scene gap (UB + Φ'_s(v_T) − LB), as the
      // aggregate / synchronous paths do (`effective_gap`).  Under
      // `phi_expectation` the UB already keeps the terminal φ.
      double ub_eff = ub;
      if (m_boundary_cuts_loaded_
          && m_options_.boundary_cuts_mode != BoundaryCutsMode::phi_expectation)
      {
        const auto& states = m_scene_phase_states_[scene_index];
        const auto last = planning_lp().simulation().last_phase_index();
        if (to_size(last) < states.size()) {
          ub_eff += states[last].forward_future_cost;
        }
      }
      const double scene_gap = compute_convergence_gap(ub_eff, lb);
      // The per-scene form of the shared stop rule
      // (`evaluate_scene_gap_check`): the gap stops a scene only when it
      // would stop the synchronous run (`gap_stop_enabled`: stationarity
      // off, risk neutral); with stationarity on or under the nested
      // mean-CVaR the run stops on the aggregate check alone.  The gap
      // band is two-sided (`sddp_gap_converged`): a negative gap (LB
      // above UB, e.g. -11.84 on the dry scenes of a national case, or foreign
      // / hot-start cuts) never marks a scene converged and never blocks one.
      // Dropped apertures / aperture feasibility cuts of the scene's backward
      // pass block the stop beyond `aperture_drop_tolerance` (issue #551), as
      // for the aggregate.
      const auto scene_uid = uid_of(scene_index);
      const auto check =
          evaluate_scene_gap_check(scene_gap,
                                   iteration_index,
                                   m_iteration_offset_,
                                   m_options_,
                                   m_aperture_drops_.scene_drops_in_iteration(
                                       scene_uid, iteration_index),
                                   m_aperture_drops_.scene_fcuts_in_iteration(
                                       scene_uid, iteration_index),
                                   m_aperture_drops_.scene_solves_in_iteration(
                                       scene_uid, iteration_index));
      if (check.apertures_blocked()) {
        SPDLOG_INFO(
            "{}: gap criterion met but not converged — {} infeasible "
            "aperture solve(s) in this backward pass beyond "
            "aperture_drop_tolerance {:.4f}%",
            sddp_log(
                "Async", gtopt::uid_of(iteration_index), uid_of(scene_index)),
            check.apertures_infeasible,
            100.0 * m_options_.aperture_drop_tolerance);
      }
      if (check.converged()) {
        tracker.mark_converged(scene_index, iteration_index);
        SPDLOG_INFO(
            "{}: converged (gap={:.6f})",
            sddp_log(
                "Async", gtopt::uid_of(iteration_index), uid_of(scene_index)),
            scene_gap);
        // NOTE: do NOT drop the per-phase compressed flat-LP
        // snapshots here.  The original (reverted) version of this
        // block did so on the assumption that "the sim-pass write_out
        // runs on cached scalars without reconstruct_backend()" — but
        // `run_scene_simulation` first calls `forward_pass`
        // (sddp_iteration.cpp:1207) which requires a live backend
        // (a real crossover solve, with row duals for output).  Under
        // `LowMemoryMode::compress` that solve goes through
        // `ensure_backend()` → `reconstruct_backend()`, which would
        // throw with "snapshot reconstruct returned without restoring
        // the backend" if we had dropped the snapshot at convergence
        // time.  This is the cascade-method test failure mode (see
        // `test_hydro_4b_cascade_gtopt_solve`).
        //
        // The snapshot is dropped later anyway by
        // `PlanningLP::write_out`'s per-cell `clear_snapshot()` after
        // each cell's parquet output is emitted (see planning_lp.cpp
        // ~line 1484), so total run-end RSS is unchanged.  We only
        // lose the brief mid-run window of "scene converged but other
        // scenes still iterating" — typically a small fraction of
        // total wall time, and never the peak.
        return true;
      }
    }
    return tracker.is_converged(scene_index);
  };

  // ── Per-scene simulation + output writing ──
  // Runs a simulation forward pass for a single scene, then writes output.
  // Enable crossover: output writing reads row duals (bus marginal
  // prices, etc.), which require vertex duals.  Training forward passes
  // keep crossover off because cuts use reduced costs only.
  auto sim_opts = fwd_opts;
  sim_opts.crossover = CrossoverMode::primal;
  const auto run_scene_simulation =
      [&](SceneIndex scene_index,
          IterationIndex sim_iteration_index) -> std::expected<double, Error>
  {
    SPDLOG_INFO(
        "{}: simulation pass",
        sddp_log(
            "Sim", gtopt::uid_of(sim_iteration_index), uid_of(scene_index)));
    auto result = forward_pass(scene_index, sim_opts, sim_iteration_index);
    if (!result.has_value()) {
      return result;
    }

    // Output is NOT written here.  Writing per-scene inline (serial over
    // this scene's 51 phases, with `num_scenes` scene-tasks concurrent)
    // rebuilt the full ~per-cell collections for every written cell and
    // kept them resident — RSS grew as ~num_cells × per-cell (measured:
    // ~34 GB on the 2-year case, the dominant floor + livelock trigger) —
    // AND capped write parallelism at the scene count, leaving cores idle
    // on low-scene cases.
    //
    // Instead, the forward solve (crossover=true) leaves every cell
    // `release_backend()`-ed with its primal/dual/reduced-cost cache
    // retained.  The final `PlanningLP::write_out` flush then writes ALL
    // (scene, phase) cells through its hybrid CHUNKED, memory-gated,
    // cell-parallel pool — Fast-path-B emits from the cache without a
    // reconstruct and drops each cell after.  That uses every core
    // regardless of scene count and bounds resident memory to the active
    // chunk set.  See `PlanningLP::write_out` (planning_lp.cpp).
    SPDLOG_INFO(
        "{}: simulation solved (write deferred to chunked flush)",
        sddp_log(
            "Sim", gtopt::uid_of(sim_iteration_index), uid_of(scene_index)));
    return result;
  };

  // ── Main orchestration loop ──

  const auto is_future_ready = [](const auto& fut)
  {
    return fut.valid()
        && fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  };

  // Submit `fn` to the pool, falling back to INLINE execution when the
  // pool refuses the task, so the per-scene state machine always holds a
  // valid future.  Unwinding on a refusal instead would destroy this
  // frame's locals (fwd_opts / bwd_opts / run_scene_simulation) while
  // sibling scene tasks still reference them.
  const auto submit_or_inline =
      [&pool](const auto& fn, const BasicTaskRequirements<SDDPTaskKey>& req)
  {
    return submit_or_run_inline(
        pool, fn, req, "SDDP async: pool refused a task — running it inline");
  };

  bool all_done = false;
  // Per-scene cut-count snapshot so sim-pass-added feasibility cuts can
  // be rewound below without affecting training cuts.  Sized lazily —
  // each scene captures its OWN snapshot when it transitions from
  // training (`backward_running` / `idle`) into the simulation pass
  // (`simulation_running`), so the snapshot reflects the
  // post-training cut count for that scene specifically.  The
  // previous implementation captured at function start (= 0 cuts for
  // every scene) and the tail discard then resized every scene back
  // to 0, silently wiping every Optimality cut produced during
  // training — observed on a national case as
  // `Cascade [...]: new_cuts=1600` followed by
  // `stored_cuts.size()=0 num_stored_cuts(direct)=0` at the cascade
  // transition.  Default `std::numeric_limits<std::size_t>::max()`
  // sentinel marks "scene never reached sim pass" — the tail discard
  // treats those as no-op (no shrink) so non-finishing scenes keep
  // every backward cut.
  StrongIndexVector<SceneIndex, std::size_t> sim_before_scene_sizes(
      static_cast<std::size_t>(num_scenes),
      std::numeric_limits<std::size_t>::max());

  // Per-scene cut-store snapshot at the moment `m_stop_requested_`
  // fires from aggregate convergence (line ~2125).  Any cuts added
  // by scenes that finished their in-flight forward+backward pass
  // AFTER the stop signal but BEFORE the orchestration loop noticed
  // are race-condition cuts: they depend on the timing of when the
  // pool drained each task vs. when the master picked up the
  // results.  Without truncation, those cuts get serialised to the
  // next cascade level and the inherited cut count is
  // non-deterministic between runs of the same case (drain-pass
  // races change the per-scene count).  Truncating back to this
  // snapshot at the end of orchestrate_async makes the inherited
  // cut set match exactly what was certified at the converged iter.
  //
  // Same default sentinel as `sim_before_scene_sizes`: "stop never
  // fired for this scene" → no truncation.
  StrongIndexVector<SceneIndex, std::size_t> stop_before_scene_sizes(
      static_cast<std::size_t>(num_scenes),
      std::numeric_limits<std::size_t>::max());

  while (!all_done) {
    for (const auto scene : iota_range<SceneIndex>(0, num_scenes)) {
      auto& sp = progress[scene];

      switch (sp.state) {
        case SceneState::idle: {
          // Scene finished training when any of these fires:
          //   * per-scene convergence flag (`sp.scene_converged`)
          //   * exhausted iteration budget
          //   * aggregate convergence has flipped `m_stop_requested_`.
          //
          // The third condition is what catches the cascade's
          // last-active level: aggregate convergence fires (see
          // `if (... results.back().converged ...)` at the bottom of
          // this loop), `m_stop_requested_` is set, and on the next
          // orchestration tick every idle scene needs to enter its
          // sim pass — otherwise the stop-check below would short-
          // circuit straight to `done`, the sim pass would never
          // run, and the per-cell parquet output would carry only
          // last-training-forward primal data (no row duals, since
          // training forward passes run with crossover=false).
          //
          // **Important**: we read `m_stop_requested_` DIRECTLY here
          // rather than calling `should_stop()`.  `should_stop()` has
          // an `if (m_in_simulation_) return false;` guard so the
          // sync-iter loop ignores stops once its sim pass starts.
          // In the async path, the FIRST scene to hit idle after
          // aggregate convergence sets `m_in_simulation_ = true`
          // when submitting its sim task — and from that moment on
          // every other scene that returns to idle would see
          // `should_stop()=false`, skip the scene_finished branch,
          // and fall through to the forward-submit path (blocking
          // forever at the spread gate behind whichever scene is
          // slowest).  Reading the atomic directly side-steps the
          // sim-guard so all 16 scenes correctly drain through the
          // sim pass.
          //
          // Cascade intermediate levels still funnel through this
          // branch but the `skip_simulation_pass` guard inside
          // transitions them to `done` immediately, so the drain
          // semantics carried by the stop-check below are
          // preserved for them.  Sentinel / api-file stops still
          // route to the `should_stop()` branch below (no sim pass,
          // straight to done) — pre-existing behaviour.
          const bool scene_finished =
              sp.current_iteration_index > last_iteration_index
              || sp.scene_converged || m_stop_requested_.load();
          if (scene_finished) {
            // Cascade intermediate levels skip the sim pass entirely:
            // jump straight to `done` so the orchestration loop reports
            // the scene as complete without dispatching a final forward
            // solve, write_out, or per-cell parquet emission.  See the
            // sync path's `skip_simulation_pass` guard around the
            // analogous block for the matching architectural argument.
            if (m_options_.skip_simulation_pass) {
              sp.state = SceneState::done;
              break;
            }
            // Capture this scene's post-training cut count NOW (before
            // the sim pass starts adding any feasibility cuts) so the
            // tail discard at the end of solve_async knows where to
            // truncate.  See the `sim_before_scene_sizes` comment above
            // for the rationale — capturing at function start (the
            // pre-fix behaviour) gave every scene a snapshot of 0 and
            // the discard then wiped every backward Optimality cut.
            sim_before_scene_sizes[scene] = m_cut_store_.at(scene).size();
            // Submit simulation forward pass for this scene.
            //
            // Ordering is `Medium` like every other SDDP task — the
            // `iteration_index` in the `SDDPTaskKey` tuple already gives
            // older iterations strict precedence under the lexicographic
            // comparator, so a sim task at iter N+k is never scheduled
            // ahead of a training task at iter N+1.  The sim task's *only*
            // special need was to bypass the CPU-saturation gate: under
            // sustained 100 % CPU a gated sim task at the queue head parks
            // every worker on `cv_.wait`, blocking lower-priority chunk
            // tasks underneath that *could* run (seen on a
            // national case: 6 min stall at 0 % CPU).
            // Historically that need was met with `TaskPriority::High`,
            // which also reordered sim ahead of same-iteration training
            // peers (the overload trap).  We now express it with the
            // independent `gate_bypass` flag: Medium ordering + CPU-gate
            // bypass, no reordering side effect.
            m_async_sim_scenes_[static_cast<std::size_t>(scene)] = 1;
            m_in_simulation_ = true;
            const auto sim_iteration_index = sp.current_iteration_index;
            const BasicTaskRequirements<SDDPTaskKey> sim_req {
                .priority = TaskPriority::Medium,
                .priority_key = make_sddp_task_key(sim_iteration_index,
                                                   SDDPPassDirection::forward,
                                                   SDDPTaskKind::lp),
                .gate_bypass = true,
                .name = {},
            };
            sp.cuts_at_dispatch = m_cut_store_.scene_cuts()[scene].size();
            sp.fwd_future = submit_or_inline(
                [&run_scene_simulation, scene, sim_iteration_index]
                { return run_scene_simulation(scene, sim_iteration_index); },
                sim_req);
            sp.state = SceneState::simulation_running;
            break;
          }

          // ── Stop check BEFORE spread gate ──
          //
          // The spread gate is a TRAINING optimization: it prevents
          // any single scene from running too far ahead of the
          // slowest active scene so cuts stay broadly aligned.
          // Under ``m_stop_requested_`` we are NOT training anymore —
          // we're winding down, and every idle scene should
          // transition to ``done`` so the outer ``while(!all_done)``
          // loop can exit.
          //
          // Previous ordering (spread check first) had a deadlock:
          // when aggregate-convergence fires with N scenes in
          // ``backward_running`` and the cancellation cascade leaves
          // some scene's ``m_scene_completed_iter_`` lagging the
          // fast scenes (e.g. iter 25 vs 33), the spread gate
          // ``current_iter > min + max_spread`` blocks every fast
          // scene from transitioning past the gate.  ``should_stop``
          // is below the gate, so it never fires for those scenes.
          // The work pool drains to 0/0/Done=N, the main thread
          // parks in the 1 ms sleep at the bottom of the loop,
          // ``all_done`` never flips.  Observed twice on the
          // uninodal level of a national case.
          //
          // Moving the stop check first guarantees a stop signal
          // drains every idle scene to ``done`` in O(N_scenes) loop
          // iterations regardless of tracker state.
          if (should_stop()) {
            sp.state = SceneState::done;
            break;
          }

          // Spread limit: don't advance too far ahead of slowest
          // non-converged scene.  When max_spread >= max_iterations this
          // is effectively unlimited — scenes never wait.
          //
          // Use ``min_completed_iteration_among_active()`` (NOT the
          // global ``min_completed_iteration()``) because converged
          // scenes have their ``m_scene_completed_iter_`` frozen at
          // the convergence iteration.  Including them in the min
          // pinned the gate at the convergence iter (e.g. 51) and
          // permanently blocked active scenes from advancing past
          // ``min + max_spread`` (= 53 with default spread=2).  The
          // active scenes then ``break`` out of the dispatch loop
          // forever, leaving the outer ``while(!all_done)`` spinning
          // with no work in flight.  Observed on a national case: 6
          // wettest scenes converged at iter 51, 9 dry scenes wedged
          // at iter 54 against a frozen ``min=51``.
          //
          // The gate also holds BEFORE any active scene has completed an
          // iteration: the floor is then the iteration just before this
          // run (``m_iteration_offset_ - 1``).  It used to be skipped
          // until the first completion, so a fast scene could run any
          // number of iterations ahead of a slow first forward pass
          // (seen under load: 7 iterations ahead with max_spread = 2).
          // ``min_completed_iteration_among_active()`` returns INT_MAX
          // when every scene has converged: no gate then.
          const auto min_iteration_index =
              tracker.min_completed_iteration_among_active();
          if (min_iteration_index
              != IterationIndex {std::numeric_limits<int>::max()})
          {
            const auto completed_floor = std::max(
                min_iteration_index, m_iteration_offset_ - IterationIndex {1});
            if (sp.current_iteration_index
                > completed_floor + IterationIndex {max_spread})
            {
              break;  // wait for slow scenes to catch up
            }
          }

          // Submit forward pass
          m_benders_cut_.reset_infeasible_cut_count();
          const BasicTaskRequirements<SDDPTaskKey> fwd_req {
              .priority = TaskPriority::Medium,
              .priority_key = make_sddp_task_key(sp.current_iteration_index,
                                                 SDDPPassDirection::forward,
                                                 SDDPTaskKind::lp),
              .name = {},
          };
          sp.cuts_at_dispatch = m_cut_store_.scene_cuts()[scene].size();
          sp.fwd_future = submit_or_inline(
              [this,
               scene,
               iteration_index = sp.current_iteration_index,
               task_opts =
                   async_pass_opts(fwd_opts, sp.current_iteration_index)]
              { return forward_pass(scene, task_opts, iteration_index); },
              fwd_req);
          sp.state = SceneState::forward_running;
          break;
        }

        case SceneState::forward_running: {
          if (!is_future_ready(sp.fwd_future)) {
            break;
          }
          auto fwd = sp.fwd_future.get();
          if (!fwd.has_value() && fwd.error().code == ErrorCode::Cancelled) {
            // Cooperative stop: not an infeasibility.  Discard this
            // partial iteration (no tracker report, no backward) and go
            // back to idle, where the stop check drains the scene.
            SPDLOG_INFO("SDDP Forward [i{} s{}]: {}",
                        gtopt::uid_of(sp.current_iteration_index),
                        uid_of(scene),
                        fwd.error().message);
            sp.state = SceneState::idle;
            break;
          }
          if (!fwd.has_value()) {
            SPDLOG_WARN("SDDP Forward [i{} s{}]: async forward failed: {}",
                        gtopt::uid_of(sp.current_iteration_index),
                        uid_of(scene),
                        fwd.error().message);
            sp.feasible = false;
            sp.upper_bound = 0.0;
            sp.forward_values = {};
          } else {
            // Per-scene UB = Σ forward_objective.  The α-rebase constant c̄ is
            // folded into the first-phase master LP's native objective offset
            // at boundary-cut load, so the forward-pass sum already carries it
            // through phase 0's `get_obj_value()`.  Adding
            // `scene_alpha_offset()` here would double-count.
            sp.upper_bound = *fwd;
            sp.feasible = true;
            // Per-scene LB = the phase-0 (master) objective of THIS forward
            // pass, read now — exactly where the sync path reads it
            // (`compute_iteration_bounds` right after the forward pass).
            // Reading it after the backward pass (as before) saw a phase-0
            // LP that had just received a new cut row and, on the aperture
            // path (no re-solve at phase 0), was no longer solved: HiGHS
            // then reports 0 and every async LB came out as 0.
            //
            // Physical ($) units — must match the physical-space UB above.
            // The α-rebase constant c̄ is folded into this first-phase
            // master LP's native objective offset at boundary-cut load, so
            // `get_obj_value()` already reflects the algebraically-original
            // physical objective; adding `scene_alpha_offset()` would
            // double-count.
            sp.lower_bound = planning_lp()
                                 .system(scene, first_phase_index())
                                 .linear_interface()
                                 .get_obj_value();
            // The forward values the aggregation reads, also of THIS
            // forward pass: by the time all scenes complete this
            // iteration, this scene's next forward pass may already be
            // rewriting its live phase states.
            sp.forward_values = scene_forward_values(scene);
          }

          // Submit backward pass (only if feasible)
          if (sp.feasible) {
            const BasicTaskRequirements<SDDPTaskKey> bwd_req {
                .priority = TaskPriority::Medium,
                .priority_key = make_sddp_task_key(sp.current_iteration_index,
                                                   SDDPPassDirection::backward,
                                                   SDDPTaskKind::lp),
                .name = {},
            };
            sp.cuts_at_dispatch = m_cut_store_.scene_cuts()[scene].size();
            sp.bwd_future = submit_or_inline(
                [this,
                 scene,
                 task_opts =
                     async_pass_opts(bwd_opts, sp.current_iteration_index),
                 use_apertures,
                 iteration_index = sp.current_iteration_index]
                {
                  // Async/cascade path runs the scene driver ON a pool
                  // worker, so keep aperture chunks + slot-release on
                  // the pool (exec_pool = m_pool_).
                  return use_apertures
                      ? backward_pass_with_apertures(
                            scene, task_opts, iteration_index, m_pool_)
                      : backward_pass(scene, task_opts, iteration_index);
                },
                bwd_req);
            sp.state = SceneState::backward_running;
          } else {
            // Infeasible: skip backward, record bounds, advance
            tracker.report_complete(scene,
                                    sp.current_iteration_index,
                                    0.0,
                                    0.0,
                                    /*feasible=*/false);
            sp.current_iteration_index = next(sp.current_iteration_index);
            sp.state = SceneState::idle;
          }
          break;
        }

        case SceneState::backward_running: {
          if (!is_future_ready(sp.bwd_future)) {
            break;
          }
          auto bwd = sp.bwd_future.get();
          // this scene's backward pass is over and its next
          // forward pass has not started — commit its staged aperture
          // feasibility cuts onto its own LPs (other scenes may still be
          // solving, so no cross-scene sharing here).
          if (const int n_af = commit_pending_aperture_fcuts(scene); n_af > 0) {
            SPDLOG_INFO(
                "{}: {} aperture feasibility cut(s) installed for the next "
                "forward pass",
                sddp_log("Async",
                         gtopt::uid_of(sp.current_iteration_index),
                         uid_of(scene)),
                n_af);
          }
          if (!bwd.has_value()) {
            SPDLOG_WARN("SDDP Backward [i{} s{}]: async backward failed: {}",
                        gtopt::uid_of(sp.current_iteration_index),
                        uid_of(scene),
                        bwd.error().message);
          } else {
            // Accumulate this scene's per-iter Benders cut count into
            // the iter slot.  When the aggregate iteration result is
            // finalized below (around the `tracker.all_complete(...)`
            // gate), the slot is read into `ir.cuts_added` and reset.
            const auto rel = iteration_relative(sp.current_iteration_index,
                                                m_iteration_offset_);
            if (rel >= 0 && std::cmp_less(rel, async_cuts_per_iter.size())) {
              async_cuts_per_iter[static_cast<std::size_t>(rel)] += *bwd;
            }
          }

          // `sp.lower_bound` was captured right after this iteration's
          // forward pass (see the forward_running state): the phase-0 LP
          // has since received a backward cut and is not re-solved here.
          tracker.report_complete(scene,
                                  sp.current_iteration_index,
                                  sp.upper_bound,
                                  sp.lower_bound,
                                  sp.feasible,
                                  sp.forward_values);

          {
            const double scene_gap =
                compute_convergence_gap(sp.upper_bound, sp.lower_bound);
            SPDLOG_INFO("{}: completed  ub={}  lb={}  gap={}",
                        sddp_log("Async",
                                 gtopt::uid_of(sp.current_iteration_index),
                                 uid_of(scene)),
                        gtopt::log::money(sp.upper_bound),
                        gtopt::log::money(sp.lower_bound),
                        gtopt::log::pct(scene_gap));
          }

          // Per-scene convergence check
          sp.scene_converged =
              check_scene_convergence(scene,
                                      sp.current_iteration_index,
                                      sp.upper_bound,
                                      sp.lower_bound);

          // Low-memory: release clones and backends for this scene
          if (m_options_.low_memory_mode != LowMemoryMode::off) {
            for (const auto pi : iota_range<PhaseIndex>(0, num_phases)) {
              auto& sys = planning_lp().system(scene, pi);
              sys.release_backend();
              // `share_cell_scales`: the async counterpart of the sync
              // per-iteration sweep (no-op when off).  Safe: both of this
              // scene's futures have been consumed, so no task touches
              // its cells, and the async path runs only without cut
              // sharing, so no other scene writes them.
              sys.linear_interface().park_released_cell();
            }
          }

          sp.current_iteration_index = next(sp.current_iteration_index);
          sp.state = SceneState::idle;
          break;
        }

        case SceneState::simulation_running: {
          if (!is_future_ready(sp.fwd_future)) {
            break;
          }
          auto sim = sp.fwd_future.get();
          if (!sim.has_value()) {
            SPDLOG_WARN("{}: simulation failed: {}",
                        sddp_log("Sim",
                                 gtopt::uid_of(sp.current_iteration_index),
                                 uid_of(scene)),
                        sim.error().message);
          } else {
            // Simulation pass UB = Σ forward_objective (run_scene_simulation
            // → forward_pass).  Same rationale as the iteration UB site above:
            // c̄ is folded into the first-phase master LP's native objective
            // offset, so `*sim` already carries it through phase 0.  Adding
            // `scene_alpha_offset()` here would double-count.
            sp.upper_bound = *sim;
          }
          {
            int scenes_still_active = 0;
            for (const auto& sp2 : progress) {
              if (sp2.state != SceneState::done
                  && sp2.state != SceneState::simulation_running)
              {
                ++scenes_still_active;
              }
            }
            // Note: ``ub``/``lb``/``gap`` are intentionally NOT repeated
            // here — they are already emitted by the per-scene "completed"
            // line above (state ``iteration_running -> done``).  This
            // sim-done line fires from a different state transition
            // (``simulation_running -> idle``) and only needs to carry
            // the fields that are unique to the sim-pass context:
            // per-scene convergence flag, relative iteration count, and
            // the active-scene counter for pool sizing.
            SPDLOG_INFO("{}: scene done — converged={} iters={} active={}/{}",
                        sddp_log("Async",
                                 gtopt::uid_of(sp.current_iteration_index),
                                 uid_of(scene)),
                        sp.scene_converged,
                        iteration_relative(sp.current_iteration_index,
                                           m_iteration_offset_),
                        scenes_still_active,
                        num_scenes);
          }

          // Mid-run snapshot drop — POST-sim-pass.  At this point
          // `run_scene_simulation` has finished: forward_pass solved
          // every phase with crossover but output writing is deferred
          // to the final `PlanningLP::write_out()` flush (see the
          // "Output is NOT written here" comment above — the forward
          // solve leaves each cell's primal/dual cache retained for the
          // chunked post-solve pool).  No further consumer of this
          // scene's flat-LP snapshot exists, so we can drop it here.
          //
          // Dropping here recovers the savings the previous reverted
          // commit (04638b53) tried for at convergence-time but
          // crashed cascade because the sim-pass forward solve still
          // needed a live snapshot.  Now we drop strictly AFTER the
          // sim solve has consumed it.
          if (sim.has_value()
              && m_options_.low_memory_mode != LowMemoryMode::off)
          {
            for (const auto pi : iota_range<PhaseIndex>(0, num_phases)) {
              auto& post_sys = planning_lp().system(scene, pi);
              post_sys.linear_interface().clear_snapshot();
            }
          }

          sp.state = SceneState::done;
          break;
        }

        case SceneState::done:
          break;
      }
    }

    // ── Aggregate convergence: process all fully-completed iterations ──
    // This builds the results vector with per-iteration aggregate bounds,
    // used for logging and monitoring.  Individual scene convergence is
    // tracked separately above.
    while (tracker.all_complete(next_converge_iteration_index)) {
      const auto bounds =
          tracker.bounds_for_iteration(next_converge_iteration_index);

      // Build scene_feasible and weights for convergence computation
      std::vector<uint8_t> scene_feasible(static_cast<std::size_t>(num_scenes),
                                          0U);
      for (const auto& [si, b] : enumerate(bounds)) {
        scene_feasible[si] = b.feasible ? 1U : 0U;
      }

      const auto& scenes = planning_lp().simulation().scenes();
      const auto weights =
          compute_scene_weights(scenes, scene_feasible, prob_mode);

      SDDPIterationResult ir {
          .iteration_index = next_converge_iteration_index,
      };

      // Drain the per-iter cut accumulator into the iter result.  The
      // sync path sets this from `run_backward_pass_all_scenes`; the
      // async path summed per-scene `bwd_future.get()` returns into
      // `async_cuts_per_iter` as scenes completed.  Without this assign
      // every async iteration silently reported `cuts_added=0`, which
      // (a) made cascade `new_cuts=...` log meaningless on async-eligible
      // runs and (b) caused `CascadeLevelStats::cuts_added` to be 0
      // even when hundreds of optimality cuts had been installed in
      // the LP — confirmed by trace logs (`active_cuts ≥ 1`,
      // `save_cuts_for_iteration` running each iter) on a national case.
      {
        const auto rel = iteration_relative(next_converge_iteration_index,
                                            m_iteration_offset_);
        if (rel >= 0 && std::cmp_less(rel, async_cuts_per_iter.size())) {
          ir.cuts_added = async_cuts_per_iter[static_cast<std::size_t>(rel)];
        }
      }

      // Fill per-scene bounds.  Aggregate UB / LB by plain SUM —
      // each ``b.upper_bound`` already has its scenario probability
      // baked in via ``CostHelper::block_ecost``, so the cross-scene
      // aggregation must not multiply by ``weights[si]`` again
      // (which would double-count probability).  See the comment at
      // ``compute_iteration_bounds`` for the full derivation.  The
      // ``weights`` span above is for cut-sharing aggregation only.
      (void)weights;  // intentionally unused for bound aggregation
      ir.scene_upper_bounds.resize(static_cast<std::size_t>(num_scenes));
      ir.scene_lower_bounds.resize(static_cast<std::size_t>(num_scenes));
      double sum_upper = 0.0;
      double sum_lower = 0.0;
      double sum_rewards = 0.0;
      std::vector<SceneForwardValues> forward_values(
          static_cast<std::size_t>(num_scenes));
      for (const auto& [si, b] : enumerate(bounds)) {
        if (scene_feasible[si] == 0U) {
          continue;
        }
        ir.scene_upper_bounds[si] = b.upper_bound;
        ir.scene_lower_bounds[si] = b.lower_bound;
        sum_upper += b.upper_bound;
        sum_lower += b.lower_bound;
        // Agreement rewards folded into the UB, as in the sync
        // `compute_iteration_bounds`, from the values taken when this
        // scene's forward pass of THIS iteration ended (never the live
        // phase states: its next forward pass may be running).
        sum_rewards += b.forward.agreement_rewards;
        if (std::cmp_less(si, forward_values.size())) {
          forward_values[si] = b.forward;
        }
      }
      ir.upper_bound = sum_upper;
      ir.lower_bound = sum_lower;
      ir.agreement_rewards = sum_rewards;
      ir.upper_bound_net = sum_upper - sum_rewards;
      // Boundary-cut gap accounting (no-op without boundary cuts).  Each
      // scene's last-phase future cost comes from its own most recent
      // forward pass — the same snapshot its `b.upper_bound` comes from.
      compute_boundary_gap(ir, scene_feasible, forward_values);
      // Lost probability mass, as in the sync `compute_iteration_bounds`
      // (read by `stationary_ub_best_filter = clean`).
      compute_scene_probability_lost(ir, scene_feasible);
      // `lower_bound_mode` (#947): running maximum, raw value kept.
      apply_lower_bound_mode(ir, scene_feasible, forward_values);

      // Async-specific: record per-scene iteration snapshot
      ir.scene_iterations = tracker.scene_iterations();

      // Dropped apertures of this iteration, summed over every scene
      // (each scene's backward pass for this iteration has completed).
      ir.apertures_dropped =
          m_aperture_drops_.drops_in_iteration(next_converge_iteration_index);
      ir.foreign_cuts_dropped =
          m_foreign_cuts_dropped_.exchange(0, std::memory_order_relaxed);
      ir.pinned_alpha_cuts_skipped =
          m_pinned_alpha_cuts_skipped_.exchange(0, std::memory_order_relaxed);
      if (ir.pinned_alpha_cuts_skipped > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: {} optimality cut(s) not built: the "
            "target phase's future cost was still pinned at 0 (no cut had "
            "released it) and is not proven >= 0, so the cut could "
            "over-estimate it",
            gtopt::uid_of(next_converge_iteration_index),
            ir.pinned_alpha_cuts_skipped);
      }
      if (ir.foreign_cuts_dropped > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: {} cut(s) not installed: the forward "
            "solution is at a drawn realization (forward_sampling_mode = {}) "
            "and no backward re-solve at the cut's own data succeeded "
            "(backward_resolve_target = {})",
            gtopt::uid_of(next_converge_iteration_index),
            ir.foreign_cuts_dropped,
            enum_name(m_options_.forward_sampling),
            m_options_.backward_resolve_target);
      }
      ir.aperture_fcuts =
          m_aperture_drops_.fcuts_in_iteration(next_converge_iteration_index);
      {
        const auto counts =
            m_aperture_drops_.iteration_counts(next_converge_iteration_index);
        ir.aperture_solves = counts.solves;
        ir.aperture_drop_cuts = counts.drop_cuts();
      }
      log_aperture_reforward_counts(ir, next_converge_iteration_index, "Async");
      if (ir.apertures_dropped > 0) {
        SPDLOG_INFO(
            "SDDP Async [i{}]: {} ({}; {} persistent (scene, phase, "
            "aperture) triple(s) so far)",
            gtopt::uid_of(next_converge_iteration_index),
            aperture_drop_kinds_text(m_aperture_drops_.iteration_counts(
                next_converge_iteration_index)),
            aperture_drop_cuts_text(ir.aperture_drop_cuts),
            m_aperture_drops_.persistent_count());
      }

      // `converged` flag of an earlier aggregate iteration (drained
      // in-flight iterations after the stop keep reporting it);
      // `finalize_iteration_result` below republishes the live metrics.
      const bool was_converged = has_converged();

      // Gap, ΔUB / ΔLB / Δbest-UB over the stationary look-back (seeded
      // cascade bounds included) and the negative-gap warnings: the same
      // code as the synchronous `iterate()`.
      finalize_iteration_result(ir, next_converge_iteration_index, results);

      // The stop decision: the SAME rule as the synchronous path
      // (`decide_iteration_stop`: gap test only with stationarity off
      // and risk neutral, bound stationarity, stateless LB = UB,
      // statistical CI; `aperture_drop_tolerance` gate).  The aggregate
      // bounds of iteration k are the per-scene bounds of THAT iteration
      // (`tracker.bounds_for_iteration`), so the aggregate test reads
      // the same numbers the sync path would.
      const auto decision = decide_iteration_stop(ir,
                                                  next_converge_iteration_index,
                                                  results,
                                                  async_first_cut_iteration,
                                                  "SDDP Async");

      // Async-only: every scene already stopped on its own gap
      // (`evaluate_scene_gap_check`, the per-scene form of the same gap
      // test — only live when `gap_stop_enabled`), so no scene trains
      // any longer: the aggregate is converged by the gap test.  Same
      // shared gates as the aggregate check (`min_iterations`,
      // `aperture_drop_tolerance`).
      if (!ir.converged && tracker.all_converged()
          && decision.check.past_min_iterations && decision.check.apertures_ok)
      {
        apply_convergence_stop(ir,
                               decision.check,
                               ConvergenceStop::gap,
                               m_options_.stationary_bound);
        update_live_metrics_([](LiveMetrics& m) { m.converged = true; });
        SPDLOG_INFO(
            "SDDP Async [i{}]: every scene met its gap test "
            "(convergence_tol={:.3e}) [CONVERGED]",
            gtopt::uid_of(next_converge_iteration_index),
            m_options_.convergence_tol);
        sddp_iteration_detail::log_aperture_accept(
            "SDDP Async",
            next_converge_iteration_index,
            decision.check,
            ir,
            m_options_.aperture_drop_tolerance);
      }

      // Publish a fresh coherent live-metrics snapshot.
      publish_live_metrics_(LiveMetrics {
          .iteration = next_converge_iteration_index,
          .gap = ir.gap,
          .lower_bound = ir.lower_bound,
          .upper_bound = ir.upper_bound,
          .converged = ir.converged || was_converged,
      });

      // Log aggregate with pool stats.  Append the cumulative worst
      // kappa so the async-mode iteration headline carries the same
      // conditioning telemetry as the synchronous path above.
      //
      // Three-line block mirroring the synchronous path:
      //   ─── iter K (async) ───  elapsed=…  ETA=…
      //     iter K  obj   UB=…  LB=…  gap=…  Δgap=…  kappa=…
      //     iter K  scenes  spread=[a,b]  conv=K/N  pool(active=… pending=…)
      // Each line carries `iter K` for grep-friendliness; the second
      // line uses `(async)` so tail readers can tell a sync run from
      // an async run at a glance.
      {
        const auto pool_stats = pool.get_statistics();
        // Per-iter kappa — see comment at the sync iterate() site at
        // line ~678.  Same rationale: no stale propagation across
        // iters when CPLEX returns nullopt.  Async path uses the
        // loop-local ``next_converge_iteration_index`` (the iter id
        // about to be reported in this log block).
        const auto gk_async =
            current_iter_max_kappa(next_converge_iteration_index);
        const auto kappa_clause_async = (gk_async >= 0.0)
            ? std::format("  kappa={:.2e}", gk_async)
            : std::string {};
        // NUMERICAL_ACCEPTs since the last summary (forward / apertures).
        const auto numerical_clause_async = take_numerical_accepts(ir);
        const auto iter_id_async = next_converge_iteration_index;
        const auto elapsed_async_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now()
                                          - solve_start)
                .count();
        const auto avg_iter_async_s =
            elapsed_async_s / std::max(1, iter_id_async + 1);
        const auto max_iters_async = m_options_.max_iterations;
        const auto remaining_async =
            (max_iters_async > 0
             && iter_id_async + 1 < static_cast<int>(max_iters_async))
            ? static_cast<int>(max_iters_async) - 1 - iter_id_async
            : 0;
        const auto eta_async_s = (remaining_async > 0 && !ir.converged)
            ? remaining_async * avg_iter_async_s
            : 0.0;
        const auto eta_clause_async = (eta_async_s > 0.0)
            ? std::format("  ETA={}", gtopt::log::dur(eta_async_s))
            : std::string {};
        const auto conv_clause_async =
            ir.converged ? std::string {"  [CONVERGED]"} : std::string {};
        SPDLOG_INFO("─── iter {} (async) ───  elapsed={}{}{}",
                    iter_id_async,
                    gtopt::log::dur(elapsed_async_s),
                    eta_clause_async,
                    conv_clause_async);
        SPDLOG_INFO("    iter {}  obj     ub={}  lb={}  gap={}  Δgap={}{}{}",
                    iter_id_async,
                    gtopt::log::money(ir.upper_bound),
                    gtopt::log::money(ir.lower_bound),
                    gtopt::log::pct(ir.gap),
                    gtopt::log::pct(ir.gap_change),
                    kappa_clause_async,
                    numerical_clause_async);
        if (const auto& bd = ir.boundary; bd.active) {
          SPDLOG_INFO(
              "    iter {}  bcut    E[Φ']={}  c̄={}  opex={}  E|opex|={}  "
              "ub*={}  gap*={}  over={}{}",
              iter_id_async,
              gtopt::log::money(bd.terminal_future_cost),
              gtopt::log::money(bd.alpha_offset),
              gtopt::log::money(bd.expected_opex),
              gtopt::log::money(bd.expected_abs_opex),
              gtopt::log::money(bd.corrected_upper_bound),
              gtopt::log::pct(bd.corrected_gap),
              gtopt::log::money(bd.overestimation),
              bd.terminal_in_ub ? "  [E[Φ'] in ub]" : "");
        }
        SPDLOG_INFO(
            "    iter {}  scenes  spread=[{},{}]  conv={}/{}  "
            "pool(active={} pending={} cpu={:.0f}%)",
            iter_id_async,
            tracker.min_completed_iteration(),
            tracker.max_completed_iteration(),
            tracker.num_converged(),
            num_scenes,
            pool_stats.tasks_active,
            pool_stats.tasks_pending,
            pool_stats.current_cpu_load);
      }

      // Monitoring API: build async-aware snapshot
      if (m_options_.enable_api && !status_file.empty()) {
        const auto elapsed = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - solve_start)
                                 .count();
        const auto pool_stats = pool.get_statistics();

        // Build per-scene state labels
        std::vector<std::string> scene_state_labels;
        scene_state_labels.reserve(static_cast<std::size_t>(num_scenes));
        for (const auto& sp2 : progress) {
          switch (sp2.state) {
            case SceneState::done:
              scene_state_labels.emplace_back("done");
              break;
            case SceneState::simulation_running:
              scene_state_labels.emplace_back("simulation");
              break;
            default:
              scene_state_labels.emplace_back("training");
              break;
          }
        }

        std::string solver_id;
        if (!planning_lp().systems().empty()
            && !planning_lp().systems().front().empty())
        {
          solver_id = planning_lp()
                          .systems()
                          .front()
                          .front()
                          .linear_interface()
                          .solver_id();
        }

        const auto min_ci = tracker.min_completed_iteration();
        const auto max_ci = tracker.max_completed_iteration();
        const auto metrics = live_metrics_();
        const auto apertures = m_aperture_drops_.summary();
        const SolverStatusSnapshot snapshot {
            .iteration_index = metrics->iteration,
            .gap = metrics->gap,
            .lower_bound = metrics->lower_bound,
            .upper_bound = metrics->upper_bound,
            .converged = metrics->converged,
            .max_iterations = m_options_.max_iterations,
            .min_iterations = m_options_.min_iterations,
            .current_pass = current_pass(),
            .scenes_done = m_scenes_done_.load(),
            .solver = std::move(solver_id),
            .method = "sddp",
            .phase_grid = &m_phase_grid_,
            .scene_iterations = tracker.scene_iterations(),
            .scene_states = std::move(scene_state_labels),
            .converged_scenes = tracker.num_converged(),
            .spread = (min_ci >= m_iteration_offset_) ? max_ci - min_ci : 0,
            .max_async_spread = max_spread,
            .pool_tasks_pending = static_cast<int>(pool_stats.tasks_pending),
            .pool_tasks_active = static_cast<int>(pool_stats.tasks_active),
            .pool_cpu_load = pool_stats.current_cpu_load,
            .pool_memory_percent = pool_stats.current_memory_percent,
            .pool_process_rss_mb = pool_stats.process_rss_mb,
            .pool_available_memory_mb = pool_stats.available_memory_mb,
            .lp_tasks_dispatched = pool_stats.lp_tasks_dispatched,
            .avg_lp_task_cpu_pct = pool_stats.avg_task_cpu_pct,
            .avg_lp_task_rss_delta_mb = pool_stats.avg_task_rss_delta_mb,
            .aperture_solves = apertures.solves,
            .aperture_infeasible = apertures.infeasible,
            .aperture_failed = apertures.failed,
            .aperture_dropped_last_iteration =
                apertures.dropped_in_last_iteration,
            .aperture_fcuts_last_iteration =
                apertures.fcuts_in_last_iteration(),
            .aperture_fcuts = apertures.fcuts,
            .aperture_fcut_fallbacks = apertures.fcut_fallbacks,
            .aperture_fcut_switched = apertures.switched_to_hard,
            .aperture_lb_cuts = apertures.lb_cuts,
            .aperture_skipped_cuts = apertures.skipped_cuts,
            .aperture_renormalised_cuts = apertures.renormalised_cuts,
            .risk_measure = sddp_status_risk_measure(m_options_),
        };
        write_solver_status(status_file, results, elapsed, snapshot, monitor);
      }
      if (m_options_.save_per_iteration) {
        save_cuts_for_iteration(next_converge_iteration_index, scene_feasible);
      }
      (void)maybe_signal_checkpoint(next_converge_iteration_index,
                                    scene_feasible);

      results.push_back(std::move(ir));

      if (m_iteration_callback_ && m_iteration_callback_(results.back())) {
        SPDLOG_INFO("SDDP Iter [i{}]: callback requested stop",
                    gtopt::uid_of(next_converge_iteration_index));
        m_stop_requested_.store(true);
      }

      // Aggregated: the tracker no longer needs this iteration's bounds.
      tracker.release_through(next_converge_iteration_index);
      next_converge_iteration_index = next(next_converge_iteration_index);
    }

    // Check if all scenes are done
    all_done = true;
    for (const auto& sp : progress) {
      if (sp.state != SceneState::done) {
        all_done = false;
        break;
      }
    }

    // Aggregate convergence (e.g. stationary / gap-based) fires on the
    // last finalized iter result.  When `ir.converged` is set there, the
    // training phase has nothing left to learn — every additional iter
    // adds redundant cuts that will not tighten LB or UB.  Trigger the
    // global stop so the orchestration loop transitions every active
    // scene to `simulation_running` (or `done` under
    // `skip_simulation_pass`) instead of grinding all scenes to
    // `max_iterations`.  Mirrors the synchronous `iterate()` path,
    // which breaks out of its iter loop on `ir.converged` at
    // `sddp_iteration.cpp:810-812`.  Without this signal-routing,
    // stationary convergence on the aggregate iter was invisible to
    // the async loop and the run silently burned its full iter budget
    // (observed on a national case: [CONVERGED] flagged at iter 15 of
    // 30, level continued to iter 30 anyway).
    //
    // Fire the INFO log + stop request EXACTLY ONCE — the
    // `m_stop_requested_` load guard skips this branch on every
    // subsequent orchestration-loop iteration (otherwise the log
    // line spammed thousands of times while the remaining scenes
    // drained).
    if (!all_done && !results.empty()
        && (results.back().converged || results.back().stalled)
        && !m_stop_requested_.load())
    {
      SPDLOG_INFO(
          "SDDP Async [i{}]: aggregate {} — "
          "stopping training loop, transitioning remaining scenes",
          gtopt::uid_of(results.back().iteration_index),
          results.back().converged ? "convergence reached"
                                   : "training stalled (not converged)");
      m_stop_requested_.store(true);
      // Snapshot per-scene cut counts AT the stop boundary so any
      // cuts added by in-flight tasks that complete after this
      // point during the drain pass can be truncated deterministically.
      // Without this, the inherited cut count at the next cascade
      // level depends on the pool's drain timing race.
      // A scene with a task in flight may be appending cuts right now:
      // its snapshot is the size at that task's dispatch (the in-flight
      // task's cuts are drain cuts), never a concurrent `size()` read
      // (TSan: data race against `SceneCutStore::store`).
      for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
        const auto& sp_i = progress[si];
        const bool in_flight = sp_i.state == SceneState::forward_running
            || sp_i.state == SceneState::backward_running
            || sp_i.state == SceneState::simulation_running;
        stop_before_scene_sizes[si] = in_flight
            ? sp_i.cuts_at_dispatch
            : m_cut_store_.scene_cuts()[si].size();
      }
    }

    // Avoid busy-spin: brief sleep when no futures are ready
    if (!all_done) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  m_in_simulation_ = false;

  SPDLOG_INFO(
      "SDDP async: complete — {} aggregate results, "
      "converged_scenes={}/{}, spread=[{},{}]{}",
      results.size(),
      tracker.num_converged(),
      num_scenes,
      tracker.min_completed_iteration(),
      tracker.max_completed_iteration(),
      sddp_iteration_detail::aperture_drop_stop_note(
          results.empty() ? nullptr : &results.back()));
  log_aperture_summary(m_aperture_drops_.summary(), "SDDP async");
  if (sddp_iteration_detail::demote_renormalised_convergence(
          m_aperture_drops_.summary(), results, "SDDP async"))
  {
    update_live_metrics_([](LiveMetrics& m) { m.converged = false; });
  }

  // Discard simulation feasibility cuts (same as synchronous path).
  // `sim_before_scene_sizes[si]` carries the post-training cut count
  // captured when that scene transitioned into the sim pass; the
  // sentinel `size_t::max()` marks "this scene never reached the sim
  // pass" (e.g. `skip_simulation_pass=true`, or the run was cancelled
  // mid-orchestration), and we leave its cut store alone.
  if (!m_options_.save_simulation_cuts) {
    std::size_t dropped = 0;
    auto& scene_cuts = m_cut_store_.scene_cuts();
    for (auto&& [cuts, pre] :
         std::views::zip(scene_cuts, sim_before_scene_sizes))
    {
      if (pre == std::numeric_limits<std::size_t>::max()) {
        continue;  // scene never reached the sim pass
      }
      if (cuts.size() > pre) {
        dropped += cuts.size() - pre;
        cuts.resize(pre);
      }
    }
    if (dropped > 0) {
      SPDLOG_INFO("SDDP: discarding {} simulation feasibility cut(s)", dropped);
    }
  }

  // Discard RACE-CONDITION training cuts under `cut_drain_mode`:
  //   * `count`     — snapshot per-scene cut count at the stop boundary
  //                   (legacy; asymmetric — faster scenes keep their
  //                   iter-(N+1) head-start cuts; the asymmetry is
  //                   bounded by `max_async_spread`).
  //   * `iteration` — drop any cut whose `iteration_index` is greater
  //                   than the aggregate-certified iter (the last
  //                   iter for which `tracker.all_complete()` fired).
  //                   Symmetric across scenes; bit-for-bit
  //                   reproducible regardless of pool drain timing.
  //                   Default.
  //   * `all`       — no truncation; keep every cut currently in the
  //                   store.  Trades determinism for maximum
  //                   cut retention into the next cascade level.
  //
  // Same sentinel under `count`: `size_t::max()` marks "stop never
  // fired for this scene" (level ran to `max_iters` without aggregate
  // convergence) — no truncation in that case.
  {
    const auto mode = m_options_.cut_drain_mode;
    std::size_t dropped = 0;
    auto& scene_cuts = m_cut_store_.scene_cuts();

    if (mode == CutDrainMode::count) {
      for (auto&& [cuts, pre] :
           std::views::zip(scene_cuts, stop_before_scene_sizes))
      {
        if (pre == std::numeric_limits<std::size_t>::max()) {
          continue;  // stop never fired — keep everything
        }
        if (cuts.size() > pre) {
          dropped += cuts.size() - pre;
          cuts.resize(pre);
        }
      }
    } else if (mode == CutDrainMode::iteration) {
      // The aggregate-certified iter is the iter index of the last
      // entry pushed to `results` while `!m_stop_requested_` (every
      // `tracker.all_complete(...)`-finalized iter pushes one entry).
      // Use `m_iteration_offset_` as a floor when results is empty
      // (no training iters ran — e.g. the level was hot-started past
      // its own max_iterations).
      const auto certified_iter = results.empty()
          ? m_iteration_offset_
          : results.back().iteration_index;
      for (auto& scene_store : scene_cuts) {
        // `SceneCutStore::cuts()` exposes the underlying
        // `std::vector<StoredCut>&` — use it directly so
        // `std::erase_if` matches the vector overload.
        auto& vec = scene_store.cuts();
        const auto orig = vec.size();
        std::erase_if(vec,
                      [certified_iter](const auto& c)
                      { return c.iteration_index > certified_iter; });
        dropped += orig - vec.size();
      }
    }
    // mode == all → no truncation, dropped stays at 0.

    if (dropped > 0) {
      SPDLOG_INFO(
          "SDDP: discarding {} race-condition training cut(s) "
          "(post-aggregate-convergence drain, mode={})",
          dropped,
          enum_name(mode));
    }
  }

  // Per-step timing trace for the iterate() tail.  Profile on
  // `cases/sddp_hydro_3phase` showed a ~296 ms gap between the last
  // SDDP iteration log line and the pool destructor on a 0.5-s wall
  // run — most of the wall, none of it inside the work-pool's
  // shutdown (verified at <2 ms via the per-pool shutdown trace
  // landed in d2e1a364).  These traces partition that gap into
  // cut-persistence / monitor.stop / lp_debug drain / pool reset
  // / planning_lp tail so a future profiler can localise where
  // the time actually goes.
  using TailClock = std::chrono::steady_clock;
  const auto t_tail_begin = TailClock::now();
  const auto tail_elapsed_ms =
      [](TailClock::time_point a, TailClock::time_point b)
  { return std::chrono::duration<double, std::milli>(b - a).count(); };

  // ── Cut persistence ──
  if (!m_options_.cuts_output_file.empty() && !results.empty()) {
    const auto num_scenes_final = planning_lp().simulation().scene_count();
    std::vector<uint8_t> final_feasible(
        static_cast<std::size_t>(num_scenes_final), 1U);
    save_cuts_for_iteration(results.back().iteration_index, final_feasible);

    const auto mode = m_options_.cut_recovery_mode;
    if (mode == HotStartMode::append) {
      const auto cuts_to_append = build_combined_cuts();
      auto result = save_cuts_parquet(cuts_to_append,
                                      planning_lp(),
                                      m_options_.cuts_output_file,
                                      /*append_mode=*/true,
                                      {.file_class = fio::FileClass::critical});
      if (!result.has_value()) {
        // The final cut save is an output of the run:
        // recorded, so the run exits 7 instead of 0.
        record_output_write_failure(m_options_.cuts_output_file,
                                    result.error().message);
      }
    } else if (mode != HotStartMode::keep) {
      auto result = save_cuts(m_options_.cuts_output_file);
      if (!result.has_value()) {
        // The final cut save is an output of the run:
        // recorded, so the run exits 7 instead of 0; the previous file
        // stays intact (atomic write).
        record_output_write_failure(m_options_.cuts_output_file,
                                    result.error().message);
      }
    } else {
      SPDLOG_INFO("SDDP: cut_recovery_mode=keep — combined file not modified");
    }
  }
  const auto t_after_cuts = TailClock::now();

  monitor.stop();
  // Terminal status: without this the file kept the last periodic
  // "running" document when the run ended by max_iterations / stop.
  // A simulation-only run (max_iterations = 0) never trained, so it
  // keeps emitting no status file (validators then read solution.csv).
  if (m_options_.max_iterations > 0) {
    maybe_write_api_status(
        status_file, results, solve_start, monitor, terminal_api_status());
  }
  const auto t_after_monitor = TailClock::now();

  const auto t_after_drain = TailClock::now();

  m_benders_cut_.set_pool(nullptr);
  m_pool_ = nullptr;
  m_solver_tier_.set_pool(nullptr);
  m_aux_pool_ = nullptr;
  m_lp_debug_writer_ = {};
  const auto t_after_reset = TailClock::now();

  SPDLOG_TRACE(
      "SDDP iterate() tail: cuts_persistence={:.1f}ms monitor.stop={:.1f}ms "
      "lp_debug.drain={:.1f}ms pool_reset+lp_debug_dtor={:.1f}ms",
      tail_elapsed_ms(t_tail_begin, t_after_cuts),
      tail_elapsed_ms(t_after_cuts, t_after_monitor),
      tail_elapsed_ms(t_after_monitor, t_after_drain),
      tail_elapsed_ms(t_after_drain, t_after_reset));

  // Cut sign check (`cut_sign_check`): the scenes appended cuts while
  // iterations were aggregated, so it runs once here (every task has
  // joined) over the whole store instead of after each backward pass.
  run_cut_sign_check_whole_store();

  // Surface α / varphi_s + the rebase constant c̄ on any FutureCost element so
  // they are written to the solution (async path); read-only w.r.t. the LP.
  populate_future_cost_output();

  return results;
}

}  // namespace gtopt
