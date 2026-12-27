/**
 * @file      sddp_method.hpp
 * @brief     SDDP (Stochastic Dual Dynamic Programming) method for multi-phase
 *            planning problems with state variable coupling
 * @date      2026-03-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements a forward/backward iterative decomposition similar to the PLP
 * SDDP methodology.  Each gtopt-phase corresponds to a PLP-stage and is
 * solved as an independent LP subproblem.  State variables (reservoir
 * volumes, capacity expansion variables, and future irrigation rights)
 * link consecutive phases:
 *
 *   efin[t] → eini[t+1]   (reservoir volume)
 *   capainst[t] → capainst_ini[t+1]  (installed capacity)
 *
 * The solver uses the existing `SimulationLP::state_variables()` map to
 * discover all state-variable linkages generically, without hard-coding
 * any specific component type.
 *
 * **Forward pass** – phases are solved in order; state variable values
 *   propagate from source columns in phase t to dependent columns in
 *   phase t+1.
 *
 * **Backward pass** – starting from the last phase and walking back to
 *   phase 1, the solver generates a Benders optimality cut at each
 *   step from the reduced costs of the dependent state variables and
 *   adds it to the previous phase's LP.  Every non-last phase
 *   receives exactly one optimality cut per backward iteration (cuts
 *   land on phases 0..T-2; phase T-1 produces no outgoing cut).
 *
 *   The backward pass contains **no elastic branch and installs no
 *   feasibility cuts**.  Forward-pass infeasibility is handled at
 *   forward-pass time (`sddp_forward_pass.cpp`): when the original
 *   LP at phase k is infeasible at the trial state, the elastic
 *   filter (Chinneck Phase-1) runs on a clone, emits a feasibility
 *   cut on phase k-1, and returns the clone's solution.  The
 *   backward pass then treats phase k's cached solution as trial
 *   data and builds a standard optimality cut on phase k-1.
 *
 * **Multi-scene support** – each scene is an independent trajectory (like
 *   a PLP scenario).  Scenes are solved in parallel via the work pool.
 *
 * **Cut sharing** – optimality cuts generated in one scene can be shared
 *   with other scenes at the same phase level.  Three modes are supported:
 *   - None:     cuts stay in their originating scene (default)
 *   - Expected: an average cut across scenes is computed and added to all
 *   - Max:      all cuts from all scenes are added to all scenes
 *
 * **Cut persistence** – cuts can be saved to and loaded from JSON files
 *   for hot-start capability.
 *
 * The solver iterates until the gap between the upper bound (forward-pass
 * cost) and the lower bound (with future-cost approximation) falls below
 * a configurable tolerance, or a maximum iteration count is reached.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/aperture.hpp>
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/error.hpp>
#include <gtopt/fcut_log.hpp>
#include <gtopt/iteration_lp.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_cut_sign_check.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_cut_transfer.hpp>
#include <gtopt/sddp_failure_dump.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/sddp_scene_tracker.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_tier.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/std_compat.hpp>

namespace gtopt
{

class CutSealKey;

/// The SDDP pass a method is in (status file `current_pass`, SIGUSR2).
/// The integer values are the published `current_pass` codes.
enum class SDDPPass : std::uint8_t
{
  idle = 0,  ///< between passes
  forward = 1,
  backward = 2,
};

inline constexpr auto sddp_pass_entries = std::to_array<EnumEntry<SDDPPass>>({
    {.name = "between passes", .value = SDDPPass::idle},
    {.name = "forward", .value = SDDPPass::forward},
    {.name = "backward", .value = SDDPPass::backward},
});

[[nodiscard]] constexpr auto enum_entries(SDDPPass /*tag*/) noexcept
{
  return std::span {sddp_pass_entries};
}

// Types (SDDPOptions, SDDPIterationResult, PhaseStateInfo,
// ForwardPassOutcome, BackwardPassOutcome, SDDPIterationCallback,
// sddp_file, compute_scene_weights, compute_convergence_gap,
// parse_cut_sharing_mode, parse_elastic_filter_mode) are provided by
// <gtopt/sddp_types.hpp> — included above.

// ─── SDDPMethod ─────────────────────────────────────────────────────────────

/**
 * @brief Refuse SDDP options that cannot honour a nonanticipative merge.
 *
 * A `nonanticipative: true` DecisionVariable folds the scenes into ONE LP
 * scene (`SimulationLP::scene_merge()`).  The SDDP machinery that assumes
 * one LP per ORIGINAL scene, or one scenario per state column, would give
 * a silently wrong answer on that scene, so it is a hard error instead:
 *  - active backward apertures (`aperture_array`, `apertures`,
 *    `num_apertures` …) — the aperture pass perturbs only the scene's
 *    first scenario;
 *  - `cut_sharing_mode = markov` — one Markov state per original scene;
 *  - boundary cuts (`boundary_cuts_file`) — they are assigned by scene,
 *    and the merged LP has a single scene;
 *  - loading cuts from a file (`cuts_input_file`, `cut_recovery_mode`
 *    under `--recover`) — cut files identify a state coefficient by
 *    (class, variable, uid) without the scenario, so they cannot address
 *    the per-scenario state columns of a merged scene.
 *
 * @return nullopt when there is no merge or nothing conflicts; otherwise an
 *         `InvalidInput` Error naming the decision variable and the option.
 */
[[nodiscard]] auto validate_nonanticipative_sddp(const SimulationLP& sim,
                                                 const SDDPOptions& opts)
    -> std::optional<Error>;

/// Error returned when cuts are loaded from a file into a merged scene
/// (nullopt when the simulation has no nonanticipative merge).
[[nodiscard]] auto nonanticipative_cut_load_error(const SimulationLP& sim,
                                                  std::string_view what)
    -> std::optional<Error>;

/// Checks of a scene that holds several scenarios (without a
/// nonanticipative merge).  One LP then carries the states of all of them:
/// the deterministic backward pass and the boundary cuts (one future cost
/// per scenario) are exact, but the aperture pass redraws the FIRST
/// scenario of the scene only.  Active apertures give an `InvalidInput`
/// Error when the run also loads boundary cuts, and a warning otherwise.
[[nodiscard]] auto validate_multi_scenario_sddp(const SimulationLP& sim,
                                                const SDDPOptions& opts)
    -> std::optional<Error>;

/// Error returned when SDDP cuts are loaded from a file into scenes with
/// one state column PER SCENARIO (`find_per_scenario_state_scene`): the
/// file names a state without its scenario, so the whole cut would go to
/// the first scenario.  nullopt when every state has one column per scene.
/// Boundary cuts are not concerned: they price one end state each.
[[nodiscard]] auto multi_scenario_cut_load_error(const SimulationLP& sim,
                                                 std::string_view what)
    -> std::optional<Error>;

/// The same Error for the `cuts_input_file` of @p opts.  nullopt when it is
/// not set or not read (`recovery_mode = none`).
[[nodiscard]] auto multi_scenario_hot_start_error(const SimulationLP& sim,
                                                  const SDDPOptions& opts)
    -> std::optional<Error>;

/// Phase window of a partial forward pass (`SDDPMethod::forward_pass`):
/// phases `first`..`last` (inclusive) are re-solved from the trial state
/// that phase `first - 1` left.  Used by the aperture re-forward of
/// `aperture_infeasibility = feasibility_cut_reforward` (PLP `fasedual`
/// steps "Fase dual reducida" / full re-forward).  PLP-style elastic
/// backtracking may still step below `first`.
struct ForwardPhaseWindow
{
  PhaseIndex first {};
  PhaseIndex last {};
};

/**
 * @class SDDPMethod
 * @brief Iterative SDDP solver for multi-phase power system planning
 *
 * Wraps a `PlanningLP` and adds Benders decomposition on top of the
 * per-phase LP subproblems.  Handles reservoir volumes, capacity
 * expansion variables, and future state-variable types generically.
 *
 * Supports multiple scenes (solved in parallel), optimality cut sharing
 * between scenes, iterative feasibility backpropagation, and cut
 * persistence for hot-start.
 *
 * ## API for external monitoring / GUI integration
 *
 * The solver exposes a rich API that enables GUI or monitoring tools to
 * observe the iterative process and control execution:
 *
 * - **Callback**: register an `SDDPIterationCallback` via
 *   `set_iteration_callback()`.  It is invoked after every iteration with
 *   the full `SDDPIterationResult`.  Return `true` from the callback to
 *   request a stop.
 * - **Programmatic stop**: call `request_stop()` from any thread; the
 *   solver checks this flag at the start of each iteration and exits
 *   gracefully, saving all accumulated cuts.
 * - **Live query**: call `current_iteration()`, `current_gap()`,
 *   `current_lower_bound()`, `current_upper_bound()` at any time (they
 *   are atomic and thread-safe) to poll the solver's convergence state.
 * - **Sentinel file**: same as PLP's `userstop` — check for a sentinel
 *   file on disk.
 *
 * @code{.cpp}
 * SDDPMethod sddp(planning_lp, SDDPOptions{.max_iterations = 100});
 *
 * // Register a callback that prints progress and stops at gap < 1e-6
 * sddp.set_iteration_callback([](const SDDPIterationResult& r) {
 *     fmt::print("iter {} gap={:.6f}\n", r.iteration, r.gap);
 *     return r.gap < 1e-6;  // true → stop
 * });
 *
 * // Start solving (blocks until done / stopped)
 * auto results = sddp.solve();
 *
 * // Or stop programmatically from another thread:
 * sddp.request_stop();
 * @endcode
 */
/// The trial state of @p links (physical value and source bounds), as
/// written to the aperture-failure and infeasibility-loop sidecars.
[[nodiscard]] auto aperture_trial_state(std::span<const StateVarLink> links)
    -> std::vector<LoopStateValue>;

/// Scenario-indexed input data that the forward re-draw
/// (`forward_sampling_mode = resampled | apertures`) does NOT rewrite but
/// that differs between the scenes' realizations (each scene's first
/// scenario, the realization convention of `apply_sampled_realization`).
/// The re-draw only rewrites the `HasUpdateAperture` elements (Flow
/// discharge and the generator / demand / capacity profiles); every other
/// per-scenario field keeps the solving scene's own value, so a drawn
/// realization is a hybrid of r's hydrology and s's other data.  Scans the
/// inline `[scenario][stage][block]` arrays of `Generator.gcost`,
/// `LineCommitment.status_cost` and the DLR critical-span weather /
/// ratings; file-backed schedules are not read (not cheap at start-up).
/// @return one "Class 'name' field" label per differing field.
[[nodiscard]] auto forward_draw_unrewritten_data(const PlanningLP& planning_lp)
    -> std::vector<std::string>;

class SDDPMethod
{
public:
  /// Aggregate per-iteration metrics exposed via the live-query API.
  ///
  /// Replaces five separate `std::atomic<T>` members with a single
  /// `std::atomic<std::shared_ptr<LiveMetrics>>` snapshot pointer so
  /// that cross-thread readers always observe a *coherent* set of
  /// `(iteration, gap, lower_bound, upper_bound, converged)` — no torn
  /// reads where iteration is from step N and gap is from step N+1.
  ///
  /// The writer (the main SDDP iteration thread) allocates a fresh
  /// `std::shared_ptr<LiveMetrics>` at the end of each iteration and
  /// publishes it with `std::memory_order_release`; readers acquire
  /// via `std::memory_order_acquire`.  Allocation rate is a few per
  /// second — negligible compared to the solve itself.
  struct LiveMetrics
  {
    IterationIndex iteration {0};
    double gap {1.0};
    double lower_bound {0.0};
    double upper_bound {0.0};
    bool converged {false};
  };

  explicit SDDPMethod(PlanningLP& planning_lp, SDDPOptions opts = {}) noexcept;

  /// Run the SDDP iterative solve
  [[nodiscard]] auto solve(const SolverOptions& lp_opts = {})
      -> std::expected<std::vector<SDDPIterationResult>, Error>;

  /// Ensure the solver is initialized (alpha variables, state links, etc.).
  /// Safe to call multiple times (guarded by m_initialized_ flag).
  /// Call before loading external cuts that reference alpha columns.
  [[nodiscard]] auto ensure_initialized() -> std::expected<void, Error>
  {
    return initialize_solver();
  }

  // ── Iteration callback / observer ──

  /// Register a callback invoked after each iteration.
  /// If the callback returns `true`, the solver stops after that iteration.
  void set_iteration_callback(SDDPIterationCallback cb) noexcept
  {
    m_iteration_callback_ = std::move(cb);
  }

  /// Observer invoked at the head of every forward-pass phase, right
  /// before the cooperative stop check (scene, phase).  Set it before
  /// `solve()`; it runs on pool worker threads, so it must be
  /// thread-safe.  Used to inject a stop at a deterministic point
  /// mid-pass (tests) and for lightweight progress probes.
  using ForwardPhaseObserver = std::function<void(SceneIndex, PhaseIndex)>;
  void set_forward_phase_observer(ForwardPhaseObserver cb) noexcept
  {
    m_forward_phase_observer_ = std::move(cb);
  }

  /// Whether the forward sampling (`resampled` / `apertures`) re-draws
  /// @p phase_index.  Phase 0 never is: the scene-driver's own data IS
  /// the initial draw.  `apply_forward_sampling` and the shared-root check
  /// (`init_shared_root_phase`, which needs phase 0 on each scene's own
  /// data) both read this rule.
  [[nodiscard]] static constexpr bool forward_sampling_draws_phase(
      PhaseIndex phase_index) noexcept
  {
    return phase_index != PhaseIndex {0};
  }

  /// `sddp_options.shared_root_phase = auto` passed its start-up check:
  /// training forward passes solve phase 0 in the first scene only (it
  /// may still fall back per iteration, see `shared_root_pass_active`).
  [[nodiscard]] bool shared_root_enabled() const noexcept
  {
    return m_shared_root_enabled_;
  }
  /// Number of (scene, iteration) pairs whose phase 0 was adopted from
  /// the leader scene instead of solved (`shared_root_phase = auto`).
  [[nodiscard]] std::size_t shared_root_adoptions() const noexcept
  {
    return m_shared_root_adoptions_.load(std::memory_order_relaxed);
  }

  /// Observer invoked right after a forward-pass cell was solved to
  /// optimality and its state values were captured (scene, phase), while
  /// the cell's LP still holds the coefficients and bounds that solve
  /// used.  A cell re-solved in the same pass (feasibility-cut retries)
  /// fires again.  Runs on pool worker threads (one scene per thread; in
  /// the stateless single pass one cell per thread), so it must be
  /// thread-safe across scenes and phases.  Used by the cut-validity
  /// oracle to snapshot the LP the forward pass actually solved.
  using ForwardSolvedObserver = std::function<void(SceneIndex, PhaseIndex)>;
  void set_forward_solved_observer(ForwardSolvedObserver cb) noexcept
  {
    m_forward_solved_observer_ = std::move(cb);
  }

