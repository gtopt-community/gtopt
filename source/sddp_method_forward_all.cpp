/**
 * @file      sddp_method_forward_all.cpp
 * @brief     SDDPMethod forward pass over all scenes and the stateless single
 * pass
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of sddp_method_iteration.cpp (pure move):
 * run_forward_pass_all_scenes and the stateless single-pass helpers
 * (stateless_single_pass_applies, stateless_gap_stop_applies,
 * no_state_links*, run_stateless_pass).
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <expected>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <numeric>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/coordinator_pool.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/hardware_info.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_backward_trace.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{
// Per-scene futures are held in a plain (non-template) struct, not as
// `std::future<std::expected<T, Error>>` vector elements directly:
// libc++ 22 relocates vector elements under a guard that compares
// `reverse_iterator<element*>`s, and ADL through the element's template
// arguments finds `expected`'s heterogeneous `operator==`, whose
// constraint then depends on itself (hard error).  A non-template
// wrapper has no template arguments to drag `expected` into ADL.
struct ForwardSceneFuture
{
  std::future<std::expected<double, Error>> fut;
};
}  // namespace

auto SDDPMethod::run_forward_pass_all_scenes(
    [[maybe_unused]] SDDPWorkPool& pool,
    const SolverOptions& opts,
    IterationIndex iteration_index) -> std::expected<ForwardPassOutcome, Error>
{
  const auto num_scenes = planning_lp().simulation().scene_count();

  m_current_pass_.store(SDDPPass::forward);
  m_scenes_done_.store(0);

  // The user-facing INFO dispatch banner is emitted lower down, after
  // the skip pass has computed how many scenes are terminal-skipped
  // this iteration.  Keep a DEBUG marker here for trace-level tailers
  // who want to see the function entry timestamp.
  SPDLOG_DEBUG("SDDP Forward [i{}]: starting forward dispatch ({} scene(s))",
               gtopt::uid_of(iteration_index),
               num_scenes);

  // Stall-stop guard for `forward_infeas_rollback` — see
  // an internal design note
  // §2.4. For every scene that failed last iteration (and had its cuts rolled
  // back), check whether the global stored-cut count has grown since the
  // failure.  If it has (peers contributed cuts via cut sharing or their own
  // backward pass), the scene retries this iter: clear the failure marker so
  // the post-pass hook below can flag a *new* failure if it happens again.  If
  // the global count has not grown, the scene is "stalled" — cuts that arrive
  // only from peers via share_cuts_for_phase aren't tracked in
  // m_cut_store_.scene_cuts (they live as LP rows + replay buffer
  // only), so the global cut count is the right proxy: if zero new
  // cuts have entered the cut store across every scene, no recovery
  // path exists for this stalled scene and we abort cleanly to
  // avoid an infinite-loop.
  // ── Pre-dispatch terminal-skip + restart hook ────────────────────────
  //
  // ``terminal`` is set after a configurable number of consecutive
  // iterations of structurally-infeasible failures (Chinneck filter
  // produces no useful fcut at the same (scene, phase) pair).  When
  // set, the scene's forward pass is skipped this iteration UNLESS
  // fresh cuts have arrived globally since the terminal declaration.
  // This is the cheap proxy for "the LP changed enough to maybe
  // unlock the previously infeasible phase":
  //   * cut_sharing == none: only the failed scene's own backward
  //     pass could change its master, but a terminal scene's backward
  //     never runs — so global growth here ALWAYS means peers added
  //     cuts (which don't help structurally, hence the skip stays
  //     useful in the steady-state).
  //   * cut_sharing != none: peer cuts ARE broadcast to this scene's
  //     master via ``share_cuts_for_phase`` — those cuts can in
  //     principle alter the trial state and unlock the structural
  //     infeasibility.  Restart triggers immediately on global growth
  //     so the scene gets a fresh attempt with the new cuts.
  //
  // ``skip_scene[i]`` controls both dispatch (we don't submit a task)
  // and result-collection (we synthesise an infeasible result).
  // Counts the skipped scenes for the headline log line.
  //
  // Inactive scenes (``"active": 0`` in the JSON) are not skipped
  // here because they have already been filtered out by
  // ``enumerate_active`` in ``simulation_lp.cpp::create_scene_array``
  // — they don't appear in ``m_scene_array_`` and therefore never
  // enter ``iota_range<SceneIndex>(0, num_scenes)``.  The bound
  // math sees only the active subset and the renormalised
  // probabilities (see
  // ``PlanningLP::renormalize_scenario_probabilities``) already
  // sum to 1.0 over that subset.
  std::vector<bool> skip_scene(num_scenes, false);
  std::ptrdiff_t n_skipped_terminal = 0;
  if (m_options_.forward_infeas_rollback) {
    // Under `cut_sharing != none`, peer cuts ARE broadcast to this
    // scene's master via `share_cuts_for_phase`, so the global
    // stored-cut count is a valid proxy for "did anything change in
    // this scene's LP since its last failure".
    //
    // Under `cut_sharing == none`, peer cuts are NOT broadcast — the
    // global count grows linearly with peer activity, but none of those
    // rows reach this scene's master.  Comparing against the global
    // count made the un-terminal trigger fire every iteration, causing
    // a 2-iter ping-pong between TERMINAL and un-terminal that wasted
    // ~7 s of forward-solve per cycle without any chance of success.
    // Compare against this scene's *own* cut store size instead:
    // that's the only delta that can change its master LP outcome
    // under `cut_sharing == none`, and it can only grow if the scene
    // itself solved a backward pass (which terminal-skip prevents),
    // so a TERMINAL-marked scene stays terminal until the run ends —
    // as it should.
    const bool peer_cuts_broadcast =
        m_options_.cut_sharing != CutSharingMode::none;
    const auto current_global_cuts = m_cut_store_.num_stored_cuts();
    const auto cut_count_for = [&](SceneIndex si) -> std::ptrdiff_t
    {
      return peer_cuts_broadcast ? current_global_cuts
                                 : std::ssize(m_cut_store_.at(si));
    };
    std::ptrdiff_t failed_last = 0;
    std::ptrdiff_t stalled = 0;
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      auto& rs = m_scene_retry_state_[si];

      // ── Terminal-skip restart trigger ──
      if (rs.terminal) {
        const auto snapshot =
            rs.global_cuts_at_last_failure.value_or(std::ptrdiff_t {0});
        const auto current = cut_count_for(si);
        if (current > snapshot) {
          SPDLOG_INFO(
              "SDDP Forward [i{} s{}]: un-terminal — {} new {} cut(s) since "
              "last failure (was at {}, now {}); retrying forward pass",
              gtopt::uid_of(iteration_index),
              uid_of(si),
              current - snapshot,
              peer_cuts_broadcast ? "global" : "own-scene",
              snapshot,
              current);
          rs.terminal = false;
          rs.consecutive_structural_failures = 0;
          rs.global_cuts_at_last_failure.reset();
        } else {
          skip_scene[si] = true;
          ++n_skipped_terminal;
        }
      }

      // ── Existing rollback stall-stop logic ──
      if (!rs.global_cuts_at_last_failure.has_value()) {
        continue;
      }
      ++failed_last;
      if (cut_count_for(si) > *rs.global_cuts_at_last_failure) {
        rs.global_cuts_at_last_failure.reset();  // scene retries
      } else {
        ++stalled;
      }
    }
    // Only abort if every failed-last-iter scene is *non-terminal* and
    // stalled.  Terminal scenes contribute to the skip count instead;
    // the abort path here is the original "no progress at all on any
    // scene" guard, which only fires when we still expect retries to
    // help.
    if (failed_last > 0 && stalled == failed_last && n_skipped_terminal == 0) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message =
              std::format("SDDP: {} scene(s) infeasible at iter {} and "
                          "zero new cuts since their last failure — no "
                          "recovery path (forward_infeas_rollback stall)",
                          stalled,
                          iteration_index),
      });
    }
    if (n_skipped_terminal > 0) {
      SPDLOG_DEBUG(
          "SDDP Forward [i{}]: skipping {} terminal-infeasible scene(s) "
          "(structurally infeasible, no new cuts since last failure)",
          gtopt::uid_of(iteration_index),
          n_skipped_terminal);
    }
  }

  // Rich INFO dispatch banner that mirrors the backward-pass one
  // (`SDDP Backward [iN]: dispatching K/N feasible scene(s) × P
  // phase(s) (cut_sharing=…, apertures=…)`).  Rolling the
  // terminal-skip count + cut_sharing/apertures flags into the same
  // line lets a user tailing the trace immediately see the workload
  // shape without scrolling for the matching backward banner.
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto active_scenes_this_iter =
      static_cast<std::ptrdiff_t>(num_scenes) - n_skipped_terminal;
  SPDLOG_INFO(
      "SDDP Forward [i{}]: dispatching {}/{} active scene(s) × {} phase(s) "
      "(cut_sharing={}, apertures={})",
      gtopt::uid_of(iteration_index),
      active_scenes_this_iter,
      num_scenes,
      num_phases,
      enum_name(m_options_.cut_sharing),
      apertures_label());

  const auto fwd_start = std::chrono::steady_clock::now();
  // Snapshot total stored cuts before the pass.  Forward passes only
  // install feasibility cuts (`store_cut(..., CutType::Feasibility, ...)`
  // at sddp_forward_pass.cpp), so the post-pass delta is exactly the
  // count of fcuts installed across all scenes this attempt.  Used by
  // the simulation retry loop to detect "no progress" attempts.
  const auto cuts_before_pass = m_cut_store_.num_stored_cuts();

  // ── shared_root_phase: solve phase 0 once, then dispatch the tails ─────
  //
  // Training only.  The leader (scene 0) solves phase 0 HERE, in the
  // calling thread, before any scene driver starts; every other scene
  // adopts its result (`adopt_shared_root_phase`) and all scenes are then
  // dispatched with the window p1..p(T-1).  Nobody waits on anybody inside
  // a pool or driver thread, so there is no deadlock to avoid.  When the
  // leader's phase 0 fails (or a scene cannot adopt) the affected scenes
  // run their full pass, phase 0 included, as with `off`.
  const auto p0 = PhaseIndex {0};
  std::vector<uint8_t> tail_only(static_cast<std::size_t>(num_scenes), 0);
  m_shared_root_pass_.store(false);
  if (m_shared_root_enabled_) {
    m_shared_root_lb_.assign(static_cast<std::size_t>(num_scenes),
                             std::nullopt);
  }
  if (m_shared_root_enabled_ && !m_in_simulation_.load() && !m_stateless_pass_
      && num_phases > 1 && !skip_scene[SceneIndex {0}]
      && shared_root_still_valid())
  {
    const auto leader = SceneIndex {0};
    m_shared_root_pass_.store(true);
    auto lead = forward_pass(leader,
                             opts,
                             iteration_index,
                             ForwardPhaseWindow {
                                 .first = p0,
                                 .last = p0,
                             });
    if (lead.has_value()) {
      tail_only[static_cast<std::size_t>(leader)] = 1;
      int adopted = 0;
      for (const auto si : iota_range<SceneIndex>(1, num_scenes)) {
        if (!skip_scene[si]
            && adopt_shared_root_phase(leader, si, iteration_index))
        {
          tail_only[static_cast<std::size_t>(si)] = 1;
          ++adopted;
        }
      }
      SPDLOG_INFO(
          "SDDP Forward [i{}]: phase 0 solved once (scene {}), adopted by {} "
          "scene(s)",
          gtopt::uid_of(iteration_index),
          uid_of(leader),
          adopted);
    } else {
      m_shared_root_pass_.store(false);
      SPDLOG_INFO(
          "SDDP Forward [i{}]: shared root: phase 0 of scene {} not solved "
          "({}); every scene solves its own phase 0 this iteration",
          gtopt::uid_of(iteration_index),
          uid_of(leader),
          lead.error().message);
    }
  }
  const auto tail_window = ForwardPhaseWindow {
      .first = PhaseIndex {1},
      .last = PhaseIndex {static_cast<Index>(num_phases) - 1},
  };

  std::vector<ForwardSceneFuture> futures;
  futures.reserve(num_scenes);

  // Forward-pass scene drivers run on the coordinator tier: one dedicated
  // thread per scene, each solving its 51 phases inline (sequential).  This
  // restores true num_scenes-wide parallelism without the shared solver
  // pool's burst-submit dispatch race.  See
  // an internal design note.
  CoordinatorPool coord {static_cast<std::size_t>(num_scenes)};

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    if (skip_scene[scene_index]) {
      // Terminal-skip: no driver spawned; the result-collection loop
      // below distinguishes this case via ``skip_scene[i]`` and
      // synthesises an infeasible outcome without calling ``.get()``
      // on the (default-constructed, invalid) future.
      futures.emplace_back();
      continue;
    }
    futures.push_back({
        .fut = coord.run_driver(
            [this,
             scene_index,
             iteration_index,
             &opts,
             tail = tail_only[static_cast<std::size_t>(scene_index)] != 0,
             tail_window]
            {
              return tail ? forward_pass(
                                scene_index, opts, iteration_index, tail_window)
                          : forward_pass(scene_index, opts, iteration_index);
            }),
    });
  }

  ForwardPassOutcome out;
  out.scene_upper_bounds.resize(num_scenes, 0.0);
  out.scene_feasible.resize(num_scenes, 1);
  StrongIndexVector<SceneIndex, uint8_t> cancelled_scene(
      static_cast<std::size_t>(num_scenes), 0);

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    // Terminal-skip path: scene was declared structurally infeasible
    // on a prior iteration and no fresh cuts have arrived since.  We
    // synthesise an infeasible result without solving any LP — the
    // future at this index is a default-constructed (invalid) one.
    if (skip_scene[scene_index]) {
      out.has_feasibility_issue = true;
      out.scene_feasible[scene_index] = 0;
      m_scenes_done_.fetch_add(1);
      continue;
    }

    auto fwd = futures[scene_index].fut.get();
    auto& rs = m_scene_retry_state_[scene_index];
    if (!fwd.has_value() && fwd.error().code == ErrorCode::Cancelled) {
      // Cooperative stop mid-pass: not an infeasibility.  Leave the
      // retry state alone and exempt the scene from the rollback hook
      // below (its cuts are valid — nothing failed).
      SPDLOG_DEBUG("SDDP Forward [i{} s{}]: {}",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   fwd.error().message);
      out.cancelled = true;
      out.scene_feasible[scene_index] = 0;
      cancelled_scene[scene_index] = 1;
      m_scenes_done_.fetch_add(1);
      continue;
    }
    if (!fwd.has_value()) {
      // DEBUG, not WARN: the per-(scene, phase) elastic-filter WARN
      // already emitted by `forward_pass` carries the same message.
      // The aggregated rollback summary in `run_backward_pass_*`
      // (`SDDP Forward [iN]: rolled back M cut row(s) across K
      // infeasible scene(s) [s1=8 s3=8 …]`) is the user-facing
      // signal; this DEBUG line preserves the per-scene tag for
      // post-mortem with `-T`/`spdlog::set_level(debug)`.
      SPDLOG_DEBUG("SDDP Forward [i{} s{}]: failed: {}",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   fwd.error().message);
      out.has_feasibility_issue = true;
      out.scene_feasible[scene_index] = 0;
      m_scenes_done_.fetch_add(1);

      // ── Terminal-skip detection ──
      // Match on the marker phrase emitted by ``forward_pass`` when
      // the Chinneck filter fails to produce any useful fcut.
      // Substring search is robust to the trailing context (LP file
      // saved markers etc.) and avoids leaking another error code
      // through the public API.
      const bool is_structural =
          fwd.error().message.contains(
              "elastic filter produced no feasibility cut")
          || fwd.error().message.contains("backtrack made no progress");
      if (is_structural) {
        ++rs.consecutive_structural_failures;
        const int threshold = m_options_.terminal_failure_threshold > 0
            ? m_options_.terminal_failure_threshold
            : 2;
        if (!rs.terminal && rs.consecutive_structural_failures >= threshold) {
          rs.terminal = true;
          SPDLOG_WARN(
              "SDDP Forward [i{} s{}]: marking TERMINAL after {} consecutive "
              "structural infeasibilities — will skip until new cuts arrive "
              "globally (current cut store size: {})",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              rs.consecutive_structural_failures,
              m_cut_store_.num_stored_cuts());
        }
      } else {
        // Non-structural failure (e.g. solver timeout, unrecoverable
        // numerical error): reset the counter so a single transient
        // event does not push the scene towards terminal.
        rs.consecutive_structural_failures = 0;
      }
      continue;
    }
    // Success path: forward pass solved through to the last phase.
    // Reset both the consecutive-structural counter (one good run
    // erases the terminal credit) and the terminal flag itself —
    // the scene is healthy.
    rs.consecutive_structural_failures = 0;
    rs.terminal = false;
    // Per-scene UB = Σ forward_objective.  The α-rebase constant c̄ is now
    // folded into the first-phase master LP's native objective offset at
    // boundary-cut load (see `SDDPMethod::initialize_solver`), so the
    // forward-pass sum already carries it through phase 0's `get_obj_value()`.
    // Adding `scene_alpha_offset()` here would double-count.
    out.scene_upper_bounds[scene_index] = *fwd;
    ++out.scenes_solved;
    m_scenes_done_.fetch_add(1);
  }

  // Per-scene rollback hook for `forward_infeas_rollback` — see
  // an internal design note
  // §2.3. For every scene S declared infeasible this iteration, drop every cut
  // S has accumulated in the global cut store (both forward-pass fcuts
  // installed during PLP-style backtrack chains and earlier backward-pass
  // optcuts).  Snapshot the global cut count *after* rollback so the next
  // iteration's stall-stop guard measures only new cuts contributed by peers.
  if (m_options_.forward_infeas_rollback) {
    std::ptrdiff_t total_rollback_rows = 0;
    int n_rolled_back = 0;
    // Build a per-scene breakdown for the user-facing log so a 10-
    // scene rollback shows exactly which scenes lost how many cut
    // rows.  Format: "s1=8 s3=8 s6=8 …"
    std::string per_scene_breakdown;
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      if (out.scene_feasible[scene_index] != 0
          || cancelled_scene[scene_index] != 0)
      {
        continue;
      }
      // state_repair (alias plp): feasibility cuts are
      // bound-consistent state-space constraints (slack caps = prev
      // state box), valid independently of the failed trajectory —
      // PLP keeps them for the whole run.  elastic_recursive: the
      // aggregated cuts are exact Benders feasibility cuts, likewise
      // valid regardless of the trajectory that produced them.
      // Exempt both from the rollback; only the trajectory's
      // optimality cuts are dropped.
      const bool keep_fcuts =
          m_options_.elastic_filter_mode == ElasticFilterMode::state_repair
          || m_options_.elastic_filter_mode
              == ElasticFilterMode::elastic_recursive;
      // `forward_infeas_rollback_scope = fcuts_only`: the optimality cuts
      // come from valid subproblem duals and stay valid whatever the
      // trajectory, so only the feasibility cuts are rolled back.
      const bool keep_optcuts =
          m_options_.forward_infeas_rollback_scope == RollbackScope::fcuts_only;
      const auto deleted = m_cut_store_.clear_scene_cuts(
          scene_index, planning_lp(), keep_fcuts, keep_optcuts);
      if (deleted > 0) {
        ++n_rolled_back;
        total_rollback_rows += deleted;
        if (!per_scene_breakdown.empty()) {
          per_scene_breakdown += ' ';
        }
        per_scene_breakdown +=
            std::format("s{}={}", uid_of(scene_index), deleted);
        // fcut debug log — cut-persistence decision: this scene's
        // accumulated cut rows were deleted (forward_infeas_rollback;
        // state_repair / elastic_recursive fcuts are exempt, see
        // `keep_fcuts` above).
        if (m_fcut_log_.enabled()) {
          m_fcut_log_.write(std::format("ROLLBACK iter={} scene={} rows={}",
                                        gtopt::uid_of(iteration_index),
                                        uid_of(scene_index),
                                        deleted));
        }
      }
      // Snapshot the cut count consumable by this scene's master at
      // failure time, so the next iter's restart trigger measures the
      // RIGHT delta (see the symmetric read site in
      // `run_forward_pass_all_scenes`'s skip-pass).  Under
      // `cut_sharing != none`, peer cuts ARE broadcast → snapshot the
      // global count.  Under `cut_sharing == none`, only this scene's
      // own backward cuts can change its master → snapshot its own
      // store size (which after `clear_scene_cuts` is 0).
      const bool peer_cuts_broadcast =
          m_options_.cut_sharing != CutSharingMode::none;
      m_scene_retry_state_[scene_index].global_cuts_at_last_failure =
          peer_cuts_broadcast ? m_cut_store_.num_stored_cuts()
                              : std::ssize(m_cut_store_.at(scene_index));
    }
    if (n_rolled_back > 0) {
      SPDLOG_INFO(
          "SDDP Forward [i{}]: rolled back {} cut row(s) across {} "
          "infeasible scene(s) [{}] (forward_infeas_rollback)",
          gtopt::uid_of(iteration_index),
          total_rollback_rows,
          n_rolled_back,
          per_scene_breakdown);
    }
  }

  out.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - fwd_start)
                      .count();

  // Post-pass cut count - pre-pass snapshot = fcuts installed this pass.
  // Non-negative because cuts are only added (never removed) during a
  // forward pass under the legacy path; under
  // `forward_infeas_rollback` the rollback hook above may also delete
  // cuts, in which case `cuts_after_pass < cuts_before_pass` is
  // possible — the `max(..., 0)` keeps `n_fcuts_installed` non-negative
  // (the field is consumed only by the simulation retry loop's
  // "no progress" check, where a negative delta should still register
  // as zero progress).
  const auto cuts_after_pass = m_cut_store_.num_stored_cuts();
  out.n_fcuts_installed = static_cast<int>(
      std::max<std::ptrdiff_t>(0, cuts_after_pass - cuts_before_pass));

  // Every driver has joined: later partial passes of this iteration
  // (aperture re-forward) are not shared-root tails.
  m_shared_root_pass_.store(false);
  m_current_pass_.store(SDDPPass::idle);

  // Only declare the run unrecoverably stuck when ZERO scenes survived AND
  // ZERO feasibility cuts were installed.  When fail-stop scenes installed
  // fcuts on predecessor phases (the documented "scene-level fail-stop"
  // path in sddp_forward_pass.cpp:528-558), those cuts persist in the
  // global cut store and can make the master produce different state
  // outputs in the next iteration.  Aborting here would discard them and
  // contradict the fail-stop design comment ("the next iteration restarts
  // every scene's forward pass from p1 with the freshly accumulated cuts").
  if (out.cancelled) {
    SPDLOG_INFO(
        "SDDP Forward [i{}]: stop requested mid-pass — {} scene(s) "
        "cancelled; iteration discarded (no backward pass, no rollback)",
        gtopt::uid_of(iteration_index),
        std::ranges::count(cancelled_scene, uint8_t {1}));
    return out;
  }

  if (out.scenes_solved == 0 && out.n_fcuts_installed == 0) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = "SDDP: all scenes infeasible in forward pass "
                   "and no recoverable feasibility cuts were installed",
    });
  }

  return out;
}

bool SDDPMethod::stateless_single_pass_applies() const
{
  // `train` / `stationary` keep the iterating behaviour;
  // `max_iterations = 0` is already a simulation-only run and keeps its
  // own semantics (no convergence claim, no status file).
  if (m_options_.stateless_mode != StatelessMode::automatic
      || m_options_.max_iterations <= 0)
  {
    return false;
  }
  // A level without its simulation pass (cascade intermediate level)
  // trains: the next level reads its bounds and cuts.
  if (m_options_.skip_simulation_pass) {
    return false;
  }
  // The single pass prices every phase on the scene's own data.  The
  // training's lower bound prices the later phases on the backward
  // distribution instead; they agree only when the backward sees what
  // the forward sees: no explicit aperture set or selection (the
  // synthetic per-scenario apertures carry the scene probabilities), no
  // dependent hydrology, persistent forward sampling, no cut sharing
  // across scenes and no user future-cost column.
  const auto& sim = planning_lp().simulation();
  if (m_options_.apertures_requested()) {
    const bool explicit_apertures = !sim.apertures().empty()
        || (m_options_.apertures.has_value() && !m_options_.apertures->empty())
        || m_options_.num_apertures.has_value()
        || std::ranges::any_of(sim.phases(),
                               [](const auto& phase)
                               { return !phase.apertures().empty(); });
    if (explicit_apertures) {
      return false;
    }
  }
  if (m_options_.dependent_hydrology_mode != DependentHydrologyMode::off
      && std::ranges::any_of(sim.phases(),
                             [](const auto& phase)
                             { return phase_has_dependent_hydrology(phase); }))
  {
    return false;
  }
  if (m_options_.forward_sampling != ForwardSamplingMode::persistent
      || (sim.scene_count() > 1
          && m_options_.cut_sharing != CutSharingMode::none)
      || active_user_alpha_uid(planning_lp()).has_value())
  {
    return false;
  }
  return no_state_links_and_no_cuts();
}

bool SDDPMethod::stateless_gap_stop_applies() const
{
  return m_options_.stateless_mode != StatelessMode::stationary
      && no_state_links_and_no_cuts();
}

bool SDDPMethod::no_state_links_and_no_cuts() const
{
  // Any cut in the store or loaded as boundary cuts (hot start, inherited
  // cascade cuts, an intra-level checkpoint, boundary cuts) is a
  // future-cost claim of the run: keep the training so its bounds stay
  // those of the cuts.
  if (num_stored_cuts() > 0 || m_boundary_cuts_loaded_) {
    return false;
  }
  // A resumed level (iterations done before this run, `iteration_cap_base`
  // behind the start index) continues a training: never shortcut it.
  if (m_options_.iteration_cap_base.has_value()
      && m_iteration_offset_ != *m_options_.iteration_cap_base)
  {
    return false;
  }
  // A single state link anywhere (any scene, any phase; fixed state
  // columns included) couples two phases: train.
  return no_state_links();
}

bool SDDPMethod::no_state_links() const
{
  return !m_scene_phase_states_.empty()
      && std::ranges::none_of(m_scene_phase_states_,
                              [](const auto& scene_states)
                              {
                                return std::ranges::any_of(
                                    scene_states,
                                    [](const auto& state)
                                    { return !state.outgoing_links.empty(); });
                              });
}

auto SDDPMethod::run_stateless_pass(const SolverOptions& opts,
                                    IterationIndex iteration_index)
    -> std::expected<ForwardPassOutcome, Error>
{
  const auto num_scenes = planning_lp().simulation().scene_count();
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto num_cells = static_cast<std::size_t>(num_scenes)
      * static_cast<std::size_t>(num_phases);

  m_current_pass_.store(SDDPPass::forward);
  m_scenes_done_.store(0);

  // Driver threads pull cells from a shared counter.  Their number is
  // bounded by the physical cores: each driver keeps at most one cell's
  // backend live (`forward_pass` releases it after the solve under
  // low_memory), and the solves themselves go through the solver pool,
  // which applies its CPU and memory throttles.
  const auto num_drivers = std::min<std::size_t>(
      num_cells, std::max<std::size_t>(1, physical_concurrency()));
  SPDLOG_INFO(
      "{}: stateless pass — {} scene(s) x {} phase(s) solved "
      "independently, then each phase with a successor once more with its "
      "constant future cost ({} driver(s))",
      sddp_log("Sim", gtopt::uid_of(iteration_index)),
      num_scenes,
      num_phases,
      num_drivers);

  const auto fwd_start = std::chrono::steady_clock::now();
  const auto np = static_cast<std::size_t>(num_phases);
  // One slot per cell: the error of a cell that did not solve.
  std::vector<std::optional<Error>> cell_error(num_cells);
  // Round 2 only: the constant future-cost cut installed on the cell just
  // before its re-solve (on the driver that solves it, so at most one
  // backend per driver is live under low_memory).
  std::vector<std::optional<SparseRow>> cell_cut(num_cells);
  const auto ceps = m_options_.cut_coeff_eps;
  // Solve the listed cells, each on its own (window = one phase), in
  // parallel on `num_drivers` driver threads.
  const auto solve_cells = [&](std::span<const std::size_t> cells)
  {
    std::atomic<std::size_t> next {0};
    const auto drive = [&]
    {
      for (auto k = next.fetch_add(1); k < cells.size(); k = next.fetch_add(1))
      {
        const auto cell = cells[k];
        const auto scene_index = SceneIndex {static_cast<Index>(cell / np)};
        const auto phase_index = PhaseIndex {static_cast<Index>(cell % np)};
        if (const auto& cut = cell_cut[cell]; cut.has_value()) {
          // Installed (and recorded for the low-memory replay), not
          // stored: the run writes no cut file, as before.
          planning_lp().system(scene_index, phase_index).ensure_lp_built();
          std::ignore = gtopt::add_cut_row(planning_lp(),
                                           scene_index,
                                           phase_index,
                                           CutType::Optimality,
                                           *cut,
                                           ceps);
        }
        auto res = forward_pass(scene_index,
                                opts,
                                iteration_index,
                                ForwardPhaseWindow {
                                    .first = phase_index,
                                    .last = phase_index,
                                });
        if (!res.has_value()) {
          cell_error[cell] = std::move(res.error());
        }
      }
    };
    const auto drivers = std::min(num_drivers, cells.size());
    CoordinatorPool coord {drivers};
    std::vector<std::future<void>> futures;
    futures.reserve(drivers);
    for (std::size_t i = 0; i < drivers; ++i) {
      futures.push_back(coord.run_driver(drive));
    }
    get_all_futures(futures);
  };

  // ── Round 1: every cell once, α at its bootstrap pin 0 ──
  {
    std::vector<std::size_t> all_cells(num_cells);
    std::ranges::iota(all_cells, std::size_t {0});
    solve_cells(all_cells);
  }

  // ── Round 2: the future cost of every phase ──
  // The phases are independent, so phase p's cost-to-go is the constant
  // Σ_{q>p} z_q.  A trained run reaches exactly that through its
  // constant cuts `α_p ≥ Σ_{q>p} z_q`; install the same rows and
  // re-solve the phases that carry an α, so the
  // phase solutions (α, and the phase objective the solution file
  // reports, e.g. the first phase's = the scene's total cost) are those
  // of a trained run.  Only scenes whose phases all solved.
  {
    const auto& sim = planning_lp().simulation();
    const auto scale_obj = planning_lp().options().scale_objective();
    std::vector<std::size_t> resolve;
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      const auto first_cell = to_size(scene_index) * np;
      if (std::ranges::any_of(std::span {cell_error}.subspan(first_cell, np),
                              [](const auto& err) { return err.has_value(); }))
      {
        continue;
      }
      const auto& phase_states = m_scene_phase_states_[scene_index];
      double future = 0.0;
      bool interior = false;
      for (Index q = num_phases - 1; q > 0; --q) {
        const auto& target = phase_states[PhaseIndex {q}];
        future += target.forward_full_obj_physical;
        interior = interior || target.forward_interior;
        const auto prev_phase_index = PhaseIndex {q - 1};
        const auto* alpha_svar = find_source_alpha_state_var(
            sim, m_options_, scene_index, prev_phase_index);
        if (alpha_svar == nullptr) {
          continue;
        }
        auto cut = build_benders_cut_physical(
            alpha_svar->col(),
            phase_states[prev_phase_index].outgoing_links,
            guarded_cut_intercept(future, interior),
            scale_obj,
            ceps);
        sddp_scut_tag.apply_to(cut);
        cut.variable_uid = uid_of(prev_phase_index);
        cut.context = make_iteration_context(uid_of(scene_index),
                                             uid_of(PhaseIndex {q}),
                                             gtopt::uid_of(iteration_index),
                                             0);
        const auto cell = first_cell + to_size(prev_phase_index);
        cell_cut[cell] = std::move(cut);
        resolve.push_back(cell);
      }
    }
    if (!resolve.empty()) {
      solve_cells(resolve);
    }
  }

  ForwardPassOutcome out;
  out.scene_upper_bounds.resize(num_scenes, 0.0);
  out.scene_feasible.resize(num_scenes, 1);
  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    const auto& phase_states = m_scene_phase_states_[scene_index];
    double scene_cost = 0.0;
    bool solved = true;
    for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
      const auto cell =
          (to_size(scene_index) * static_cast<std::size_t>(num_phases))
          + to_size(phase_index);
      if (const auto& err = cell_error[cell]; err.has_value()) {
        solved = false;
        if (err->code == ErrorCode::Cancelled) {
          out.cancelled = true;
        } else {
          SPDLOG_DEBUG("{}: failed: {}",
                       sddp_log("Sim",
                                gtopt::uid_of(iteration_index),
                                uid_of(scene_index),
                                uid_of(phase_index)),
                       err->message);
        }
        continue;
      }
      scene_cost += phase_states[phase_index].forward_objective;
    }
    m_scenes_done_.fetch_add(1);
    if (!solved) {
      out.has_feasibility_issue = true;
      out.scene_feasible[scene_index] = 0;
      continue;
    }
    out.scene_upper_bounds[scene_index] = scene_cost;
    ++out.scenes_solved;
    SPDLOG_INFO(
        "{}: done, opex={}",
        sddp_log("Sim", gtopt::uid_of(iteration_index), uid_of(scene_index)),
        format_si(scene_cost));
  }
  out.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - fwd_start)
                      .count();
  m_current_pass_.store(SDDPPass::idle);

  if (!out.cancelled && out.scenes_solved == 0) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = "SDDP: stateless pass: every scene has a phase that did "
                   "not solve to optimality",
    });
  }
  return out;
}

}  // namespace gtopt