  /// Test hook: called after every forward-pass solve (scene, phase,
  /// iteration); when it returns true the solve is reported infeasible
  /// (status 2) whatever the solver said — the verdict of a solver that
  /// flags a feasible LP infeasible numerically.  The phase then takes
  /// the elastic path (NUMERICAL_ACCEPT when its repair is within the
  /// tolerance floor).  Runs on pool worker threads.
  using ForwardInfeasibilityInjector =
      std::function<bool(SceneIndex, PhaseIndex, IterationIndex)>;
  void set_forward_infeasibility_injector(
      ForwardInfeasibilityInjector cb) noexcept
  {
    m_forward_infeasibility_injector_ = std::move(cb);
  }

  // ── Programmatic stop (thread-safe) ──

  /// Request the solver to stop gracefully after the current iteration.
  /// Thread-safe — may be called from any thread.
  void request_stop() noexcept { m_stop_requested_.store(true); }

  /// Clear a previous stop request (e.g., before re-running solve()).
  void clear_stop() noexcept { m_stop_requested_.store(false); }

  /// Check whether a stop has been requested.
  [[nodiscard]] bool is_stop_requested() const noexcept
  {
    return m_stop_requested_.load();
  }

  // ── α (future-cost) bookkeeping ──

  /// Release α's bootstrap pin at (scene, phase) so a subsequently-
  /// installed Benders (or boundary) cut can represent arbitrary
  /// future-cost values without being artificially clipped by the
  /// initial `lowb = uppb = 0` equality.  Idempotent.  Called
  /// automatically before every `add_row(alpha_cut)` on the source
  /// phase (backward pass, feasibility pass, aperture pass) and on
  /// the last phase when the first boundary cut is installed.
  /// Exposed publicly for characterisation tests and for external
  /// callers that install cuts on α directly.
  ///
  /// Both bounds are released: `lowb ← -DblMax`, `uppb ← +DblMax`.
  /// Under `low_memory = compress` the update is mirrored
  /// into the `m_dynamic_cols_` entry via `update_dynamic_col_bounds`
  /// so `apply_post_load_replay` preserves the freed bounds across a
  /// release+reload cycle.  Under `LowMemoryMode::off` only the live
  /// backend is modified — there is no snapshot to re-sync.
  void bound_alpha(SceneIndex scene_index, PhaseIndex phase_index);

  // ── Live query (thread-safe, atomic-shared_ptr reads) ──
  //
  // All five per-iteration metrics (iteration, gap, lower_bound,
  // upper_bound, converged) read from the same `LiveMetrics` snapshot
  // so callers observing multiple fields see a coherent view of the
  // solver's state at one point in time.

  /// Current iteration number (0 before first iteration completes)
  [[nodiscard]] IterationIndex current_iteration() const noexcept
  {
    return live_metrics_()->iteration;
  }

  /// Current relative convergence gap
  [[nodiscard]] double current_gap() const noexcept
  {
    return live_metrics_()->gap;
  }

  /// Current lower bound (phase-0 objective including α)
  [[nodiscard]] double current_lower_bound() const noexcept
  {
    return live_metrics_()->lower_bound;
  }

  /// Current upper bound (sum of actual phase costs)
  [[nodiscard]] double current_upper_bound() const noexcept
  {
    return live_metrics_()->upper_bound;
  }

  /// Whether the solver has converged
  [[nodiscard]] bool has_converged() const noexcept
  {
    return live_metrics_()->converged;
  }

  /// Current iteration-index offset.  Starts at 0 and advances past
  /// the last iteration executed at the end of each `solve()` call
  /// so re-entering `solve()` on the same instance keeps each cut's
  /// `IterationContext` disjoint from those already installed.  Also
  /// bumped by hot-start cut loaders to start past the max iteration
  /// found in the loaded file (see `initialize_solver`).
  [[nodiscard]] IterationIndex iteration_offset() const noexcept
  {
    return m_iteration_offset_;
  }

  /// One past the last training iteration index of the next `solve()`:
  /// `max_iterations` counted from `iteration_cap_base` when set (a
  /// resumed cascade level: its earlier iterations count against the
  /// cap), else from the current offset.  Never below the offset, so
  /// `[iteration_offset(), training_iteration_end())` is the (possibly
  /// empty) range of training iterations left.
  [[nodiscard]] IterationIndex training_iteration_end() const
  {
    const auto base =
        m_options_.iteration_cap_base.value_or(m_iteration_offset_);
    return std::max(m_iteration_offset_,
                    next(base, std::max(0, m_options_.max_iterations)));
  }

  /// Ratchet ``m_iteration_offset_`` forward to *value*.  Used by
  /// :class:`CascadePlanningMethod` between the forget-pass and the
  /// re-solve so phase-2 doesn't restart its iter counter at the
  /// phase-1 offset (which otherwise produces duplicate iter numbers
  /// in the per-iter log — observed as "iter 20" appearing twice at
  /// the first iter of every cascade level that ran a forget pass).
  /// ``std::max`` semantics: never moves the offset backwards.
  void bump_iteration_offset(IterationIndex value) noexcept
  {
    m_iteration_offset_ = std::max(m_iteration_offset_, value);
  }

  /// A single (UB, LB) pair from one prior cascade iter, used as
  /// an element of the cross-level Δgap seed array.
  using PriorIterBounds = SDDPPriorIterBounds;

  /// Seed the stationary Δgap lookback with the prior cascade
  /// level's recent iter history.
  ///
  /// At construction the per-level ``results`` history is empty, so
  /// ``finalize_iteration_result`` falls back to the 1.0 sentinel for
  /// ``ir.gap_change`` on iter 1 (no lookback available).  When this
  /// solver is the second-or-later level of a :class:`CascadePlanning
  /// Method`, the previous level's last few iter bounds are a
  /// meaningful reference — the cuts and policy state have been
  /// inherited, so iter 1's Δgap should measure the cross-level UB
  /// delta against the prior level's tail (windowed) rather than a
  /// sentinel.
  ///
  /// **Array, not a single point**: ``stationary_window=N`` means the
  /// gap_change lookback compares ``results[size-1]`` against
  /// ``results[size-N]``.  At iter 1 of a new level the in-level
  /// ``results`` has size 0 / 1 / 2 — short of any window > 1.  Pass
  /// the LAST ``N`` (or more — STATIONARY_SEED_DEPTH below caps the
  /// max we'll consume) entries of the previous level so the new
  /// level's first ``N-1`` iters can still pull a windowed reference
  /// from the seed, ordered OLDEST-FIRST (the last element is the
  /// previous level's most-recent iter).
  ///
  /// ``finalize_iteration_result`` (sync) and the async equivalent
  /// at ``sddp_iteration.cpp:1846`` walk a combined index over
  /// ``[seed... | results...]`` to resolve the lookback target.
  ///
  /// **Window scope** (``SDDPOptions::stationary_window_scope``):
  /// under ``cumulative`` (default) the seeded pairs count toward the
  /// ``stationary_window`` minimum and the best-UB signal compares the
  /// level's own best UB with the best seeded UB up to ``i − w``
  /// (two-sided, ``ub_best_signal``), so a level that inherits a stable
  /// policy may stop before ``stationary_window`` iterations of its own.
  /// Under ``level`` the seed only feeds ΔUB / ΔLB and a stop needs
  /// ``stationary_window`` iterations of the level's own with cuts.
  /// Either way ``min_iterations`` applies; the UB-LB gap is not a
  /// criterion (the best UB of a level whose model differs from the
  /// seeded one moves away from the seeded best UB, which the two-sided
  /// best-UB signal reads as not stationary).
  void seed_prior_bounds(std::vector<PriorIterBounds> history) noexcept
  {
    m_seed_prior_history_ = std::move(history);
  }

  /// Read the carried prior history (empty when no seed is installed
  /// — typical for L0 or for plain-SDDP runs).
  [[nodiscard]] auto seed_prior_bounds() const noexcept
      -> const std::vector<PriorIterBounds>&
  {
    return m_seed_prior_history_;
  }

  /// Max number of prior-level iter results the cascade orchestrator
  /// should pass into :func:`seed_prior_bounds`.  Chosen to cover any
  /// realistic ``stationary_window`` (current max in use is 4 for L0
  /// warmup; cascade L1+ use window ≤ 3).  Bigger is harmless — the
  /// gap_change calc only consumes ``min(window, seed.size() +
  /// results.size())`` entries — but keeps the per-cascade-transition
  /// memory footprint trivially small.
  static constexpr std::size_t STATIONARY_SEED_DEPTH = 8;

  /// Current pass code: 0=idle, 1=forward, 2=backward (`SDDPPass`).
  [[nodiscard]] int current_pass() const noexcept
  {
    return std::to_underlying(m_current_pass_.load());
  }

  /// Number of scenes completed in the current pass
  [[nodiscard]] int scenes_done() const noexcept
  {
    return m_scenes_done_.load();
  }

  // ── Data accessors (valid after at least one iteration) ──

  /// Per-phase state for a given scene
  [[nodiscard]] constexpr auto& phase_states(
      SceneIndex scene_index) const noexcept
  {
    return m_scene_phase_states_[scene_index];
  }

  /// Legacy accessor for scene 0 (backward compatibility)
  [[nodiscard]] constexpr auto& phase_states() const noexcept
  {
    return m_scene_phase_states_[first_scene_index()];
  }

  /// Full scene-phase states (valid after ensure_initialized()).
  [[nodiscard]] constexpr auto& all_scene_phase_states() const noexcept
  {
    return m_scene_phase_states_;
  }

  /// Cut sign check (`cut_sign_check`) totals of the last `solve()`:
  /// every optimality cut its backward passes stored, classified by the
  /// sign of d(alpha)/d(state) on the volume-like states.  Empty when the
  /// check is off.
  [[nodiscard]] const CutSignReport& cut_sign_report() const noexcept
  {
    return m_cut_sign_total_;
  }

  /// The SDDP-owned items of the resident-memory breakdown: the saved
  /// warm-start bases of every cell (as held, and as plain `Basis`) and
  /// the aperture data cache.
  [[nodiscard]] PlanningLP::LpMemoryExtras memory_extras() const noexcept;

  /// `PlanningLP::log_lp_memory_breakdown` with `memory_extras()`
  /// (`GTOPT_LOG_LP_MEMORY` only).
  void log_memory_breakdown(std::string_view label) const;

  /// Per-scene α-rebase offset c̄ (zero when not opted in via
  /// `SDDPOptions::boundary_cuts_mean_shift`).  The offset is now folded into
  /// the first-phase master LP's NATIVE objective offset at boundary-cut load
  /// (`initialize_solver`), so `get_obj_value()` — and by extension UB / LB —
  /// already carries it; the display sites no longer add it (that would
  /// double-count).  This accessor exposes the raw c̄ unchanged for tests and
  /// for `populate_future_cost_output`.
  [[nodiscard]] constexpr double scene_alpha_offset(
      SceneIndex scene_index) const noexcept
  {
    const auto idx = static_cast<std::size_t>(scene_index);
    return idx < m_scene_alpha_offsets_.size()
        ? m_scene_alpha_offsets_[scene_index]
        : 0.0;
  }

  /// True when boundary (terminal FutureCost) cuts were loaded by the last
  /// `initialize_solver` — the boundary-cut gap diagnostics are then active.
  [[nodiscard]] constexpr bool boundary_cuts_loaded() const noexcept
  {
    return m_boundary_cuts_loaded_;
  }

  /// True when the last `solve()` skipped the training because the
  /// problem has no state variables (`stateless_mode = auto`): every
  /// (scene, phase) was solved once in the simulation pass.
  [[nodiscard]] constexpr bool stateless_single_pass() const noexcept
  {
    return m_stateless_pass_;
  }

  /// SDDP options (const)
  [[nodiscard]] constexpr auto& options() const noexcept { return m_options_; }

  /// The training forward pass of the current (or last) solve draws its
  /// inflows: ``forward_sampling_mode = apertures`` with at least two
  /// drawable apertures in some phase after the first, or ``resampled``
  /// with at least two scenes.  Its UB is then a sample: the stationary
  /// stop reads the window mean and, unless the user set it, the best-UB
  /// filter is ``clean`` (``SampledStationaryInputs``, gtopt 1.5.0).
  /// Set by ``solve()`` after the draw tables are built.
  [[nodiscard]] constexpr bool forward_pass_sampled() const noexcept
  {
    return m_forward_sampled_;
  }

  /// Backward-pass aperture grouping resolved at the last solve() setup
  /// (`per_scene` until then).  The input fields
  /// `options().aperture_chunk_mode` / `aperture_chunk_size` are never
  /// overwritten, so a cascade re-solve re-resolves from the user values.
  [[nodiscard]] constexpr auto aperture_chunk_mode() const noexcept
  {
    return m_aperture_chunk_.mode;
  }

  /// Concrete apertures per backward-pass task resolved at the last
  /// solve() setup (`A_max` under `per_scene`, `1` under `per_aperture`).
  [[nodiscard]] constexpr auto aperture_chunk_size() const noexcept
  {
    return m_aperture_chunk_.chunk_size;
  }

  /// True when the last simulation pass's upper bound departed from the
  /// last training upper bound by more than `convergence_tol`
  /// (`simulation_ub_check` != off).  Reset at the start of every
  /// simulation pass.
  [[nodiscard]] constexpr bool simulation_ub_mismatch() const noexcept
  {
    return m_sim_ub_mismatch_.value_or(false);
  }

  /// Cross-iteration record of backward-pass apertures dropped as
  /// infeasible (issue #551): per-iteration drop counts (copied into
  /// `SDDPIterationResult::apertures_dropped`) and the persistent-drop
  /// escalations.  Reset at the start of every `solve()`.
  [[nodiscard]] constexpr auto aperture_drop_tracker() const noexcept
      -> const ApertureDropTracker&
  {
    return m_aperture_drops_;
  }

  /// Repeated apertures found by `aperture_dedup`: one report per phase
  /// (N listed, K distinct, largest group, repeated uids).
  [[nodiscard]] constexpr auto aperture_dedup_stats() const noexcept
      -> const ApertureDedupStats&
  {
    return m_aperture_dedup_;
  }

  /// One aperture feasibility cut staged during a backward pass
  /// (`aperture_infeasibility = feasibility_cut`).  Built at
  /// `phase_index` (the infeasible aperture's phase s), installed on
  /// `src_phase_index` (s-1) by `commit_pending_aperture_fcuts()` at the
  /// iteration boundary.
  struct PendingApertureFcut
  {
    SceneIndex scene_index {};  ///< Scene whose backward pass built it
    PhaseIndex src_phase_index {};  ///< Destination phase s-1
    PhaseIndex phase_index {};  ///< Aperture phase s
    IterationIndex iteration_index {};  ///< Iteration that built it
    ApertureUid aperture_uid {};
    SparseRow cut {};
    /// `feasibility_cut_reforward`: the cut is already installed on its
    /// own scene; the commit only shares it with the other scenes.
    bool origin_installed {false};
  };

  /// Number of aperture feasibility cuts staged and not yet committed
  /// (all scenes).  Not synchronised with a running backward pass —
  /// call it from the solve thread / an iteration callback, or from a
  /// backward-phase observer of the same scene in tests.
  [[nodiscard]] std::size_t pending_aperture_fcut_count() const noexcept;

  /// Staged (uncommitted) aperture feasibility cuts of one scene.  Safe
  /// from that scene's own backward thread (e.g. a backward-phase
  /// observer), which is the only writer of the slot.
  [[nodiscard]] std::size_t pending_aperture_fcut_count(
      SceneIndex scene_index) const noexcept
  {
    return to_size(scene_index) < m_pending_afcuts_.size()
        ? m_pending_afcuts_[scene_index].size()
        : 0;
  }

  /// Aperture feasibility cut rows installed so far by
  /// `commit_pending_aperture_fcuts` (counts every destination row, so
  /// a shared cut counts once per scene).  Thread-safe.
  [[nodiscard]] int committed_aperture_fcut_count() const noexcept
  {
    return m_afcuts_committed_.load(std::memory_order_relaxed);
  }

  /// Aperture feasibility cuts built so far (before sharing).
  /// Thread-safe.
  [[nodiscard]] int built_aperture_fcut_count() const noexcept
  {
    return m_afcuts_built_.load(std::memory_order_relaxed);
  }

  /// Install every staged aperture feasibility cut on its phase s-1 LP
  /// (and cut store, as `CutType::Feasibility`).  With
  /// `aperture_fcut_sharing` each cut goes to phase s-1 of EVERY scene;
  /// otherwise to its own scene only.  @p only_scene restricts the
  /// commit to one scene's staged cuts installed on that scene only
  /// (async path: other scenes may be solving).  Called by `solve()` at
  /// the iteration boundary, after the backward pass and before the
  /// next forward pass.  @return Number of rows installed.
  int commit_pending_aperture_fcuts(
      std::optional<SceneIndex> only_scene = std::nullopt);

  /// Observer invoked at the head of every aperture backward-pass cell
  /// (scene, phase s) before its apertures are solved.  Runs on the
  /// scene's backward thread.  Tests use it to check that cuts staged in
  /// an iteration are not active in that iteration's backward pass.
  using BackwardPhaseObserver = std::function<void(SceneIndex, PhaseIndex)>;
  void set_backward_phase_observer(BackwardPhaseObserver cb) noexcept
  {
    m_backward_phase_observer_ = std::move(cb);
  }

  /// Test seam on the backward TARGET re-solve (`backward_resolve_target`):
  /// called with (scene, phase, realization the re-solve carries) right
  /// after the re-solve of `backward_pass_single_phase` and of the aperture
  /// fallback cut (realization = the scene there); returning false treats
  /// that re-solve as failed (non-optimal).  Runs on the scene's backward
  /// thread, so it must be thread-safe across scenes.  Tests use it to
  /// drive the "re-solve failed" branches deterministically.
  using BackwardTargetResolveFilter =
      std::function<bool(SceneIndex, PhaseIndex, SceneIndex)>;
  void set_backward_target_resolve_filter(
      BackwardTargetResolveFilter cb) noexcept
  {
    m_backward_target_resolve_filter_ = std::move(cb);
  }

  /// Test seam on the aperture backward cut: called with (scene, target
  /// phase) when a cell installs its cut; returning false discards the
  /// aperture-built expected cut, so the cell takes the Benders fallback
  /// (bcut) path as when the aperture pass produced no cut.  The bcut is
  /// otherwise reached only through rare solver outcomes.  Runs on the
  /// scene's backward thread (thread-safe across scenes).
  using ApertureExpectedCutFilter = std::function<bool(SceneIndex, PhaseIndex)>;
  void set_aperture_expected_cut_filter(ApertureExpectedCutFilter cb) noexcept
  {
    m_aperture_expected_cut_filter_ = std::move(cb);
  }

  /// Mutable options access (for cascade orchestration between solve() calls).
  [[nodiscard]] constexpr auto& mutable_options() noexcept
  {
    return m_options_;
  }

  /// Clear all stored cut metadata (combined + per-scene).
  /// Used by CascadePlanningMethod between cascade phases.
  void clear_stored_cuts() noexcept;

  /// Remove the first @p count cuts from stored cuts and from the LP.
  /// This deletes the LP rows associated with those cuts (via
  /// `delete_rows`) and erases them from `m_stored_cuts_`.  Used by
  /// the cascade solver's "forget inherited cuts" feature: the first
  /// N cuts loaded via hot-start are dropped so the solver continues
  /// with only self-generated cuts.
  ///
  /// @param count  Number of leading cuts to remove from EACH scene
  ///               (a per-scene cap, clamped to the scene's size).  To
  ///               remove a known set of cuts use `forget_cuts`.
  void forget_first_cuts(std::ptrdiff_t count);

  /// Remove exactly the stored cuts whose key is in @p keys (and their
  /// LP rows).  The cascade forgets its inherited cuts this way: their
  /// keys are taken right after the inherited load
  /// (`m_cut_store_.stored_cut_keys_since`), so cuts loaded earlier
  /// (hot start), later (the level's own file) or generated by the level
  /// survive, in every scene.  Returns the number of cuts removed.
  auto forget_cuts(const std::set<CutKey>& keys) -> std::ptrdiff_t
  {
    return m_cut_store_.forget_cuts(keys, planning_lp());
  }

  /// Union view over every stored cut across scenes, rebuilt on call.
  /// Equivalent to the former flat-vector accessor — kept for places
  /// (cascade transitions, save helpers) that need a combined list.
  [[nodiscard]] auto stored_cuts() const
  {
    return m_cut_store_.build_combined_cuts(planning_lp());
  }

  /// Total number of stored cuts across all scenes.
  [[nodiscard]] std::ptrdiff_t num_stored_cuts() const noexcept
  {
    return m_cut_store_.num_stored_cuts();
  }

  /// Access the cut manager (for cascade orchestration, tests, etc.).
  [[nodiscard]] SDDPCutManager& cut_manager() noexcept { return m_cut_store_; }

  /// Aperture-failure / infeasibility-loop dump writer (configured at
  /// the start of solve(); its counters are per solve).
  [[nodiscard]] const SddpDumpWriter& dump_writer() const noexcept
  {
    return *m_dump_writer_;
  }

  /// Rescued / dropped apertures of the current iteration, by kind.
  [[nodiscard]] const ApertureFailureStats& aperture_failure_stats()
      const noexcept
  {
    return *m_aperture_failure_stats_;
  }

  /// Count one infeasibility of (pass, scene, phase[, aperture]) and,
  /// at every multiple of the threshold T (`infeasibility_dump_after`,
  /// auto = ceil(k·M) with M = `links.size()`), dump @p li, the trial
  /// state of @p links and the feasibility cuts installed on the source
  /// phase of the scene (`sddp_failure_dump.hpp`).  @p aperture_uid < 0
  /// for the forward pass.  Returns the dump directory when one was
  /// written (the forward pass then adds the source elastic LP and its
  /// cut rows, `add_source_elastic_to_loop_dump`).  Thread-safe, never
  /// throws.
  std::optional<std::filesystem::path> count_infeasibility(
      std::string_view pass,
      SceneIndex scene_index,
      PhaseIndex phase_index,
      IterationIndex iteration_index,
      int aperture_uid,
      LinearInterface& li,
      std::span<const StateVarLink> links) noexcept;

  /// Add the source elastic clone @p elastic and the feasibility-cut
  /// rows it produced (@p cut_rows, physical, on the source phase
  /// columns of @p links) to the loop dump @p dir.  Never throws.
  void add_source_elastic_to_loop_dump(
      const std::filesystem::path& dir,
      IterationIndex iteration_index,
      SceneIndex scene_index,
      LinearInterface& elastic,
      std::span<const SparseRow> cut_rows,
      std::span<const StateVarLink> links) noexcept;

  /// Configure the dump writer from the options (start of solve()).
  void configure_failure_dumps();

  /// Per-scene rollback state for `SDDPOptions::forward_infeas_rollback`.
  /// `global_cuts_at_last_failure` is set on the iteration where scene S
  /// was declared infeasible (forward pass).  At the next iteration's
  /// forward dispatch, S retries iff `m_cut_store_.num_stored_cuts()`
  /// has grown since the snapshot (peers contributed cuts).  When every
  /// previously-failed scene is "stalled" (no new cuts since failure),
  /// the run aborts with `SolverError`/`no recovery path`.
  ///
  /// **Terminal-skip extension (2026-05-02)** — adds a heavier-weight
  /// "stop re-dispatching" guard for scenes that fail forward with
  /// `"elastic filter produced no feasibility cut"` (= relaxed clone
  /// infeasible) on multiple consecutive iterations.  These scenes
  /// have a structurally infeasible LP at some phase; re-running their
  /// forward pass produces bit-identical failures and wastes ~50 s per
  /// iter per scene (the large hydrothermal case 2026-05-02 trace_29: 10 of 16
  /// scenes wasted ~33 min before being skipped).  Once the counter
  /// crosses ``terminal_failure_threshold``, ``terminal = true`` is
  /// set and the dispatch loop skips the scene until *new* cuts
  /// arrive globally (peer backward-pass cuts under cut sharing, or
  /// shared cuts via ``share_cuts_for_phase``) — at which point
  /// ``terminal`` is cleared and the scene retries normally.
  struct SceneRetryState
  {
    /// Snapshot of ``m_cut_store_.num_stored_cuts()`` at the iteration
    /// where this scene was last declared infeasible.  Used both by
    /// the existing rollback stall-stop guard and by the
    /// terminal-skip restart trigger below.  ``nullopt`` = scene is
    /// not currently in a failed-last-iter state.
    std::optional<std::ptrdiff_t> global_cuts_at_last_failure {};

    /// Count of consecutive iterations in which this scene failed
    /// forward with the structural-infeasibility signature
    /// (Chinneck filter could not produce a useful fcut).  Reset to
    /// zero on any forward-pass success, on any non-structural
    /// failure, or when ``terminal`` is cleared by the restart hook.
    int consecutive_structural_failures {0};

    /// True after ``consecutive_structural_failures`` crosses
    /// ``SDDPOptions::terminal_failure_threshold``.  When true, the
    /// dispatch loop in ``run_forward_pass_all_scenes`` skips the
    /// scene's forward pass and synthesises an infeasible result —
    /// no LP solves run for the scene this iteration.  Cleared when
    /// fresh cuts arrive globally (delta on
    /// ``num_stored_cuts()`` since
    /// ``global_cuts_at_last_failure``), since any new cut could in
    /// principle alter the trial state and unlock the previously
    /// infeasible phase.
    bool terminal {false};
  };

  /// Mutable per-scene retry state (test-friendly accessor).  Promoted
  /// to public so characterisation tests can synthesise the
  /// "scene S failed last iteration" state without first forcing a
  /// real LP infeasibility — set
  /// `scene_retry_state(s).global_cuts_at_last_failure = current_count`
  /// then drive `solve()` to exercise the stall-stop guard at the next
  /// forward dispatch.  Production callers should not mutate this
  /// vector directly; the rollback hook + stall guard in
  /// `run_forward_pass_all_scenes` own the lifecycle.
  [[nodiscard]] SceneRetryState& scene_retry_state(SceneIndex scene_index)
  {
    return m_scene_retry_state_[scene_index];
  }
  [[nodiscard]] const SceneRetryState& scene_retry_state(
      SceneIndex scene_index) const
  {
    return m_scene_retry_state_[scene_index];
  }

  /// Save accumulated cuts to a CSV file for hot-start
  [[nodiscard]] auto save_cuts(const std::string& filepath) const
      -> std::expected<void, Error>;

  /// Save cuts for a single scene to a per-scene file.
  /// Uses scene-specific storage, avoiding lock contention when called
  /// in parallel for different scenes.
  [[nodiscard]] auto save_scene_cuts(SceneIndex scene_index,
                                     const std::string& directory) const
      -> std::expected<void, Error>;

  /// Save all scenes' cuts to per-scene files in the given directory.
  /// Each scene gets its own file: `<directory>/scene_<N>.csv`.
  [[nodiscard]] auto save_all_scene_cuts(const std::string& directory) const
      -> std::expected<void, Error>;

  /// Load cuts from a CSV file and add to all scenes' phase LPs.
  /// Cuts are broadcast to all scenes regardless of originating scene,
  /// since loaded cuts serve as warm-start approximations for the entire
  /// problem (analogous to PLP's cut sharing across scenarios).
  ///
  /// @param load_opts how keys resolve (uid, name, state map), what a
  ///        cut with an unresolved key does (`missing_key_mode`, default
  ///        `drop` here) and when a reused uid fails the load.
  /// @param log_context prefix of the transfer report (WARN block when
  ///        anything was lost, re-resolved or re-routed; ERROR block when
  ///        more than `load_opts.max_lost_fraction` of the cuts is lost).
  /// @param expect_seal when non-null the file must be a sealed cascade
  ///        hand-off of this run (`CutSealKey`).
  [[nodiscard]] auto load_cuts(const std::string& filepath,
                               const CutLoadOptions& load_opts = {},
                               std::string_view log_context = "SDDP load_cuts",
                               const CutSealKey* expect_seal = nullptr)
      -> std::expected<CutLoadResult, Error>;

  /// Load all per-scene cut files from a directory.
  /// Files matching `scene_<N>.csv` are loaded; files with the `error_`
  /// prefix (from infeasible scenes in a previous run) are skipped to
  /// prevent loading invalid cuts during hot-start.
  [[nodiscard]] auto load_scene_cuts_from_directory(
      const std::string& directory) -> std::expected<CutLoadResult, Error>;

  /// Load boundary (future-cost) cuts from a named-variable CSV file.
  ///
  /// The CSV header names the state variables (e.g. reservoir or battery
  /// names); subsequent rows provide {name, scenario, rhs, coefficients}.
  /// Cuts are added only to the last phase, with an alpha column created
  /// if needed.  This is analogous to PLP's "planos de embalse".
  ///
  /// @return CutLoadResult with count and max iteration, or an error.
  [[nodiscard]] auto load_boundary_cuts(const std::string& filepath)
      -> std::expected<CutLoadResult, Error>;

  // ``load_named_cuts`` was retired in 2026-05.  The "named hot-start
  // cuts" CSV format was an internal-gtopt format; internal cuts now
  // travel exclusively via the typed Parquet writer / loader
  // (``save_cuts_parquet`` / ``load_cuts_parquet``).  Boundary cuts
  // (PLP-imported "planos de embalse") remain CSV-compatible via
  // ``load_boundary_cuts`` above — the only CSV cut path left.

  /// Get the global max kappa across all (scene, phase) LP solves.
  /// Returns the cached max regardless of when it was observed — used
  /// by the SDDP warning machinery that just needs "worst kappa seen
  /// during this solve".
  [[nodiscard]] double global_max_kappa() const noexcept
  {
    double gmax = relaxed_load(m_seed_max_kappa_);
    for (std::size_t s = 0; s < m_max_kappa_.size(); ++s) {
      auto& phase_kappas = m_max_kappa_[SceneIndex {s}];
      for (std::size_t p = 0; p < phase_kappas.size(); ++p) {
        const double k = relaxed_load(phase_kappas[PhaseIndex {p}]);
        if (k >= 0.0) {
          gmax = std::max(gmax, k);
        }
      }
    }
    return gmax;
  }

  /// Per-iter ``kappa`` for the per-iter log clause.  Returns the max
  /// kappa observed during *this* iteration only — i.e. a freshly
  /// computed condition number that reflects the LP at this iter, not
  /// the historical maximum (each cell keeps a separate per-iteration
  /// max, ``m_iter_max_kappa_``, restarted by the first observation of
  /// a new iteration).  Once a CPLEX barrier solve returns
  /// nullopt (no basis available, the common case under
  /// ``backward_resolve_target``-driven re-solves), no cell on the
  /// current iter gets updated, so this returns ``-1.0`` and the
  /// per-iter log clause is suppressed — much more honest than
  /// re-displaying the LP-construction probe value every iter.
  /// Different from :meth:`global_max_kappa` which returns the
  /// historical max for solve-time warnings.
  [[nodiscard]] double current_iter_max_kappa(
      IterationIndex iter) const noexcept
  {
    double imax = -1.0;
    for (std::size_t s = 0; s < m_max_kappa_iter_.size(); ++s) {
      auto& phase_iters = m_max_kappa_iter_[SceneIndex {s}];
      auto& phase_vals = m_iter_max_kappa_[SceneIndex {s}];
      for (std::size_t p = 0; p < phase_iters.size(); ++p) {
        if (relaxed_load(phase_iters[PhaseIndex {p}]) == iter) {
          const double v = relaxed_load(phase_vals[PhaseIndex {p}]);
          if (v >= 0.0) {
            imax = std::max(imax, v);
          }
        }
      }
    }
    return imax;
  }

  /// Record one kappa observation of (scene, phase) at @p iteration:
  /// raises the running max (``max_kappa``) and the cell's
  /// per-iteration max (``current_iter_max_kappa``), which the first
  /// observation of a new iteration restarts.  Negative @p kappa is
  /// ignored.  Lock-free (relaxed atomics, see ``relaxed_load``): two
  /// first-of-iteration writers racing on one cell may keep either
  /// value, never a stale one from an earlier iteration.
  void record_kappa(SceneIndex scene_index,
                    PhaseIndex phase_index,
                    IterationIndex iteration_index,
                    double kappa) noexcept
  {
    if (kappa < 0.0) {
      return;
    }
    relaxed_max(m_max_kappa_[scene_index][phase_index], kappa);
    auto& iter_cell = m_max_kappa_iter_[scene_index][phase_index];
    auto& iter_val = m_iter_max_kappa_[scene_index][phase_index];
    if (relaxed_load(iter_cell) != iteration_index) {
      relaxed_store(iter_val, kappa);
      relaxed_store(iter_cell, iteration_index);
    } else {
      relaxed_max(iter_val, kappa);
    }
  }

  /// Seed the kappa baseline for this solver from an earlier solver's
  /// max kappa.  Used by ``CascadePlanningMethod`` to carry the
  /// warmup-derived condition number forward across cascade levels so
  /// that observability (the ``kappa=…`` clause in the iter log) is
  /// preserved when CPLEX barrier without crossover leaves the new
  /// level's LPs without a freshly-queryable kappa.  Negative values
  /// (including the ``-1`` sentinel meaning "no observation yet") are
  /// ignored, so calling with ``other.global_max_kappa()`` is safe even
  /// when the other solver also never produced a kappa.
  void seed_max_kappa(double kappa) noexcept
  {
    if (kappa >= 0.0) {
      relaxed_max(m_seed_max_kappa_, kappa);
    }
  }

  // ─── Alpha / state-variable lifecycle (public for testability) ────────
  // Promoted from ``private:`` 2026-04-28 in support of the
  // ``test_sddp_method.cpp::SDDPMethod alpha lifecycle`` and
  // ``state-var capture round-trip`` test cases that pin behavior
  // across the Phase B ``sddp_method.cpp`` split.

  void initialize_alpha_variables(SceneIndex scene_index);
  void collect_state_variable_links(SceneIndex scene_index);

  /// `alpha_floor_mode = auto` (#947): per phase of @p scene_index, 1 when
  /// every objective term of its LP (and of its aperture LP, if any) is
  /// >= 0 over the column box, α columns excluded.  Phase 0 is not
  /// scanned (no α depends on it).  Empty when the setup was cancelled.
  /// @p first_negative receives a description of the first term that
  /// breaks the proof (left as is when every term passes).
  [[nodiscard]] std::vector<uint8_t> scan_phase_objective_signs(
      SceneIndex scene_index, std::string& first_negative);

  /// `alpha_floor_mode = auto` (#947): from the per-scene scans, record
  /// in `PlanningLP` which phases have a provably non-negative cost-to-go
  /// (every later phase non-negative in every scene, no terminal FCF, no
  /// user α) and log once what the floor is.
  void prove_future_cost_nonnegative(
      std::span<const std::vector<uint8_t>> scene_phase_signs,
      std::span<const std::string> scene_first_negative);

  /// True when a backward cut must NOT be built from the target cell
  /// (@p scene_index, @p phase_index): one of its priced future-cost
  /// columns is still at the bootstrap pin `[0, 0]` (no optimality cut
  /// has released it yet, e.g. the cell after it had all its apertures
  /// infeasible) and the cost-to-go after the phase is not proven
  /// non-negative (`future_cost_nonnegative`).  The target's value then
  /// counts 0 for a cost-to-go that may be negative, so it can exceed the
  /// true value and a cut built from it is invalid for good.  False on
  /// the last phase (its α is the terminal value, never pinned by the
  /// bootstrap) and whenever the proof holds (the pin is then a valid
  /// lower bound).  @p sys is the cell LP the cut data come from (the
  /// aperture system when one is configured), @p kind its kind; the
  /// backend is built when needed.
  [[nodiscard]] bool target_future_cost_pinned(SceneIndex scene_index,
                                               PhaseIndex phase_index,
                                               SystemLP& sys,
                                               SystemKind kind);
  /// Count (and DEBUG-log) one backward cut not built because of
  /// `target_future_cost_pinned`.
  void note_pinned_alpha_cut_skip(IterationIndex iteration_index,
                                  SceneIndex scene_index,
                                  PhaseIndex phase_index);
  /// `simulation_ub_check`: compare the simulation upper bound of @p ir
  /// with the last training upper bound in @p results; on a departure
  /// beyond `convergence_tol` warn (and, under `warn_and_unconverge`,
  /// clear `ir.converged`).  Records the outcome in `m_sim_ub_mismatch_`.
  void check_simulation_upper_bound(
      SDDPIterationResult& ir, const std::vector<SDDPIterationResult>& results);

  /// Mirror per-state-variable runtime values onto the persistent
  /// `StateVariable` objects after a forward (or elastic-clone) solve.
  ///
  /// Always writes `col_sol` for every state variable of the solved
  /// phase, and `reduced_cost` on each source state variable reached
  /// via an incoming link from the previous phase.  Cut construction
  /// reads both fields directly from the persistent `StateVariable`
  /// objects, avoiding per-phase full-vector caches.
  ///
  /// `col_sol_phys` is a **physical-space** view (from
  /// `LinearInterface::get_col_sol()`) so solver-tolerance noise has
  /// already been clamped to each column's physical bound box.  The
  /// captured raw value is recovered by dividing by the state
  /// variable's `var_scale()`, yielding a clean raw LP value for
  /// `StateVariable::col_sol()` consumers (cut builders, next-phase
  /// `propagate_trial_values`).
  void capture_state_variable_values(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      const ScaledView& col_sol_phys,
      std::span<const double> reduced_costs) const noexcept;

private:
  using scene_phase_states_t =
      StrongIndexVector<SceneIndex,
                        StrongIndexVector<PhaseIndex, PhaseStateInfo>>;

  /// Type alias for backward compatibility — now uses the public
  /// ElasticSolveResult from benders_cut.hpp.
  using ElasticResult = ElasticSolveResult;

  /// Scene-aware effective CPU over-commit factor for the SDDP work pools.
  ///
  /// When the user set `--cpu-factor` / `sddp_options.pool_cpu_factor`
  /// explicitly (`pool_cpu_factor_user_set`), returns the resolved value
  /// unchanged.  Otherwise applies the measured many-scene default:
  /// the async backward pass fans out `num_scenes × aperture-chunks`
  /// concurrent tasks, so once the run has enough scenes to saturate the
  /// cores on its own, the historical 4× over-commit only adds scheduler
  /// and futex contention (perf c2c: top contended cachelines are kernel
  /// futex/scheduler locks) — A/B measured ~4% slower at 18/30 scenes.
  /// We therefore cap the factor to 1.0 once
  /// `num_scenes >= max(2, physical_concurrency() / 4)` — a
  /// machine-scaled threshold (≥10 scenes on a 40-core box, ≥2 on a
  /// small box).  Few-scene runs keep the 4× over-commit, which still
  /// helps hide the clone-mutex / solver blocking there.
  [[nodiscard]] double effective_pool_cpu_factor() const noexcept;

  /// Forward pass of one scene.  @p window (optional) re-solves only
  /// phases `window->first..window->last` from the current trial state
  /// of phase `first - 1` (aperture re-forward); the returned total is
  /// then the sum over every phase state, partly from the earlier pass.
  [[nodiscard]] auto forward_pass(
      SceneIndex scene_index,
      const SolverOptions& opts,
      IterationIndex iteration_index,
      std::optional<ForwardPhaseWindow> window = std::nullopt)
      -> std::expected<double, Error>;

  // ─── Backward passes of one scene (public for testability) ─────────
  // Promoted so the unit tests can drive the aperture fallback (a scene
  // without scenarios) directly; semantically still iteration internals,
  // called by the iteration drivers only.

public:
  [[nodiscard]] auto backward_pass(SceneIndex scene_index,
                                   const SolverOptions& opts,
                                   IterationIndex iteration_index = {})
      -> std::expected<int, Error>;

  /**
   * @brief Backward pass with apertures (hydrological realisations).
   *
   * For each phase in the backward pass (from last to first), this method
   * solves the phase LP once per aperture.  Each aperture corresponds to
   * one of the available simulation scenarios; the flow column bounds are
   * updated to the aperture scenario's discharge values before solving.
   * The probability-weighted average of all aperture cuts (expected cut) is
   * then added to the previous phase's LP.
   *
   * Apertures use the same state-variable trial values as the original
   * forward pass (only the flow bounds change).  If a specific aperture LP
   * is infeasible the aperture is skipped and its probability weight is
   * discarded.
   *
   * Falls back to the regular backward_pass() if num_apertures is 0 or no
   * scenarios are available.
   *
   * Uses the work pool for parallel aperture solves when available.
   */
  /// @param scene_index      Scene whose backward pass is run.
  /// @param opts             Solver options for the aperture solves.
  /// @param iteration_index  Current SDDP iteration index.
  /// @param exec_pool  Pool that runs aperture chunks + owns the slot
  /// release.  `nullptr` (default) runs apertures inline on the calling
  /// thread — used by the coordinator-driven training backward (one driver
  /// thread per scene).  The async/cascade path passes the live pool so its
  /// scene tasks (which run ON pool workers) keep submitting chunks + releasing
  /// their slot while blocking.
  [[nodiscard]] auto backward_pass_with_apertures(
      SceneIndex scene_index,
      const SolverOptions& opts,
      IterationIndex iteration_index = {},
      SDDPWorkPool* exec_pool = nullptr) -> std::expected<int, Error>;

  // ─── Iteration helpers (public for testability) ──────────────────
  // Promoted 2026-04-28 to support the Group D unit tests in
  // ``test_sddp_method.cpp``; semantically still iteration internals.
  // (Same `public:` section as the backward passes above.)

  /// Update the per-(scene, phase) max kappa value after an LP solve.
  /// Also checks kappa against the threshold and emits a warning or
  /// saves the LP file depending on the kappa_warning mode.
  void update_max_kappa(SceneIndex scene_index,
                        PhaseIndex phase_index,
                        const LinearInterface& li,
                        IterationIndex iteration_index = {});

  /// Analyze cut rows to identify which Benders cuts have the worst
  /// coefficient ratios.  Called by update_max_kappa when
  /// kappa_warning == diagnose and kappa exceeds the threshold.
  void diagnose_kappa(SceneIndex scene_index,
                      PhaseIndex phase_index,
                      const LinearInterface& li,
                      IterationIndex iteration_index);

  /// Update max kappa from an already-known value (no LP save possible).
  void update_max_kappa(SceneIndex scene_index,
                        PhaseIndex phase_index,
                        double kappa) noexcept
  {
    double& cell = m_max_kappa_[scene_index][phase_index];
    if (kappa >= 0.0) {
      relaxed_max(cell, kappa);
    } else if (relaxed_load(cell) < 0.0) {
      relaxed_store(cell, kappa);
    }
  }

  /// Check whether update_lp should be dispatched for this iteration.
  /// Returns false when the iteration is explicitly disabled or skipped
  /// by the global skip count.
  [[nodiscard]] bool should_dispatch_update_lp(
      IterationIndex iteration_index) const;

  /// Read-only view of the per-(scene, phase) max-kappa accumulator.
  /// Returns the largest kappa observed across all
  /// ``update_max_kappa`` calls for this cell, or a negative
  /// sentinel if no LP has been solved on it yet.
  /// (Added 2026-04-28 for testability — exposes the accumulator
  /// driven by the ``update_max_kappa`` overloads.)
  [[nodiscard]] double max_kappa(SceneIndex scene_index,
                                 PhaseIndex phase_index) const noexcept
  {
    return relaxed_load(m_max_kappa_[scene_index][phase_index]);
  }

private:
  // ── Lock-free kappa-grid access (std::atomic_ref, relaxed) ──────────
  // The kappa grid (m_max_kappa_ / m_max_kappa_iter_ / m_iter_max_kappa_ /
  // m_seed_max_kappa_) is a diagnostic aggregate: cells grow toward a max
  // (m_iter_max_kappa_ restarts per iteration, see record_kappa), no other
  // state is published through them, and the whole-grid readers tolerate an
  // eventually-consistent (smeared) snapshot.  So per-cell relaxed atomics
  // replace what would otherwise be a grid mutex — no thread ever blocks.
  // update_max_kappa runs concurrently from parallel forward/backward/aperture
  // solve tasks (write-write on the same cell across apertures) while the
  // per-iter log reads the whole grid: a TSan-confirmed race, now race-free.
  // The grid members are `mutable` so the const readers can form a non-const
  // atomic_ref.
  template<class T>
  [[nodiscard]] static T relaxed_load(T& cell) noexcept
  {
    return std::atomic_ref<T> {cell}.load(std::memory_order_relaxed);
  }
  template<class T>
  static void relaxed_store(T& cell, T value) noexcept
  {
    std::atomic_ref<T> {cell}.store(value, std::memory_order_relaxed);
  }
  /// Fold `value` into `cell` as a running max, lock-free (CAS loop).
  static void relaxed_max(double& cell, double value) noexcept
  {
    std::atomic_ref<double> ref {cell};
    double cur = ref.load(std::memory_order_relaxed);
    while (value > cur
           && !ref.compare_exchange_weak(cur, value, std::memory_order_relaxed))
    {}
  }

  /// Run update_lp for a single phase, setting prev_phase_sys for
  /// cross-phase physical_eini lookup.  Returns the number of updated
  /// LP elements.
  int update_lp_for_phase(SceneIndex scene_index, PhaseIndex phase_index);

  /// Overwrite `(scene_index, phase_index)`'s forward-LP stochastic
  /// bounds with scene @p realization's scenario data
  /// (`ForwardSamplingMode::resampled`).  Routes through the same
  /// per-element `update_aperture` machinery the aperture backward
  /// pass uses (flow discharge column bounds — or the AR equality-row
  /// RHS under `Flow.inflow_model` — plus demand/generator/capacity
  /// profile bounds; dense overwrite, replay-recorded so a low-memory
  /// release/reload preserves it).  v1: the applied realization is the
  /// drawn scene's FIRST scenario (the same `scenarios().front()` base
  /// convention as the aperture path).  No-op when either scene has no
  /// scenarios.  Shared by the forward pass (apply the draw) and the
  /// backward target re-solve (the realization `resampled_cut_route`
  /// picks: the draw under multicut, the scene's own data otherwise).
  void apply_sampled_realization(SceneIndex scene_index,
                                 PhaseIndex phase_index,
                                 SceneIndex realization);

  /// Same overwrite as `apply_sampled_realization`, from scenario
  /// @p realization_uid's data (any scenario of the simulation, also one
  /// in no scene — the source scenario of a drawn aperture under
  /// `ForwardSamplingMode::apertures`).  A uid that is not a simulation
  /// scenario reads the aperture cache (`aperture_directory`), as the
  /// aperture backward pass does; a value the cache lacks keeps the
  /// scene's own data.  No-op when the scene has no scenarios.
  void apply_realization_scenario(SceneIndex scene_index,
                                  PhaseIndex phase_index,
                                  ScenarioUid realization_uid);

  /// `ForwardSamplingMode::apertures` (internal #1112): the source
  /// scenario of one aperture of @p phase_index's effective aperture list
  /// (the list and weights of the aperture backward pass), drawn with
  /// `sample_weighted_index` keyed on (iteration, scene, phase).
  /// Apertures whose source scenario is neither a simulation scenario nor
  /// in the aperture cache get weight 0; `nullopt` when no aperture is
  /// left or the aperture backward pass is off.
  [[nodiscard]] std::optional<ScenarioUid> sample_forward_aperture(
      IterationIndex iteration_index,
      SceneIndex scene_index,
      PhaseIndex phase_index) const;

  /// The source scenario of @p phase_index's only drawable aperture when
  /// the `apertures` draw table of the phase has exactly one aperture
  /// with positive weight (a deterministic, one-scenario Benders level);
  /// `nullopt` otherwise.  The simulation pass evaluates the policy on
  /// this same hydrology: it simulates the model that was iterated.
  [[nodiscard]] std::optional<ScenarioUid> deterministic_forward_aperture(
      PhaseIndex phase_index) const;

  /// Draw table of one phase for `sample_forward_aperture`: each
  /// effective aperture's weight (0 when its source scenario is neither a
  /// simulation scenario nor one of @p cache_uids, the scenarios of the
  /// aperture cache) and source scenario.
  struct ForwardApertureDraw
  {
    std::vector<double> weights {};
    std::vector<ScenarioUid> sources {};
  };
  [[nodiscard]] auto forward_aperture_draw_table(
      PhaseIndex phase_index, std::span<const ScenarioUid> cache_uids) const
      -> ForwardApertureDraw;
  /// Build the per-phase draw tables once per solve (they depend on the
  /// options and the phase only, not on the iteration or the scene).
  void prepare_forward_aperture_draws();
  /// Set `m_forward_sampled_` (after `prepare_forward_aperture_draws`)
  /// and, for a sampled pass whose `stationary_ub_best_filter` the user
  /// did not set, use `clean` for this solve (restored by the next
  /// solve before it decides again).
  void resolve_sampled_stop_defaults();
  /// The `SampledStationaryInputs` of iteration @p ir: nullopt for a
  /// persistent forward pass (per-iteration rule, unchanged).
  [[nodiscard]] auto sampled_stationary_inputs(
      const SDDPIterationResult& ir,
      const std::vector<SDDPIterationResult>& results,
      std::size_t first_cut_iteration) const
      -> std::optional<SampledStationaryInputs>;
  /// THE stop decision of one training iteration, for the synchronous
  /// `iterate()` and the asynchronous `solve_async()` alike: evaluates
  /// `evaluate_convergence_check` and the statistical CI test
  /// (`convergence_stop`), sets the convergence flags of @p ir, and logs
  /// the verdict with prefix @p who.  @p results are this solve's prior
  /// iterations (oldest first).
  [[nodiscard]] auto decide_iteration_stop(
      SDDPIterationResult& ir,
      IterationIndex iteration_index,
      const std::vector<SDDPIterationResult>& results,
      std::size_t first_cut_iteration,
      std::string_view who) -> IterationStop;

  /// Forward-pass re-draw of `(scene_index, phase_index)`'s stochastic
  /// data under `forward_sampling_mode = resampled | apertures`: draw and
  /// pin the realization in training, restore the scene's own data in
  /// the simulation pass, a snowmelt phase or a phase with nothing to
  /// draw.  Caches the draw on @p state.  Phase 0 is never re-drawn.
  void apply_forward_sampling(SceneIndex scene_index,
                              PhaseIndex phase_index,
                              IterationIndex iteration_index,
                              bool in_simulation,
                              PhaseStateInfo& state);

  /// Clone the LP, apply elastic filter on the clone, and solve it.
  /// Returns an ElasticResult (with solution data and per-link slack info)
  /// if feasible, nullopt otherwise.
  /// The original LP is never modified (PLP clone pattern).
  /// `mode` overrides `elastic_filter_mode` for this call (the
  /// forward pass escalates an ineffective multi_cut / single_cut
  /// feasibility cut to a `elastic_recursive` certificate).
  [[nodiscard]] std::optional<ElasticResult> elastic_solve(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      const SolverOptions& opts,
      std::optional<ElasticFilterMode> mode = {});

  /// Error of a forward backtrack that makes no progress
  /// (`SDDPOptions::forward_no_progress_stop`): logs one WARN naming the
  /// infeasible phase, the reason (`repeated`: cycle; else no installed
  /// row cuts off the trial state) and the state links the elastic
  /// repair moved (trial, required value, source box).  Writes the
  /// phase LP and its elastic clone under `lp_error` / `lp_debug`, and
  /// an fcut-log record.  The message carries "backtrack made no
  /// progress", a structural failure for the terminal-skip logic.
  [[nodiscard]] Error forward_no_progress_error(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      IterationIndex iteration_index,
      SystemLP& system,
      ElasticResult& elastic,
      std::span<const StateVarLink> links,
      bool repeated,
      double max_cut_violation);

  /// First-phase guard: when the first phase is infeasible and carries
  /// installed feasibility cuts, re-solve a clone with those cut rows
  /// freed.  If the clone is optimal, the scene's fixed initial state is
  /// cut off by the cuts alone: log one ERROR naming them (with valid
  /// cuts this proves the scene infeasible from its initial state;
  /// otherwise a cut is invalid) and return true.
  [[nodiscard]] bool report_first_phase_fcut_cutoff(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      IterationIndex iteration_index,
      SystemLP& system,
      const SolverOptions& opts);

  // ── Refactored helper methods ──

  /// True when @p cut equals (`same_stored_cut`) an optimality cut this
  /// scene already installed on @p dest_phase_index: installing it again
  /// would only add a parallel copy of an existing row.  Reads the
  /// scene's own cut store (single writer per scene during a pass).
  [[nodiscard]] bool is_duplicate_optimality_cut(SceneIndex scene_index,
                                                 PhaseIndex dest_phase_index,
                                                 const SparseRow& cut) const;

  /// Store a cut for sharing and persistence (thread-safe).
  /// Writes to both per-scene storage and shared storage.
  void store_cut(SceneIndex scene_index,
                 PhaseIndex src_phase_index,
                 const SparseRow& cut,
                 CutType type = CutType::Optimality,
                 RowIndex row = RowIndex {-1});

  /// Resolve an LP via the SDDP work pool.  Falls back to direct resolve if
  /// the pool is not available.  Avoids naked direct resolve() calls.
  [[nodiscard]] auto resolve_via_pool(
      LinearInterface& li,
      const SolverOptions& opts,
      const BasicTaskRequirements<SDDPTaskKey>& task_req = {})
      -> std::expected<int, Error>;

  /// Resolve a cloned LP via the SDDP work pool.  The clone is moved into a
  /// shared_ptr for the pool task, then moved back after completion.
  [[nodiscard]] auto resolve_clone_via_pool(
      LinearInterface& clone,
      const SolverOptions& opts,
      const BasicTaskRequirements<SDDPTaskKey>& task_req = {})
      -> std::expected<int, Error>;

  /// Create a submit function that submits complete aperture tasks to
  /// the work pool for parallel execution.
  ///
  /// When the SDDP work pool is available, aperture tasks are submitted
  /// to the pool for concurrent execution across available threads.
  /// When the pool is unavailable, tasks run synchronously in the caller.
  ///
  /// @param phase_index      Phase index (for pool priority ordering)
  /// @param iteration_index  SDDP iteration index (for pool priority
  ///                         ordering)
  /// @param pool             Work pool that receives the tasks; `nullptr`
  ///                         runs them synchronously in the caller
  /// Rescue mode, partial-cut rule, per-iteration counters and the
  /// failure callback (dumps, infeasibility-loop counts) of the
  /// apertures of (scene, phase) — `solve_apertures_for_phase`.
  /// @p barrier_ref_s: the cell's persistent barrier reference
  /// (`PhaseStateInfo::aperture_barrier_ref_s`) for
  /// `aperture_timeout_barrier_factor`, read and written by
  /// `solve_apertures_for_phase` through the hooks.
  /// @p warm_timeouts: the cell's persistent time-out count
  /// (`PhaseStateInfo::aperture_warm_timeouts`) for
  /// `aperture_barrier_after_timeouts`, same protocol.
  [[nodiscard]] auto make_aperture_failure_hooks(SceneIndex scene_index,
                                                 PhaseIndex phase_index,
                                                 IterationIndex iteration_index,
                                                 double& barrier_ref_s,
                                                 int& warm_timeouts)
      -> ApertureFailureHooks;

  /// Floor L of the failed apertures' mass in the expected cut of a cell
  /// with source phase @p src_phase_index (`aperture_drop_weighting =
  /// lower_bound`, `aperture_fcut_cell_cut`): see `aperture_cut_floor`
  /// (0 under the `alpha_floor_mode = auto` proof; `alpha_min` only with
  /// `aperture_drop_floor_alpha_min`).  nullopt when neither holds.
  [[nodiscard]] auto aperture_drop_floor(PhaseIndex src_phase_index) const
      -> std::optional<double>;

  [[nodiscard]] auto make_aperture_submit_fn(PhaseIndex phase_index,
                                             IterationIndex iteration_index,
                                             SDDPWorkPool* pool)
      -> ApertureChunkSubmitFunc;

  /// Prune inactive cuts from all (scene, phase) LPs.
  /// Removes cuts whose |dual| < prune_dual_threshold, keeping at most
  /// max_cuts_per_phase active cuts per LP.  Only LP rows are removed;
  /// m_stored_cuts_ and m_scene_cuts_ are preserved for persistence.
  void prune_inactive_cuts();

  /// Cap per-scene stored cuts to max_stored_cuts (oldest dropped first).
  void cap_stored_cuts();

  /// Build combined stored cuts from per-scene vectors (for persistence).
  [[nodiscard]] std::vector<StoredCut> build_combined_cuts() const;

  // ─── Stop-condition helpers (public for testability) ──────────────
  // Promoted 2026-04-28 to support the Group C unit tests in
  // ``test_sddp_method.cpp``.  Production callers are still inside
  // ``solve()`` / ``run_iteration()`` so the practical API surface
  // is unchanged.

public:
  /// Sweep ONE over-threshold (scene, phase) cell with the exact
  /// box-dominance filter ("fase A") and delete its
  /// dominated optimality cuts through `SDDPCutManager::forget_cuts`.
  /// The cell is chosen round-robin (cursor below) among the cells
  /// holding more than `cut_filter_min_cell_cuts` stored optimality
  /// cuts; cuts of the last `cut_filter_keep_recent_iters` iterations
  /// are never candidates.  Exact: Q̂ and the lower bound do not move.
  /// Called from the post-iteration hook every `cut_filter_interval`
  /// iterations when `cut_filter_mode = dominance`.
  ///
  /// Public for testability (same pattern as the stop-condition
  /// helpers below): the behaviour tests in
  /// ``test_cut_filter_behavior.cpp`` drive it directly with injected
  /// stored cuts.  Production callers are still inside the
  /// post-iteration hook only.
  void sweep_dominance_filter(IterationIndex current_iteration);

  /// Check whether the sentinel file exists (user-requested stop)
  [[nodiscard]] bool check_sentinel_stop() const;

  /// Check whether the monitoring API stop-request file exists
  [[nodiscard]] bool check_api_stop_request() const;

  /// Check all stop conditions: sentinel file, API stop request, programmatic
  /// stop, callback
  [[nodiscard]] bool should_stop() const;

  /// A stop from outside the solver: sentinel file, API stop request or
  /// ProcessControl (SIGTERM / SIGINT / SIGHUP).  Unlike `should_stop`
  /// it ignores `m_stop_requested_`, which convergence also sets.
  [[nodiscard]] bool external_stop_requested() const;

  /// Checked by the forward pass before every backtrack attempt.  In
  /// training it is `should_stop()`; in the simulation pass it also
  /// honours a graceful stop under `stop_simulation_mode != full`, so a
  /// first stop never waits for a long backtrack (2026-12-06 CL-BO: the
  /// first SIGTERM left a simulation pass backtracking for minutes).
  [[nodiscard]] bool backtrack_stop_requested() const;

  /// Whether @p scene_index is in its simulation pass.  The synchronous
  /// solve simulates every scene together: `m_in_simulation_`.  The
  /// asynchronous solve (`solve_async`) simulates per scene while other
  /// scenes may still train: only the scenes marked in
  /// `m_async_sim_scenes_` simulate, so a training forward pass that
  /// overlaps another scene's simulation keeps its training behaviour
  /// (basis capture, training states, resampling).
  [[nodiscard]] bool scene_in_simulation(SceneIndex scene_index) const noexcept
  {
    if (!m_in_simulation_.load()) {
      return false;
    }
    if (m_async_sim_scenes_.empty()) {
      return true;
    }
    const auto i = static_cast<std::size_t>(scene_index);
    return i < m_async_sim_scenes_.size() && m_async_sim_scenes_[i] != 0U;
  }

  /// `sddp_options.setup_honours_stop` and a stop request (`should_stop`):
  /// the α / state-link setup is cancelled.  Polled per cell by the setup
  /// tasks, then once after they join.
  [[nodiscard]] bool setup_stop_requested() const
  {
    return m_options_.setup_honours_stop && should_stop();
  }

private:
  /// Apply cut sharing across scenes for a given phase
  void share_cuts_for_phase(
      PhaseIndex phase_index,
      const StrongIndexVector<SceneIndex, std::vector<SparseRow>>& scene_cuts,
      IterationIndex iteration_index);

  /// Validate that the simulation has ≥2 phases and ≥1 scene.
  [[nodiscard]] auto validate_inputs() const -> std::optional<Error>;

  /// Bootstrap-solve + initialize α variables, state links, and hot-start.
  /// Called once (guarded by m_initialized_).
  [[nodiscard]] auto initialize_solver() -> std::expected<void, Error>;

  /// Publish the per-scene α-rebase constants c̄ onto the persistent
  /// SimulationLP (`set_alpha_offsets`) so `FutureCostLP::add_to_output` can
  /// SELF-FIND them — and its α columns, via the persistent state-variable
  /// registry — at write time.  Called at the END of solve(), sync + async.
  /// Read-only w.r.t. the LP.  Because the simulation outlives the per-cell LP
  /// rebuild that `write_out` performs under compress, the FutureCost α-output
  /// works under ALL low_memory modes.
  void populate_future_cost_output();

  /// `shared_root_phase = auto`: decide at start-up (after the hot-start
  /// cuts are installed) whether phase 0 is the same LP in every scene;
  /// sets `m_shared_root_enabled_` or warns why not.
  void init_shared_root_phase();
  /// Per-iteration guard of the shared root: phase 0 still the same LP in
  /// every scene (no phase-0 feasibility cut, same row count).  A failed
  /// guard switches the shared root off for the rest of the solve.
  [[nodiscard]] bool shared_root_still_valid();
  /// Copy the leader's phase-0 forward results onto @p follower (state
  /// values, opex, objective, future cost, scaled by the probability
  /// ratio).  False when the two scenes' phase-0 state variables do not
  /// pair up (the follower then solves its phase 0 itself).
  [[nodiscard]] bool adopt_shared_root_phase(SceneIndex leader,
                                             SceneIndex follower,
                                             IterationIndex iteration_index);
  /// The follower's phase-0 LP was not solved in this iteration's forward
  /// pass (`shared_root_phase`): the backward pass skips its post-cut
  /// re-solve and the lower bound reads the adopted objective.
  [[nodiscard]] bool shared_root_adopted(SceneIndex scene_index) const noexcept
  {
    const auto i = static_cast<std::size_t>(scene_index);
    return i < m_shared_root_lb_.size() && m_shared_root_lb_[i].has_value();
  }

  /// Create the cut-validity oracle for this solve (`cut_audit_oracle`).
  void init_cut_oracle();
  /// Snapshot a cell for the oracle right after its forward solve.
  void cut_oracle_capture(SceneIndex scene_index, PhaseIndex phase_index);
  /// Audit the cuts of one iteration and record the outcome in @p ir.
  void run_cut_oracle(SDDPIterationResult& ir, IterationIndex iteration_index);

  /// Cut sign check (`cut_sign_check`): classify the optimality cuts the
  /// backward pass of @p iteration_index just stored, log one line and
  /// record the counts in @p ir (sddp_method_cut_sign.cpp).
  void run_cut_sign_check(SDDPIterationResult& ir,
                          IterationIndex iteration_index);
  /// Asynchronous loop (`max_async_spread > 0`): the check once at the
  /// end of the solve over the whole cut store (the scenes keep
  /// appending cuts while an iteration is aggregated); sets the totals.
  void run_cut_sign_check_whole_store();
  /// Classify the stored optimality cuts: only those of the last
  /// backward pass (`[cuts_before, size)` of each scene) when
  /// @p since_backward, else the whole store.
  [[nodiscard]] CutSignReport collect_cut_sign_report(
      bool since_backward) const;
  /// One line with the cut sign check totals of this solve.
  void log_cut_sign_summary() const;

  /// Reset live-query atomics to their start-of-solve values.
  void reset_live_state() noexcept;

  /// Run the forward pass for all scenes in parallel.
  /// Returns a ForwardPassOutcome or an error if ALL scenes failed.
  [[nodiscard]] auto run_forward_pass_all_scenes(SDDPWorkPool& pool,
                                                 const SolverOptions& opts,
                                                 IterationIndex iteration_index)
      -> std::expected<ForwardPassOutcome, Error>;

  /// Stateless single pass (`stateless_mode = auto`, see
  /// `StatelessMode`): every (scene, phase) cell solved once, the cells in
  /// parallel (a bounded set of driver threads; the solves go through the
  /// solver pool and its CPU / memory throttles).  Same outcome shape as
  /// `run_forward_pass_all_scenes`: per-scene UB = sum of the phase
  /// costs, a scene with a non-optimal phase is infeasible.
  [[nodiscard]] auto run_stateless_pass(const SolverOptions& opts,
                                        IterationIndex iteration_index)
      -> std::expected<ForwardPassOutcome, Error>;

  /// Stem (no `.lp`) of the error LP of a forward cell that ended
  /// non-optimal, the log directory created; `nullopt` unless `lp_error`
  /// or `lp_debug` is set and a log directory is configured.
  [[nodiscard]] auto forward_error_lp_stem(SceneIndex scene_index,
                                           PhaseIndex phase_index,
                                           IterationIndex iteration_index) const
      -> std::optional<std::string>;

  /// True when no (scene, phase) has a state link, no cut is loaded
  /// (store: hot start, inherited cascade cuts, checkpoint; boundary
  /// cuts) and no iteration is resumed.  Evaluated after
  /// `initialize_solver`.
  [[nodiscard]] bool no_state_links_and_no_cuts() const;

  /// True when no (scene, phase) has a state link (no storage, no
  /// expansion, nothing carried between phases).  Evaluated after
  /// `initialize_solver`.
  [[nodiscard]] bool no_state_links() const;

  /// The exact-zero-gap stop applies to this solve: not
  /// `stateless_mode = stationary`, and `no_state_links_and_no_cuts`.
  [[nodiscard]] bool stateless_gap_stop_applies() const;

  /// True when this solve may skip the training (`stateless_mode = auto`,
  /// training requested, no state link in any (scene, phase), no cut
  /// loaded).  Evaluated after `initialize_solver`.
  [[nodiscard]] bool stateless_single_pass_applies() const;

  /// Run the backward pass for all feasible scenes in parallel.
  /// When cut_sharing is None, scenes run their full backward pass
  /// independently.  When cut sharing is enabled, the backward pass is
  /// synchronized per-phase: all scenes complete a phase before optimality
  /// cuts are shared and the next phase is processed.
  [[nodiscard]] auto run_backward_pass_all_scenes(
      std::span<const uint8_t> scene_feasible,
      SDDPWorkPool& pool,
      const SolverOptions& opts,
      IterationIndex iteration_index) -> BackwardPassOutcome;

  /// Process a single backward-pass phase step (pi → pi-1) for one scene.
  /// Builds the optimality cut, stores it, adds it to the LP, re-solves,
  /// and handles feasibility backpropagation.
  /// Under `forward_sampling = resampled` with `multicut`, a cell whose
  /// forward pass drew another scene r yields TWO cuts (#1113): one at
  /// the scene's own data on `varphi_s` and one at r's data on
  /// `varphi_r`; @p forced_route selects one of them (internal).
  /// @return Number of optimality cuts added during this step.
  [[nodiscard]] auto backward_pass_single_phase(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      int cut_offset,
      const SolverOptions& opts,
      IterationIndex iteration_index,
      std::optional<ResampledCutRoute> forced_route = std::nullopt)
      -> std::expected<int, Error>;

  /// True when the backward pass builds its cuts from apertures: the
  /// `apertures` option is not `[]` AND an aperture set resolves
  /// (`aperture_array`, or requested scenario UIDs).  Otherwise every
  /// backward step is a plain Benders cut from the forward duals.
  [[nodiscard]] bool aperture_cuts_effective() const;

  /// Banner label: "enabled" / "disabled" / "none (Benders from forward
  /// duals)" when the option is on but no aperture set resolves.
  [[nodiscard]] std::string_view apertures_label() const;

  /// Process a single backward-pass phase step (pi → pi-1) with apertures.
  /// @return Number of optimality cuts added during this step.
  /// @param scene_index      Scene being processed.
  /// @param phase_index      Phase whose cut is built (installed on the
  ///                         previous phase).
  /// @param cut_offset       Running cut count (for label uniqueness).
  /// @param opts             Solver options for the aperture solves.
  /// @param iteration_index  Current SDDP iteration index.
  /// @param exec_pool  when non-null, aperture chunks are submitted to this
  ///   pool (Tier-2 parallelism) instead of running inline on the caller
  ///   thread.  Used by the synchronized backward pass when num_scenes <
  ///   cores so the aperture dimension fills the otherwise-idle cores.
  [[nodiscard]] auto backward_pass_with_apertures_single_phase(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      int cut_offset,
      const SolverOptions& opts,
      IterationIndex iteration_index,
      SDDPWorkPool* exec_pool = nullptr) -> std::expected<int, Error>;

  /// Implementation helper for aperture per-phase backward step.
  /// Used by backward_pass_with_apertures_single_phase.  @p exec_pool is
  /// forwarded to `make_aperture_submit_fn` (null → inline apertures).
  [[nodiscard]] auto backward_pass_aperture_phase_impl(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      int cut_offset,
      const ScenarioLP& base_scenario,
      std::span<const ScenarioLP> all_scenarios,
      std::span<const Aperture> aperture_defs,
      const SolverOptions& opts,
      IterationIndex iteration_index,
      SDDPWorkPool* exec_pool = nullptr) -> std::expected<int, Error>;

  /// Per-call routing of one aperture solve of a (scene, phase) cell.
  struct ApertureStepCall
  {
    /// Pool for the aperture chunks (null → inline on the caller).
    SDDPWorkPool* exec_pool {nullptr};
    /// Pool whose worker slot the caller holds and releases while it
    /// blocks on the chunk futures (async path), else null.
    SDDPWorkPool* slot_release_pool {nullptr};
    /// Per-aperture solve time limit [s] (0 = none).
    double aperture_timeout {0.0};
    /// false → this solve drops and renormalises infeasible apertures
    /// even when `aperture_infeasibility` builds feasibility cuts.
    bool allow_fcuts {true};
    /// `feasibility_cut_reforward`: receives the cell's feasibility cuts
    /// (neither staged nor installed); null → stage them.
    ApertureFeasibilityCuts* reforward_cuts {nullptr};
  };

  /// One solve of the apertures of (scene, phase s) plus its cut: the
  /// optimality cut on s-1, or the feasibility cuts (staged, or handed
  /// to `call.reforward_cuts`).
  [[nodiscard]] auto backward_pass_aperture_phase_step(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      int cut_offset,
      const ScenarioLP& base_scenario,
      std::span<const ScenarioLP> all_scenarios,
      std::span<const Aperture> aperture_defs,
      const SolverOptions& opts,
      IterationIndex iteration_index,
      const ApertureStepCall& call) -> std::expected<int, Error>;

  /// `aperture_infeasibility = feasibility_cut_reforward` (PLP
  /// `plp-fasedual.f`): solve the apertures of (scene, phase s); when
  /// some are infeasible, install their feasibility cuts on s-1 at once,
  /// re-run the scene's forward pass over s-1..s (s-1..T after
  /// `aperture_fcut_reduced_iterations`, then also redo the scene's
  /// backward from T down to s+1) and solve the apertures of s again,
  /// until they are all feasible, the cell reaches `fact_max_cycles`
  /// aperture solves in this iteration, a cut cannot be built or a
  /// re-forward fails (then drop + renormalise).  @return Cuts added,
  /// the restarted later phases included.
  [[nodiscard]] auto backward_pass_aperture_phase_reforward(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      int cut_offset,
      const ScenarioLP& base_scenario,
      std::span<const ScenarioLP> all_scenarios,
      std::span<const Aperture> aperture_defs,
      const SolverOptions& opts,
      IterationIndex iteration_index,
      const ApertureStepCall& call) -> std::expected<int, Error>;

  /// Install the aperture feasibility cuts of (scene, phase s) on phase
  /// s-1 of the scene now (staging copies for the other scenes under
  /// `aperture_fcut_sharing`), then re-run the scene's forward pass over
  /// s-1..s, or s-1..T when @p full_window.  @return true when the
  /// re-forward reached the end of its window.
  [[nodiscard]] bool install_aperture_fcuts_and_reforward(
      SceneIndex scene_index,
      PhaseIndex phase_index,
      IterationIndex iteration_index,
      ApertureFeasibilityCuts fcuts,
      bool full_window);

  /// `feasibility_cut_reforward`: copy the re-forward count of
  /// @p iteration_index into @p ir and log the iteration's PLP-comparable
  /// counters (infeasible aperture solves, feasibility cuts, re-forward
  /// loops, skipped); no-op in the other modes.  @p pass tags the line
  /// ("Backward" / "Async").
  void log_aperture_reforward_counts(SDDPIterationResult& ir,
                                     IterationIndex iteration_index,
                                     std::string_view pass);

  /// Aperture solves of (scene, phase) already done in @p iteration_index
  /// (PLP's per-iteration `ArchContD` cycle counter); counts this one.
  [[nodiscard]] int next_aperture_fcut_cycle(SceneIndex scene_index,
                                             PhaseIndex phase_index,
                                             IterationIndex iteration_index);

  /// Install a Benders cut on the source-phase LP during the aperture
  /// backward pass.  Shared by both aperture entry points.
  ///
  /// When `expected_cut` has a value (aperture produced the richer
  /// multi-scenario cut): adds it to `src_li`, resolves when
  /// `src_phase_index > 0`, records kappa on success.  On the rare
  /// non-optimal resolve, deletes the freshly-added row and falls back to
  /// a `bcut` built from cached forward-pass state-variable reduced costs
  /// — a valid Benders underestimator that cannot make src_li infeasible.
  ///
  /// When `expected_cut` is empty (aperture itself produced no cut):
  /// installs the bcut directly without resolving.
  ///
  /// The bcut is constructed from `StateVariable::reduced_cost()` values
  /// captured by the forward pass via `capture_state_variable_values()`.
  /// Those cached values are refreshed each forward solve and never
  /// overwritten by the backward pass, so the bcut always reflects the
  /// most recent forward-pass optimum.
  [[nodiscard]] auto install_aperture_backward_cut(
      SceneIndex scene_index,
      PhaseIndex src_phase_index,
      PhaseIndex phase_index,
      int cut_offset,
      IterationIndex iteration_index,
      ColIndex src_alpha_col,
      const PhaseStateInfo& src_state,
      const PhaseStateInfo& target_state,
      std::optional<SparseRow> expected_cut,
      LinearInterface& src_li,
      const SolverOptions& opts) -> int;

  /// Phase-synchronized backward pass: processes phases one at a time,
  /// sharing optimality cuts between scenes after each phase completes.
  [[nodiscard]] auto run_backward_pass_synchronized(
      std::span<const uint8_t> scene_feasible,
      SDDPWorkPool& pool,
      const SolverOptions& opts,
      IterationIndex iteration_index) -> BackwardPassOutcome;

  /// Asynchronous scene execution: when cut_sharing == none and
  /// max_async_spread > 0, scenes run their own forward/backward
  /// iteration loops at different speeds.  The SDDPTaskKey priority
  /// (lower iteration = higher priority) self-regulates the spread.
  [[nodiscard]] auto solve_async(SDDPWorkPool& pool,
                                 const SolverOptions& fwd_opts,
                                 const SolverOptions& bwd_opts)
      -> std::expected<std::vector<SDDPIterationResult>, Error>;

public:
  // ── Iteration step helpers (public so they are independently testable)
  // These are the per-iteration building blocks that `solve()` and
  // `solve_async()` call.  Their pure-arithmetic contracts (weighted
  // bounds, convergence gate, gap_change look-back) are easier to pin
  // down with direct unit tests than via a full SDDP run.  Production
  // callers stay inside this class; external callers have no reason to
  // touch them directly.

  /// Compute and fill ir.upper_bound, ir.lower_bound, ir.scene_lower_bounds.
  void compute_iteration_bounds(SDDPIterationResult& ir,
                                std::span<const uint8_t> scene_feasible,
                                std::span<const double> weights) const;

  /// `lower_bound_mode` (#947): move the master value into
  /// `ir.lower_bound_raw`, report the running maximum of this solve in
  /// `ir.lower_bound` under `best` (unchanged under `last`), and refresh
  /// the boundary-cut accounting when the reported LB changed.
  ///
  /// @p forward: per-scene forward values taken when each scene's forward
  /// pass ended (async solve); empty = read the live phase states (sync
  /// solve, where no forward pass runs during the aggregation).
  void apply_lower_bound_mode(SDDPIterationResult& ir,
                              std::span<const uint8_t> scene_feasible,
                              std::span<const SceneForwardValues> forward = {});

  /// Fill `ir.boundary` (boundary-cut gap diagnostics) from the aggregated
  /// bounds and the forward pass's last-phase future-cost values.  No-op
  /// (inactive diagnostics) when no boundary cuts were loaded.
  /// @p forward as in `apply_lower_bound_mode`.
  void compute_boundary_gap(
      SDDPIterationResult& ir,
      std::span<const uint8_t> scene_feasible,
      std::span<const SceneForwardValues> forward = {}) const;

  /// The forward values of @p scene read from its live phase states.
  /// Call only while no forward pass of that scene runs (sync solve, or
  /// the async loop right after the scene's forward future is ready).
  [[nodiscard]] SceneForwardValues scene_forward_values(SceneIndex scene) const;

  /// Fill `ir.scene_probability_lost`: original probability mass of the
  /// scenes marked infeasible this iteration (0 when all are feasible).
  /// Shared by the synchronous and asynchronous bound aggregation.
  void compute_scene_probability_lost(
      SDDPIterationResult& ir, std::span<const uint8_t> scene_feasible) const;

  /// Log "ub_best: no eligible iteration (...)" when the filtered best-UB
  /// signal (`ub_best_signal`) found no eligible iteration.
  static void log_ub_best_no_eligible(const UbBestSignal& signal,
                                      IterationIndex iteration_index);

  /// Compute gap + gap_change, update convergence flag, update live-query
  /// atomics, log.  @p results carries the previous iterations so that
  /// gap_change can be evaluated against the look-back window before the
  /// log line is emitted — otherwise the mid-iteration log would show a
  /// stale 1.0 sentinel while the later "done" log shows the real value.
  void finalize_iteration_result(
      SDDPIterationResult& ir,
      IterationIndex iteration_index,
      const std::vector<SDDPIterationResult>& results);

  /// Write the monitoring API status file if API is enabled.
  ///
  /// @param final_status  Empty while the solve is live.  At the end of
  ///   the solve pass the terminal label (see `terminal_api_status()` or
  ///   "error"); the write is then the last one for this solve.
  void maybe_write_api_status(const std::string& status_file,
                              const std::vector<SDDPIterationResult>& results,
                              std::chrono::steady_clock::time_point solve_start,
                              SolverMonitor& monitor,
                              std::string_view final_status = {}) const;

  /// Terminal label for solver_status.json once the solve pass ends:
  /// "converged", "stalled" (stationary, but dropped apertures refused the
  /// stop), "stopped" (stop request / sentinel / callback),
  /// "simulation_ub_mismatch" or "max_iterations" (iteration budget
  /// exhausted without convergence).
  /// Not written for simulation-only runs (max_iterations == 0).
  [[nodiscard]] std::string_view terminal_api_status() const;

  /// Save cuts (combined + per-scene) after an iteration, handling infeasible
  /// scene renaming.
  void save_cuts_for_iteration(IterationIndex iteration_index,
                               std::span<const uint8_t> scene_feasible);

  /// SIGUSR1 checkpoint (signal manager): when a checkpoint request is
  /// pending, save the cuts now (per-iteration files and the combined
  /// cuts file, as at the end of a run) and continue.  Returns true when
  /// it saved.  Called at the end of an iteration (a safe point).
  bool maybe_signal_checkpoint(IterationIndex iteration_index,
                               std::span<const uint8_t> scene_feasible);

  /// One-line progress summary for SIGUSR2 (iteration, bounds, gap).
  [[nodiscard]] std::string signal_status_line() const;

private:
  // Accessor for the wrapped PlanningLP reference (avoids raw reference member)
  [[nodiscard]] PlanningLP& planning_lp() noexcept
  {
    return m_planning_lp_.get();
  }
  [[nodiscard]] const PlanningLP& planning_lp() const noexcept
  {
    return m_planning_lp_.get();
  }

  /// Convert a `SceneIndex` to the matching `SceneUid`.  Mirror
  /// of `SimulationLP::uid_of(SceneIndex)` for callers that already
  /// hold an SDDPMethod reference — avoids going through
  /// `planning_lp().simulation().uid_of(...)` at every call site.
  [[nodiscard]] SceneUid uid_of(SceneIndex si) const noexcept
  {
    return planning_lp().simulation().uid_of(si);
  }

  /// Convert a `PhaseIndex` to the matching `PhaseUid`.
  [[nodiscard]] PhaseUid uid_of(PhaseIndex pi) const noexcept
  {
    return planning_lp().simulation().uid_of(pi);
  }

  std::reference_wrapper<PlanningLP> m_planning_lp_;
  SDDPOptions m_options_;
  /// Resolved aperture task grouping (see `aperture_chunk_mode()`).
  ApertureChunkResolution m_aperture_chunk_ {};
  /// The process-wide aperture data (`ApertureDataCache::shared`):
  /// shared with the validation, the aperture ordering and the other
  /// cascade levels; nullptr without an `aperture_directory`.
  std::shared_ptr<const ApertureDataCache> m_aperture_cache_ptr_;

  /// The aperture data, or an empty cache when none is loaded.
  [[nodiscard]] const ApertureDataCache& aperture_data_cache() const noexcept
  {
    static const ApertureDataCache empty_cache {};
    return m_aperture_cache_ptr_ != nullptr ? *m_aperture_cache_ptr_
                                            : empty_cache;
  }
  /// Dropped-aperture bookkeeping (see `aperture_drop_tracker()`).
  ApertureDropTracker m_aperture_drops_ {};
  /// Repeated apertures found by `aperture_dedup` (per phase) and the
  /// solves the merge saved.
  ApertureDedupStats m_aperture_dedup_ {};
  /// Staged aperture feasibility cuts, one vector per scene (each scene's
  /// backward pass writes only its own slot — no lock needed).  Sized in
  /// `initialize_solver`; drained by `commit_pending_aperture_fcuts`.
  StrongIndexVector<SceneIndex, std::vector<PendingApertureFcut>>
      m_pending_afcuts_ {};
  std::atomic<int> m_afcuts_built_ {0};
  std::atomic<int> m_afcuts_committed_ {0};
  BackwardPhaseObserver m_backward_phase_observer_ {};
  BackwardTargetResolveFilter m_backward_target_resolve_filter_ {};
  ApertureExpectedCutFilter m_aperture_expected_cut_filter_ {};
  /// Backward cuts not installed this iteration because the cell's
  /// forward solution is at a drawn realization (`resampled` scene or a
  /// forward-drawn aperture) and no successful re-solve at the cut's own
  /// data replaced it (#1113).  Drained into
  /// `SDDPIterationResult::foreign_cuts_dropped`.
  std::atomic<int> m_foreign_cuts_dropped_ {0};
  /// Backward cuts not built because the target cell's α was still pinned
  /// at the bootstrap `[0, 0]` without a non-negativity proof
  /// (`target_future_cost_pinned`).  Drained into
  /// `SDDPIterationResult::pinned_alpha_cuts_skipped`.
  std::atomic<int> m_pinned_alpha_cuts_skipped_ {0};
  /// `forward_sampling_mode = apertures`: per-phase draw tables, built by
  /// `prepare_forward_aperture_draws` at each solve start and read-only
  /// while the forward pass runs.
  std::vector<ForwardApertureDraw> m_forward_aperture_draws_ {};
  /// `forward_pass_sampled()` of the current solve.
  bool m_forward_sampled_ {false};
  /// `stationary_ub_best_filter` before `resolve_sampled_stop_defaults`
  /// switched it to `clean` (nullopt = not switched).
  std::optional<UbBestFilter> m_ub_best_filter_before_sampled_ {};
  /// `feasibility_cut_reforward`: aperture solve cycles per (scene,
  /// phase) as (iteration, count) — PLP's `ArchContD`.  Each scene's
  /// backward thread writes only its own row.  Sized in
  /// `initialize_solver`.
  StrongIndexVector<SceneIndex, std::vector<std::pair<IterationIndex, int>>>
      m_afcut_cycles_ {};
  /// `feasibility_cut_reforward`: per-scene sequence of the cuts installed
  /// at once (unique `IterationContext::extra` of their rows).
  StrongIndexVector<SceneIndex, int> m_afcut_reforward_seq_ {};
  /// Forward solver options of the running solve, for the re-forward.
  SolverOptions m_reforward_opts_ {};

  /// Stage the cuts of one aperture cell (helper shared by the sync
  /// per-phase and the full-scene aperture backward loops).
  void stage_aperture_fcuts(SceneIndex scene_index,
                            PhaseIndex phase_index,
                            IterationIndex iteration_index,
                            ApertureFeasibilityCuts fcuts);
  LabelMaker m_label_maker_;
  scene_phase_states_t m_scene_phase_states_;
  SDDPCutManager m_cut_store_;

  /// Round-robin cursor into the eligible-cell list of
  /// `sweep_dominance_filter` (persisted across iterations so each
  /// trigger visits the next over-threshold cell).
  std::size_t m_cut_filter_cursor_ {0};

  /// Per-scene α-rebase offsets accumulated during boundary-cut load.
  ///
  /// When `SDDPOptions::boundary_cuts_mean_shift` is enabled,
  /// `load_boundary_cuts_csv` shifts each scene's boundary cut RHSs
  /// by `−c̄_scene` so the LP-side α is centred near zero.  The
  /// offsets land here so SDDP UB / LB display can re-add `c̄_scene`
  /// and present the algebraically-original physical objective —
  /// the LP itself stays in shifted space.  Indexed by `SceneIndex`;
  /// zero-filled when the shift is disabled or no cuts landed on a
  /// scene.  See `SDDPOptions::boundary_cuts_mean_shift` and the
  /// install loop in `source/sddp_boundary_cuts.cpp` for details.
  StrongIndexVector<SceneIndex, double> m_scene_alpha_offsets_;

  /// Per-scene amount of c̄ actually folded into the first-phase objective
  /// (`CutLoadResult::alpha_restitution_per_scene`: `c̄` for a single α,
  /// `p_s·c̄` for `phi_expectation`, `p_s·c̄` per source scene with cuts
  /// for multicut) — i.e. the c̄ share carried by that scene's UB and
  /// LB.  Read by the boundary-cut gap diagnostics
  /// (`SDDPIterationResult::boundary`).  Zero-filled without mean shift.
  StrongIndexVector<SceneIndex, double> m_scene_alpha_restitution_;

  /// True when boundary (terminal FutureCost) cuts were loaded — turns on
  /// the boundary-cut gap diagnostics and makes the convergence tests read
  /// the corrected gap (`SDDPIterationResult::effective_gap`).
  bool m_boundary_cuts_loaded_ {false};

  /// NVarPhi of `BoundaryCutsMode::phi_expectation` — the number of
  /// distinct plane hydrologies in the boundary-cut CSV, resolved by
  /// `initialize_solver`'s pre-scan (`boundary_cut_scene_count`) BEFORE
  /// α registration so `register_alpha_variables` can lay down the
  /// NVarPhi terminal φ_j columns.  0 = mode inactive (every other
  /// `boundary_cuts_mode`, or a missing/unreadable CSV) — the terminal
  /// layout then follows `boundary_cut_sharing` unchanged.
  std::size_t m_boundary_phi_count_ {0};

  /// Per-(scene, phase) count of consecutive forward-pass infeasibilities.
  /// Incremented when the elastic filter is used in forward_pass at (scene,
  /// phase).  Reset to 0 when the phase is solved normally (no elastic).
  /// Used by the backward pass to decide single_cut vs multi_cut mode.
  StrongIndexVector<SceneIndex, StrongIndexVector<PhaseIndex, int>>
      m_infeasibility_counter_;

  /// Per-(scene, phase) maximum kappa (condition number) across all LP
  /// solves (forward, backward, aperture).  Updated after every solve call.
  mutable StrongIndexVector<SceneIndex, StrongIndexVector<PhaseIndex, double>>
      m_max_kappa_;

  /// Per-(scene, phase) iteration index of the most recent kappa
  /// observation.  Tracked alongside ``m_max_kappa_`` so the per-iter
  /// log clause can filter to "kappa observed *this iter*" rather than
  /// re-displaying the historical max every iteration.  Default
  /// ``IterationIndex{}`` (= 0) is fine because the first solve at iter
  /// 0 will overwrite it; subsequent iters either update with a fresh
  /// observation or leave the prior iter index in place, which
  /// :meth:`current_iter_max_kappa(iter)` then rejects.
  mutable StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, IterationIndex>>
      m_max_kappa_iter_;

  /// Per-(scene, phase) max kappa of the iteration in
  /// ``m_max_kappa_iter_`` only (restarted by the first observation of
  /// a new iteration; ``record_kappa``).  ``m_max_kappa_`` stays the
  /// running max over all iterations.
  mutable StrongIndexVector<SceneIndex, StrongIndexVector<PhaseIndex, double>>
      m_iter_max_kappa_;
  /// `planning_lp().options().kappa_enabled()`, cached per solve(): false
  /// (`kappa_mode = off` everywhere) skips every kappa read and log.
  bool m_kappa_enabled_ {true};

  /// Baseline kappa seeded by an earlier solver via :meth:`seed_max_kappa`
  /// — typically the warmup-level max in a cascade run.  Folded into
  /// :meth:`global_max_kappa` so the iter log keeps the ``kappa=…``
  /// clause across cascade levels even when CPLEX barrier without
  /// crossover leaves the new level's LPs without a queryable basis.
  /// Negative sentinel ``-1.0`` means "no seed" (back-compat with
  /// standalone SDDP runs).
  mutable double m_seed_max_kappa_ {-1.0};

  /// Per-scene retry state for `SDDPOptions::forward_infeas_rollback`.
  /// Public struct definition lives in the upper public block so the
  /// `scene_retry_state()` accessor (declared above) can return it.
  /// `global_cuts_at_last_failure` is empty (`std::nullopt`) until S
  /// has been declared infeasible at least once.  Cleared back to
  /// `std::nullopt` when S retries successfully (snapshot grew).
  /// Sized once in `initialize_solver`; reset on every fresh `solve()`
  /// call.
  StrongIndexVector<SceneIndex, SceneRetryState> m_scene_retry_state_;

  bool m_initialized_ {false};

  /// Preallocated iteration vector, sized to
  /// `iteration_offset + max_iterations`.
  /// Default-constructed entries represent iterations with no
  /// user override. Populated in initialize_solver() after iteration_offset is
  /// known.
  StrongIndexVector<IterationIndex, IterationLP> m_iterations_ {};

  /// Iteration offset from hot-start cuts.  When cuts from a previous
  /// run are loaded, the solver starts numbering new iterations after
  /// the highest iteration found in the loaded cuts, avoiding name
  /// collisions.
  IterationIndex m_iteration_offset_ {};

  /// Cross-level seed history installed by
  /// :func:`seed_prior_bounds`.  Each element is one (UB, LB) pair
  /// from a recent iter of the previous cascade level, ordered
  /// oldest-first; the last element is the previous level's most
  /// recent iter.  Consumed by ``finalize_iteration_result`` (sync)
  /// and the async gap_change site at ``sddp_iteration.cpp:1846``
  /// — those walk a combined index over ``[seed ⧺ results]`` so
  /// the new level's first ``stationary_window`` iters can still
  /// resolve a windowed lookback target.  Empty when this solver
  /// is not the second-or-later level of a cascade.  See setter
  /// docstring for the convergence-safety rationale (pair with
  /// min_iterations >= 2).
  std::vector<PriorIterBounds> m_seed_prior_history_ {};

  /// Best (largest) finite master value of this solve — the running
  /// maximum behind `lower_bound_mode = best` (#947).  Reset by solve().
  std::optional<double> m_best_lower_bound_ {};

  // ── Stop / callback machinery ──
  SDDPIterationCallback m_iteration_callback_ {};
  ForwardPhaseObserver m_forward_phase_observer_ {};
  ForwardInfeasibilityInjector m_forward_infeasibility_injector_ {};
  ForwardSolvedObserver m_forward_solved_observer_ {};

  // ── Cut-validity oracle (`cut_audit_oracle`, diagnostic) ──
  /// Built by `init_cut_oracle` when the option is not `off`.
  std::unique_ptr<SddpCutOracle> m_cut_oracle_ {};
  /// The first audit of a solve covers every installed row (hot-start,
  /// inherited and shared cuts included); later ones the iteration's own.
  bool m_cut_oracle_first_audit_ {true};
  /// Set when the oracle failed (e.g. the case exceeds its size guards):
  /// it is switched off for the rest of the solve.
  std::atomic<bool> m_cut_oracle_failed_ {false};

  // ── Cut sign check (`cut_sign_check`) ──
  /// Totals of this solve; cleared at the start of `solve()`.
  CutSignReport m_cut_sign_total_ {};
  std::atomic<bool> m_stop_requested_ {false};
  /// Warn-once flags of the stop files ignored under
  /// `api_stop_auth = owner` (`stop_file_requested`).
  mutable std::atomic<bool> m_sentinel_warned_ {false};
  mutable std::atomic<bool> m_api_stop_warned_ {false};
  /// When true, should_stop() returns false (simulation pass ignores stops).
  /// Atomic: the orchestrator toggles it (solve_async) while forward-pass
  /// worker threads read it (sddp_forward_pass.cpp) — TSan-confirmed race.
  std::atomic<bool> m_in_simulation_ {false};
  /// `shared_root_phase = auto` passed its start-up check (and no
  /// per-iteration guard has failed since).  Written at start-up and
  /// between passes only.
  bool m_shared_root_enabled_ {false};
  /// Probability ratio p_s / p_leader of each scene (shared root).
  std::vector<double> m_shared_root_ratio_ {};
  /// Per scene: the phase-0 objective (physical $, p_s folded) adopted
  /// from the leader in the current training forward pass; nullopt when
  /// the scene solved its own phase 0.  Read by the lower bound and the
  /// backward pass; reset at every forward dispatch.
  std::vector<std::optional<double>> m_shared_root_lb_ {};
  /// The current forward dispatch runs phase 0 once (log labels only).
  std::atomic<bool> m_shared_root_pass_ {false};
  std::atomic<std::size_t> m_shared_root_adoptions_ {0};
  /// This solve skips the training: no state variables
  /// (`stateless_single_pass_applies`).  Set at the start of `solve()`,
  /// read-only while the passes run.
  bool m_stateless_pass_ {false};
  /// No state link and no loaded cut at the start of this solve, not
  /// `stationary` (`stateless_gap_stop_applies`): an exact 0 gap stops
  /// the training
  /// (`ConvergenceCheck::stateless_gap_ok`).  Set at the start of
  /// `solve()`.
  bool m_stateless_problem_ {false};
  /// No state link in any (scene, phase) (`no_state_links`): the cuts
  /// are constants, `cut_dedup = stateless` applies.  Set at the start
  /// of `solve()`.
  bool m_no_state_links_ {false};
  /// `solve_async` only (empty otherwise): 1 for the scenes whose
  /// simulation pass was submitted (`scene_in_simulation`).  Sized before
  /// any task runs; the orchestrator sets a scene's element before it
  /// submits that scene's simulation task (the submit orders the write
  /// before the task's reads) and no task reads another scene's element.
  std::vector<uint8_t> m_async_sim_scenes_ {};
  /// The simulation pass runs after a stop ended training (see
  /// `backtrack_stop_requested`).  Atomic: read by forward-pass workers.
  std::atomic<bool> m_sim_after_stop_ {false};
  /// One-shot latch for the `integer_cuts=none` × integer-bearing-cell
  /// WARN (the cut is built `strengthened` there — sddip doc §1).
  /// Atomic: the backward pass runs one task per scene
  /// (`backward_pass_single_phase` on pool threads).
  std::atomic<bool> m_mip_flat_cut_warned_ {false};
  /// Per (scene, phase): the backward target LP carries integer columns
  /// (-1 = not looked at yet, 0 = no, 1 = yes).  Read under
  /// `integer_cuts = none`, where such a cell gets the strengthened cut.
  /// Each scene's backward thread writes only its own row.  Sized in
  /// `initialize_solver`.
  StrongIndexVector<SceneIndex, std::vector<std::int8_t>>
      m_cell_integer_cols_ {};
  /// The elastic price blend (`elastic_energy_alpha` < 1) logged its
  /// base_cost once at INFO (first elastic solve of the run).
  std::atomic<bool> m_elastic_base_logged_ {false};
  /// Two-phase simulation flag: false during Pass 1 (fcut collection, no
  /// crossover, no write_out), true during Pass 2 (crossover on, inline
  /// write_out fused into each cell's solve task).  Always false outside
  /// the simulation pass; the forward-pass body branches on this flag to
  /// decide whether to emit parquet shards and to gate the per-cell elastic-
  /// recovery logic.
  bool m_sim_write_enabled_ {false};

  /// Forward elastic repairs accepted (`forward_accept_elastic`) since
  /// the last iteration summary.
  std::atomic<int> m_forward_accepts_ {0};
  /// NUMERICAL_ACCEPTs (`forward_tolerance_factor` /
  /// `forward_roundoff_factor`) since the last iteration summary:
  /// forward (scene, phase) solves and backward aperture solves.
  std::atomic<int> m_forward_numerical_accepts_ {0};
  std::atomic<int> m_aperture_numerical_accepts_ {0};

  /// Read and reset the NUMERICAL_ACCEPT counters into @p ir and return
  /// the iteration-summary clause (empty when both are 0).
  [[nodiscard]] std::string take_numerical_accepts(SDDPIterationResult& ir);
  /// Cells whose warm forward guard armed a cold solve since the last
  /// iteration summary (`forward_warm_fallback_ratio`).
  std::atomic<int> m_forward_warm_guard_trips_ {0};
  /// Cells whose backward warm guard armed a cold chain start since the
  /// last iteration summary (`backward_warm_fallback_ratio`).
  std::atomic<int> m_backward_warm_guard_trips_ {0};
  /// Outcome of the simulation-vs-training upper bound check
  /// (`simulation_ub_check`): true = the simulation upper bound departed
  /// from the last training one by more than `convergence_tol`; nullopt =
  /// the check did not run (off, no simulation or no training iteration).
  std::optional<bool> m_sim_ub_mismatch_ {};
  /// The training ended as stalled on dropped apertures
  /// (`ConvergenceStop::stalled`); reset by every solve.
  std::atomic<bool> m_training_stalled_ {false};

  // ── Atomic live-query state ──
  //
  // One `std::atomic<std::shared_ptr<LiveMetrics>>` replaces five
  // independent atomics (iteration, gap, lb, ub, converged) so that
  // cross-thread readers see a coherent snapshot.  Per-iteration the
  // writer allocates a fresh LiveMetrics and publishes the pointer;
  // readers acquire the current pointer and deref its fields.
  //
  // `m_current_pass_` and `m_scenes_done_` stay as separate atomics:
  // they change at a different rate (per-pass / per-scene-finish) and
  // don't belong in the per-iteration snapshot cadence.
  compat::atomic_shared_ptr<LiveMetrics> m_live_metrics_ {
      std::make_shared<LiveMetrics>()};
  std::atomic<SDDPPass> m_current_pass_ {SDDPPass::idle};
  std::atomic<int> m_scenes_done_ {0};  ///< Scenes completed in current pass

  /// Publish a fresh live-metrics snapshot.  Writer is always the
  /// main iteration thread; readers use acquire semantics via
  /// `live_metrics_()` / the live-query accessors above.
  void publish_live_metrics_(const LiveMetrics& metrics) noexcept
  {
    m_live_metrics_.store(std::make_shared<LiveMetrics>(metrics),
                          std::memory_order_release);
  }

  /// Mutate a single field of the live-metrics snapshot while leaving
  /// the others unchanged.  Used by early-converge writers (line 364
  /// etc. of sddp_iteration.cpp) that only want to flip `converged`.
  /// The read-modify-write is safe because the writer is still the
  /// single main iteration thread.
  template<class Mutator>
  void update_live_metrics_(Mutator&& mutator) noexcept
  {
    auto current = m_live_metrics_.load(std::memory_order_acquire);
    auto next = std::make_shared<LiveMetrics>(*current);
    std::invoke(std::forward<Mutator>(mutator), *next);
    m_live_metrics_.store(std::move(next), std::memory_order_release);
  }

  /// Helper: acquire-load the current live-metrics snapshot.  Never
  /// returns nullptr because the default-initialised member value is
  /// always a valid shared_ptr.
  [[nodiscard]] auto live_metrics_() const noexcept
      -> std::shared_ptr<LiveMetrics>
  {
    return m_live_metrics_.load(std::memory_order_acquire);
  }
  PhaseGridRecorder m_phase_grid_;  ///< Per-(iter,scene,phase) activity grid

  // ── BendersCut: wraps elastic-filter LP solves via the work pool ──
  /// Constructed with null pool; updated in solve() once the pool is created.
  /// Uses m_aux_pool_ (AdaptiveWorkPool) for LP solve monitoring.
  BendersCut m_benders_cut_;

  /// Non-owning pointer to the SDDP work pool (SDDPWorkPool) created in
  /// solve().  Uses SDDPTaskKey for tuple-based priority ordering.
  /// Set to non-null while solve() is running; reset to nullptr on return.
  /// Used by resolve_via_pool() and resolve_clone_via_pool().
  SDDPWorkPool* m_pool_ {nullptr};

  /// Tier-2 LP-solve executor (seam).  Wraps `m_pool_` today; later steps
  /// swap the engine behind it.  Kept in sync with `m_pool_` via set_pool().
  SolverTier m_solver_tier_ {};

  /// Non-owning pointer to the auxiliary AdaptiveWorkPool used by
  /// BendersCut (elastic LP solves) and LpDebugWriter (gzip compression).
  /// Separate from m_pool_ so that those helpers continue to use the
  /// simple int64_t key while the main SDDP LP solves use SDDPTaskKey.
  AdaptiveWorkPool* m_aux_pool_ {nullptr};

  /// LP debug writer — active when lp_debug is enabled and log_directory is
  /// set.  Initialised at the start of solve() and drained at the end.
  LpDebugWriter m_lp_debug_writer_ {};

  /// PLP-style feasibility-cut debug log (`gtopt_fcut.log`, the
  /// `plpfact.log` analogue) — armed at the start of solve() when
  /// `SDDPOptions::fcut_log` is set and `log_directory` is non-empty.
  /// Mutex-serialised: the forward passes run scene-parallel and each
  /// event record must land atomically.
  FcutLogWriter m_fcut_log_ {};

  /// Aperture-failure and infeasibility-loop dumps (behind a pointer:
  /// atomics and a mutex, SDDPMethod stays movable).
  std::unique_ptr<SddpDumpWriter> m_dump_writer_ {
      std::make_unique<SddpDumpWriter>(),
  };
  std::unique_ptr<ApertureFailureStats> m_aperture_failure_stats_ {
      std::make_unique<ApertureFailureStats>(),
  };
};

// ─── SDDPPlanningMethod ─────────────────────────────────────────────────────

/**
 * @class SDDPPlanningMethod
 * @brief Adapter that wraps SDDPMethod behind the PlanningMethod interface
 */
class SDDPPlanningMethod final : public PlanningMethod
{
public:
  explicit SDDPPlanningMethod(SDDPOptions opts = {}) noexcept;

  [[nodiscard]] auto solve(PlanningLP& planning_lp, const SolverOptions& opts)
      -> std::expected<int, Error> override;

  /// Access the last iteration results (valid after solve())
  [[nodiscard]] const auto& last_results() const noexcept
  {
    return m_last_results_;
  }

  /// The SDDP options this method runs with (as `make_planning_method`
  /// built them from the planning options).
  [[nodiscard]] constexpr const SDDPOptions& sddp_options() const noexcept
  {
    return m_sddp_opts_;
  }

private:
  SDDPOptions m_sddp_opts_;
  std::vector<SDDPIterationResult> m_last_results_ {};
};

}  // namespace gtopt
