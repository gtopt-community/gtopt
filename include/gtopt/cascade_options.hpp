/**
 * @file      cascade_options.hpp
 * @brief     Cascade solver configuration: transitions, levels, and options
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <gtopt/ampl_options.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_options.hpp>

namespace gtopt
{

/**
 * @brief Transition configuration: how a cascade level receives
 *        information from the previous level.
 */
struct CascadeTransition
{
  /// Carry forward optimality cuts (Benders cuts) from previous level.
  /// The value controls when inherited cuts are dropped ("forgotten"):
  ///   - absent or 0: do not inherit
  ///   - -1:          inherit and keep forever
  ///   - N > 0:       inherit but forget after N training iterations,
  ///                  then re-solve with only self-generated cuts
  OptInt inherit_optimality_cuts {};
  /// Carry forward the previous level's feasibility cuts (the rows
  /// `Σ gᵢ·xᵢ ≥ e` on the state variables, no α term, that the backward
  /// pass adds when a phase is infeasible at a trial state — hard rules
  /// such as irrigation agreements or minimum flows).  Same values as
  /// `inherit_optimality_cuts`:
  ///   - absent or 0: do not inherit (the default; the level regenerates
  ///                  them, or a MIP / single-phase level never sees them)
  ///   - -1:          inherit and keep forever
  ///   - N > 0:       inherit but forget after N training iterations
  ///                  (when both are positive they must be equal: one
  ///                  forget pass drops both sets)
  /// Independent of `inherit_optimality_cuts`: either set can be handed
  /// over alone.
  OptInt inherit_feasibility_cuts {};
  /// What to do with an inherited cut whose state key does not resolve
  /// in this level's LP (a renumbered, aggregated or dropped element):
  /// `"skip_cut"` (default) drops the whole cut, which keeps the
  /// inherited set a valid relaxation; `"drop"` (the behaviour before
  /// 2026-11) drops only the coefficient and keeps the cut — it is then
  /// evaluated at a zero state and can over-tighten; `"error"` fails the
  /// level.  See `CutMissingKeyMode`.
  OptName inherit_cuts_missing_key {};
  /// How an inherited cut's state key is matched in this level:
  /// `"uid_or_name"` (default) by uid, then by the element name recorded
  /// in the cut file (a renumbered element keeps its cuts); `"uid"` by
  /// uid only (the behaviour before 2026-11).  See `CutKeyMatchMode`.
  OptName inherit_cuts_key_match {};
  /// A key whose uid resolves but names a DIFFERENT element than the
  /// cut was written on (a reused uid): `"error"` (default) fails the
  /// level, `"warn"` re-resolves it by name.  See `CutKeyMismatchMode`.
  OptName inherit_cuts_key_mismatch {};
  /// CSV state map of this transition (relative paths resolve against
  /// the input directory): rows
  /// `from_class,from_var,from_uid,to_class,to_var,to_uid,coeff` meaning
  /// `x_prev[from] = Σ coeff · x_this[to]` (a `*` var maps every var).
  /// An inherited cut `α ≥ a + bᵀx_prev` is installed as
  /// `α ≥ a + (Mᵀb)ᵀx_this`.  `gtopt-net reduce` writes one
  /// (`state_map.csv`) for its aggregated corridors.
  OptName inherit_cuts_state_map_file {};
  /// Fraction of the inherited cuts that may be lost (unresolved keys,
  /// unknown phases or scenes) before the load logs at ERROR level
  /// (default 0.10).
  OptReal inherit_cuts_max_loss {};
  /// Relative tolerance of the inherited-bound check: after the level's
  /// first iteration, an inherited lower bound above the upper bound by
  /// more than this (relative to |UB|) is reported as a WARNING naming the
  /// transition (default 1e-4; negative disables the check).
  OptReal inherit_cuts_lb_tol {};
  /// What the level does when the inherited-bound check above fails:
  /// `"warn"` (default) logs it and keeps the cuts (the level iterates on
  /// and its gap may be negative), `"purge"` drops every cut and
  /// re-solves the level with its own cuts only.  LB above UB never stops
  /// the cascade.  See `InheritCutsLbFailedMode` (internal #1100).
  OptName inherit_cuts_lb_failed {};
  /// Network losses this level serves as demand: `"none"` (default) or
  /// `"previous_level"` — after the previous active level finishes, its
  /// line flows give `loss_l = R_l/V_l²·f_l²` and one factor per (stage,
  /// block), `Σ_s p_s Σ_l loss / Σ_s p_s Σ_d served`, added to the
  /// `Demand.lossfactor` of every demand of THIS level (battery-charge and
  /// pump loads excluded).  For a level solved without line losses: on a
  /// level whose lines model losses it is ignored with a warning.  See
  /// `DemandLossEstimateMode`, `DemandLossEstimate`.
  OptName demand_loss_estimate {};
  /// Multiplier of that factor (default 1.0), e.g. to make up for the lines
  /// a reduced network removed.
  OptReal demand_loss_scale {};

  void merge(const CascadeTransition& opts)
  {
    merge_opt(inherit_optimality_cuts, opts.inherit_optimality_cuts);
    merge_opt(inherit_feasibility_cuts, opts.inherit_feasibility_cuts);
    merge_opt(inherit_cuts_missing_key, opts.inherit_cuts_missing_key);
    merge_opt(inherit_cuts_key_match, opts.inherit_cuts_key_match);
    merge_opt(inherit_cuts_key_mismatch, opts.inherit_cuts_key_mismatch);
    merge_opt(inherit_cuts_state_map_file, opts.inherit_cuts_state_map_file);
    merge_opt(inherit_cuts_max_loss, opts.inherit_cuts_max_loss);
    merge_opt(inherit_cuts_lb_tol, opts.inherit_cuts_lb_tol);
    merge_opt(inherit_cuts_lb_failed, opts.inherit_cuts_lb_failed);
    merge_opt(demand_loss_estimate, opts.demand_loss_estimate);
    merge_opt(demand_loss_scale, opts.demand_loss_scale);
  }
};

/**
 * @brief Solver options for one cascade level.
 */
struct CascadeLevelMethod
{
  /// Layer @p b onto @p a (creating it when unset): optional fields and
  /// the non-sentinel non-optional ones (`SolverOptions::merge_pass`).
  static void merge_solver_opts(std::optional<SolverOptions>& a,
                                const std::optional<SolverOptions>& b)
  {
    if (!b.has_value()) {
      return;
    }
    if (a.has_value()) {
      a->merge_pass(*b);
    } else {
      a = b;
    }
  }

  /// Maximum iterations for this level.
  OptInt max_iterations {};
  /// Minimum iterations before convergence can be declared.
  OptInt min_iterations {};
  /// Aperture UIDs for this level (nullopt = inherit, empty = Benders).
  std::optional<Array<Uid>> apertures {};
  /// First-N selector for this level (nullopt = inherit).
  /// See `SddpOptions::num_apertures` for full semantics — paired with
  /// the wettest-first sort applied to `Phase::apertures` by `plp2gtopt`,
  /// `num_apertures = N` picks N per phase of the wetness order at this
  /// level, by the level's `aperture_selection_mode` (cascade default
  /// `stride`).
  OptInt num_apertures {};
  /// Aperture selection rule for this level (nullopt = inherit).
  /// One of `"strata"`, `"strata_probability"`, `"head"`, `"stride"` /
  /// `"interleave"` /
  /// `"spread"`, or `"tail"` / `"last"`.  Unset, the level inherits
  /// `cascade_options.sddp_options.aperture_selection_mode`, else an
  /// explicitly set global `sddp_options.aperture_selection_mode`, else
  /// `strata` — the default since gtopt 1.5.0, as for plain SDDP (see
  /// `PlanningOptionsLP::cascade_default_aperture_selection_mode`).
  /// See `SddpOptions::aperture_selection_mode` for full semantics.
  OptName aperture_selection_mode {};
  /// Per-level quantile aperture selection (nullopt = inherit base
  /// ``SDDPOptions::aperture_quantile``).  The exceedance probability in
  /// [0, 1] of the hydrology ``num_apertures`` keeps (0.10 = P10).  A
  /// level that sets ``aperture_selection_mode`` but not this field
  /// uses its own mode (an inherited quantile is dropped).
  OptReal aperture_quantile {};
  /// Representative forward scene (nullopt = every scene).  Only ``1``
  /// is accepted: the level keeps ONE scene of the simulation — the one
  /// holding the source scenario of the first phase's selected aperture
  /// (``num_apertures`` / ``aperture_selection_mode`` /
  /// ``aperture_quantile``), else the first active scene — and its
  /// forward pass runs the selected aperture hydrology
  /// (``forward_sampling_mode = apertures`` for this level), so the
  /// forward and the backward solve the same inflows.  With
  /// ``num_apertures = 1`` the level is a deterministic (nested) Benders
  /// whose bounds meet (LB = UB) at convergence.  The next level
  /// installs this level's inherited cuts on EVERY one of its scenes.
  OptInt forward_scenes {};
  /// Aperture re-solve mode for this level (nullopt = inherit base
  /// ``SDDPOptions::aperture_solve_mode``).  Small single-bus levels
  /// (warmup / uninodal) win with ``"warm"`` (basis reuse across a serial
  /// chunk); the large multi-bus levels (transport / full_network) are
  /// net-negative under warm-start and should use ``"reduced_cost"`` (cold
  /// barrier, no crossover) so chunks can be split for parallelism.
  OptName aperture_solve_mode {};
  /// Aperture task grouping for this level (nullopt = inherit base
  /// ``SDDPOptions::aperture_chunk_mode``): ``"per_scene"`` (default; all
  /// apertures of a scene in one serial task, warm-start reuse, caps
  /// parallelism at S tasks), ``"per_aperture"`` (one cold task per
  /// aperture) or ``"chunked"`` (``aperture_chunk_size`` = K per task).
  /// Setting a non-``chunked`` mode here drops an inherited K.
  OptName aperture_chunk_mode {};
  /// Apertures per task for ``aperture_chunk_mode = "chunked"`` at this
  /// level (nullopt = inherit base ``SDDPOptions::aperture_chunk_size``).
  /// Legacy: set alone (without ``aperture_chunk_mode``) the integer still
  /// selects the level's mode (deprecated): ``-1`` → per_scene, ``1`` →
  /// per_aperture, ``K > 1`` → chunked K, ``0`` → default per_scene —
  /// unless the inherited mode is already ``chunked`` and K > 0, in which
  /// case only K changes.
  OptInt aperture_chunk_size {};
  /// Number of dual-shared cuts re-solved exactly under
  /// ``aperture_solve_mode = "screened"`` for this level (nullopt =
  /// inherit base ``SDDPOptions::aperture_screen_count``).  Ignored by
  /// every other mode.
  OptInt aperture_screen_count {};
  /// Seed each iteration's first aperture from the previous iteration's
  /// first-aperture basis for this level (nullopt = inherit base
  /// ``SDDPOptions::aperture_seed_basis``).  Acts for every
  /// basis-capable (vertex) mode, i.e. all modes except
  /// ``reduced_cost``.
  OptBool aperture_seed_basis {};
  /// Handling of proven-infeasible apertures for this level (nullopt =
  /// inherit base ``SDDPOptions::aperture_infeasibility``):
  /// ``"drop"``, ``"feasibility_cut"`` (alias ``"fcut"``) or
  /// ``"feasibility_cut_reforward"`` (alias ``"reforward"``).
  OptName aperture_infeasibility {};
  /// Share aperture feasibility cuts across scenes for this level
  /// (nullopt = inherit base ``SDDPOptions::aperture_fcut_sharing``).
  OptBool aperture_fcut_sharing {};
  /// Proven-infeasible drops per (scene, phase, aperture) before the
  /// aperture switches to feasibility cuts on this level (nullopt =
  /// inherit base ``SDDPOptions::aperture_fcut_after_drops``).  The
  /// counters restart at every level.
  OptInt aperture_fcut_after_drops {};
  /// Iterations (counted from this level's first one) whose aperture
  /// re-forward covers phases s-1..s only, under
  /// ``aperture_infeasibility = feasibility_cut_reforward`` (nullopt =
  /// inherit base ``SDDPOptions::aperture_fcut_reduced_iterations``).
  OptInt aperture_fcut_reduced_iterations {};
  /// Handling of a timed-out aperture on this level (nullopt = inherit
  /// base ``SDDPOptions::aperture_timeout_retry``): ``"elastic"`` (the
  /// elastic filter with barrier + crossover) or ``"none"`` (dropped).
  OptName aperture_timeout_retry {};
  /// Adaptive warm aperture time-out factor k on this level (nullopt =
  /// inherit base ``SDDPOptions::aperture_timeout_barrier_factor``): a
  /// warm aperture solve gets k x the cell's cold barrier + crossover
  /// time, capped by ``aperture_timeout``; 0 = off.
  OptReal aperture_timeout_barrier_factor {};
  /// Warm time-outs of a (scene, phase) cell after which its apertures go
  /// straight to barrier + crossover on this level (nullopt = inherit base
  /// ``SDDPOptions::aperture_barrier_after_timeouts``); 0 = off.
  OptInt aperture_barrier_after_timeouts {};
  /// Shortest adaptive warm aperture time-out on this level [s] (nullopt =
  /// inherit base ``SDDPOptions::aperture_timeout_floor``).
  OptReal aperture_timeout_floor {};
  /// One warm dual try per backward pass for a cell on barrier (nullopt =
  /// inherit base ``SDDPOptions::aperture_barrier_reset``).
  OptBool aperture_barrier_reset {};
  /// Convergence tolerance for this level.
  OptReal convergence_tol {};
  /// Stationary-gap tolerance for this level (nullopt = inherit base).
  /// Per-level override of ``SDDPOptions::stationary_tol``: plp2gtopt
  /// emits looser values for early cascade levels (e.g. 4 % at warmup,
  /// 2 % at uninodal) so they can early-exit on a wide stationary
  /// plateau without waiting for the strict ``1 %`` tail levels need.
  OptReal stationary_tol {};
  /// LB stall tolerance of the ``ub_lb`` stationary stop at this
  /// level (nullopt = inherit base ``SDDPOptions::stationary_lb_tol``).
  OptReal stationary_lb_tol {};
  /// Accept this level's stationary stop on an iteration that built
  /// aperture feasibility cuts (nullopt = inherit base
  /// ``SDDPOptions::stationary_stop_with_fcuts``).
  OptBool stationary_stop_with_fcuts {};
  /// Number of consecutive iterations Δgap must stay below
  /// ``stationary_tol`` before stationary convergence trips (nullopt =
  /// inherit base ``SDDPOptions::stationary_window``).  Looser early
  /// levels can use a shorter window (e.g. 2) to short-circuit on a
  /// shallow plateau; the tail level may want a stricter window (e.g.
  /// 8) to filter sampling noise.
  OptInt stationary_window {};
  /// Bound(s) the stationary stop watches at this level (nullopt =
  /// inherit base ``SDDPOptions::stationary_bound``): ``"ub_lb"``,
  /// ``"ub_best_lb"``, ``"ub_best"``, ``"ub"``, ``"lb"``, ``"either"``,
  /// ``"both"`` or
  /// ``"off"``
  /// (``StationaryBound``).
  OptName stationary_bound {};
  /// Best-UB eligibility filter at this level (nullopt = inherit base
  /// ``SDDPOptions::stationary_ub_best_filter``): ``"none"`` or
  /// ``"clean"`` (``UbBestFilter``, #975).
  OptName stationary_ub_best_filter {};
  /// Largest effective gap of a best-UB eligible iteration at this level
  /// (nullopt = inherit base ``SDDPOptions::stationary_ub_best_max_gap``).
  OptReal stationary_ub_best_max_gap {};
  /// Whether this level's stationary window counts the seeded
  /// previous-level iterations (nullopt = inherit base
  /// ``SDDPOptions::stationary_window_scope``): ``"cumulative"`` or
  /// ``"level"`` (``StationaryWindowScope``).
  OptName stationary_window_scope {};
  /// Elastic-cut mode override for this level (nullopt = inherit base
  /// ``SDDPOptions::elastic_mode``).  Warmup is typically fine with
  /// ``single_cut`` while ``full_network`` benefits from ``multi_cut``
  /// once aperture coverage is broad enough to justify the extra cut
  /// rows.  String matches the JSON enum spelling.
  OptName elastic_mode {};
  /// Elastic-cut penalty override for this level in $/MWh of
  /// elastic-state violation (nullopt = inherit base
  /// ``SDDPOptions::elastic_penalty``).  Lower at warmup (looser
  /// feasibility) and tighter at full_network (penalty must be
  /// commensurate with the physical-cost scale).
  OptReal elastic_penalty {};
  /// Forward-pass solver options for this level, layered on the base
  /// ``sddp_options.forward_solver_options`` with
  /// ``SolverOptions::merge`` semantics: the OPTIONAL fields this level
  /// sets win (tolerances, ``mip_gap``, ``time_limit``, ``scaling``,
  /// ``barrier_solver``, ``mip_lp_algorithm``, ``mip_heuristic_effort``,
  /// …); ``algorithm`` / ``threads`` / ``crossover`` are not
  /// per-level (same as the base merge).  nullopt = inherit.
  std::optional<SolverOptions> forward_solver_options {};
  /// Backward-pass counterpart of ``forward_solver_options``.
  std::optional<SolverOptions> backward_solver_options {};
  /// Cut file loaded into THIS level only (nullopt = the base
  /// ``sddp_options.cuts_input_file`` applies, as before).  The cascade
  /// loads it itself after the inherited cuts, without ``--recover``,
  /// with the iteration indices shifted past every cut already in the
  /// level so the two sets never share a cut key.  Setting it (even to
  /// ``""``) replaces the base ``cuts_input_file`` at this level, so
  /// ``""`` keeps a base hot-start file away from a reduced level.
  /// Relative paths resolve against ``input_directory``.
  OptName cuts_input_file {};
  /// Forward-only level (nullopt = inherit): no training iteration
  /// (`max_iterations = 0`), no per-iteration / simulation cut saving;
  /// the level runs its simulation pass on the cuts it inherited or
  /// loaded and writes its output (unless it skips the simulation pass
  /// as an intermediate level).  Same meaning as the global
  /// ``sddp_options.simulation_mode``, which a level cannot switch off.
  OptBool simulation_mode {};
  /// Mixed LP algorithm schedule of this level (nullopt = inherit base
  /// ``SDDPOptions::algorithm_switch_iteration``): from the level's
  /// N-th iteration on (counted from the level's first iteration) both
  /// passes solve with ``algorithm_after_switch`` warm-started from the
  /// saved bases; 0 = off.
  OptInt algorithm_switch_iteration {};
  /// LP algorithm after the switch on this level (nullopt = inherit base
  /// ``SDDPOptions::algorithm_after_switch``): ``"dual"``, ``"primal"``,
  /// ``"barrier"`` or ``"default"`` (``LPAlgo``).
  OptName algorithm_after_switch {};
  /// Solve a deterministic phase 0 once at this level (nullopt = inherit
  /// base ``SDDPOptions::shared_root_phase``): ``"off"`` or ``"auto"``
  /// (``SharedRootPhase``).
  OptName shared_root_phase {};

  void merge(const CascadeLevelMethod& opts)
  {
    merge_opt(max_iterations, opts.max_iterations);
    merge_opt(min_iterations, opts.min_iterations);
    merge_opt(apertures, opts.apertures);
    merge_opt(num_apertures, opts.num_apertures);
    merge_opt(aperture_selection_mode, opts.aperture_selection_mode);
    merge_opt(aperture_quantile, opts.aperture_quantile);
    merge_opt(forward_scenes, opts.forward_scenes);
    merge_opt(aperture_solve_mode, opts.aperture_solve_mode);
    merge_opt(aperture_chunk_mode, opts.aperture_chunk_mode);
    merge_opt(aperture_chunk_size, opts.aperture_chunk_size);
    merge_opt(aperture_screen_count, opts.aperture_screen_count);
    merge_opt(aperture_seed_basis, opts.aperture_seed_basis);
    merge_opt(aperture_infeasibility, opts.aperture_infeasibility);
    merge_opt(aperture_fcut_sharing, opts.aperture_fcut_sharing);
    merge_opt(aperture_fcut_after_drops, opts.aperture_fcut_after_drops);
    merge_opt(aperture_fcut_reduced_iterations,
              opts.aperture_fcut_reduced_iterations);
    merge_opt(aperture_timeout_retry, opts.aperture_timeout_retry);
    merge_opt(aperture_timeout_barrier_factor,
              opts.aperture_timeout_barrier_factor);
    merge_opt(aperture_barrier_after_timeouts,
              opts.aperture_barrier_after_timeouts);
    merge_opt(aperture_timeout_floor, opts.aperture_timeout_floor);
    merge_opt(aperture_barrier_reset, opts.aperture_barrier_reset);
    merge_opt(convergence_tol, opts.convergence_tol);
    merge_solver_opts(forward_solver_options, opts.forward_solver_options);
    merge_solver_opts(backward_solver_options, opts.backward_solver_options);
    merge_opt(stationary_tol, opts.stationary_tol);
    merge_opt(stationary_lb_tol, opts.stationary_lb_tol);
    merge_opt(stationary_stop_with_fcuts, opts.stationary_stop_with_fcuts);
    merge_opt(stationary_window, opts.stationary_window);
    merge_opt(stationary_bound, opts.stationary_bound);
    merge_opt(stationary_ub_best_filter, opts.stationary_ub_best_filter);
    merge_opt(stationary_ub_best_max_gap, opts.stationary_ub_best_max_gap);
    merge_opt(stationary_window_scope, opts.stationary_window_scope);
    merge_opt(elastic_mode, opts.elastic_mode);
    merge_opt(elastic_penalty, opts.elastic_penalty);
    merge_opt(cuts_input_file, opts.cuts_input_file);
    merge_opt(simulation_mode, opts.simulation_mode);
    merge_opt(algorithm_switch_iteration, opts.algorithm_switch_iteration);
    merge_opt(algorithm_after_switch, opts.algorithm_after_switch);
    merge_opt(shared_root_phase, opts.shared_root_phase);
  }
};

/**
 * @brief One cascade level configuration.
 *
 * LP is automatically rebuilt when `model_options` is present.
 * When absent, the previous level's LP and solver are reused.
 */
struct CascadeLevel
{
  /// Unique identifier for this level.
  OptUid uid {};
  /// Human-readable level name (for logging).
  OptName name {};
  /// When `false`, the level is skipped entirely by the cascade solver:
  /// no LP is built, no solver runs, and no state/cuts are produced for
  /// downstream levels.  Intended for quickly disabling a level in
  /// configuration without removing it (useful for boundary tests and
  /// partial runs).  Default: `true` (active).
  OptBool active {};
  /// Model overrides for this level (absent → reuse previous LP).
  std::optional<ModelOptions> model_options {};
  /// How `model_options` resolve for this level: `"cumulative"` merges
  /// onto the previous level's effective options, `"base"` onto the
  /// cascade base only.  Unset → `CascadeOptions::model_options_inherit`
  /// (default `"cumulative"`).  See `ModelOptionsInherit`.
  OptName model_options_inherit {};
  /// Optional path to a Planning JSON whose ``system`` (bus_array,
  /// line_array, component bus refs) replaces the parent planning's
  /// system for this level only.  Used by the cascade-reduced mode: the
  /// reducer emits per-level reduced JSONs and this field points each
  /// cascade level at its dedicated one.  Resolution: tried as-is from
  /// the current working directory first, then under
  /// ``options.input_directory`` as a fallback.  Only ``.system`` is
  /// taken from the loaded JSON; its ``.options`` and ``.simulation``
  /// blocks are deliberately ignored — the cascade level's
  /// ``model_options`` overlay remains authoritative.
  OptName system_file {};
  /// Optional path to a Planning JSON whose ``system`` (and its
  /// ``options.model_options``) is used as the **aperture system** for
  /// this level's SDDP backward pass — the simplified model solved per
  /// aperture, distinct from this level's forward ``system_file`` /
  /// ``model_options``.  Resolution chain (highest first):
  /// ``Phase::aperture_system_file`` → this field →
  /// ``sddp_options.aperture_system_file`` → regular forward system.
  /// The parent ``simulation`` is reused; the reduced system must keep
  /// the same reservoir/storage/α inter-phase state elements (by ``uid``).
  OptName aperture_system_file {};
  /// Case files whose elements this level leaves out of its LP (and only
  /// this level: the next one starts again from the full case).  Each
  /// entry matches the basename of a case file — a planning JSON or a
  /// `system_files` fragment (`laja_water_rights.json`) or a
  /// `user_constraint_file(s)` entry (`laja.pampl`) — exactly or as a glob
  /// (`*`, `?`, `[...]`).  An element defined by several files is left out
  /// only when every one of them is excluded.  A kept element that still
  /// references a left-out one is an error naming both.  Every entry must
  /// match a case file.  Exclusive with `only_files`; empty = no filter.
  std::vector<Name> exclude_files {};
  /// The opposite of `exclude_files`: this level keeps only the elements
  /// of the case files matching one of these entries (same matching;
  /// elements gtopt synthesises after loading are always kept).
  /// Exclusive with `exclude_files`; empty = no filter.
  std::vector<Name> only_files {};
  /// PAMPL run-time options of this level only, module -> param -> value
  /// (`ampl.<module>.<param>`, ampl_options.hpp): applied to the level's
  /// copy of the system after its file filter, on top of the global
  /// `options.ampl`; the next level starts again from the global values.
  /// A non-empty map forces a fresh LP build of the level.  A param the
  /// parser folded into a number (a penalty, a derived param) cannot be
  /// set here (error naming the use).
  OptAmplOptions ampl {};
  /// SDDP solver options for this level.
  std::optional<CascadeLevelMethod> sddp_options {};
  /// Transition from the previous level.
  std::optional<CascadeTransition> transition {};

  /// Merge another CascadeLevel on top of this one.  Used by
  /// `CascadeOptions::merge` for element-wise level-array merges (e.g.
  /// from --set array-index overlays like
  /// `cascade_options.level_array.0.sddp_options.max_iterations=20`).
  /// Only fields set in @p opts overwrite the corresponding fields here;
  /// unset optionals in @p opts leave the existing values intact.  Nested
  /// optional structs (`model_options`, `sddp_options`, `transition`) are
  /// themselves recursively merged when both sides have a value.
  void merge(CascadeLevel opts)
  {
    merge_opt(uid, opts.uid);
    merge_opt(name, std::move(opts.name));
    merge_opt(active, opts.active);

    if (opts.model_options.has_value()) {
      if (model_options.has_value()) {
        model_options->merge(*opts.model_options);
      } else {
        model_options = std::move(opts.model_options);
      }
    }

    merge_opt(model_options_inherit, std::move(opts.model_options_inherit));
    merge_opt(system_file, std::move(opts.system_file));
    merge_opt(aperture_system_file, std::move(opts.aperture_system_file));
    if (!opts.exclude_files.empty()) {
      exclude_files = std::move(opts.exclude_files);
    }
    if (!opts.only_files.empty()) {
      only_files = std::move(opts.only_files);
    }
    merge_ampl_options(ampl, std::move(opts.ampl));

    if (opts.sddp_options.has_value()) {
      if (sddp_options.has_value()) {
        sddp_options->merge(*opts.sddp_options);
      } else {
        sddp_options = std::move(opts.sddp_options);
      }
    }

    if (opts.transition.has_value()) {
      if (transition.has_value()) {
        transition->merge(*opts.transition);
      } else {
        transition = opts.transition;
      }
    }
  }
};

/**
 * @brief Cascade solver configuration: variable number of levels.
 *
 * Contains an `SddpOptions` sub-object (`sddp_options`) so that all SDDP
 * options (convergence_tol, cut_sharing_mode, elastic_mode, etc.) can be
 * set at the cascade level and serve as defaults for each level solver.
 *
 * `sddp_options.max_iterations` is used as the **global iteration budget**
 * across all levels (not per-level).  Per-level
 * `CascadeLevelMethod::max_iterations` controls iterations within each level.
 *
 * Each level can have different LP formulation options, solver
 * parameters, and transition rules.  When `level_array` is empty,
 * a single default level is created that passes through all options.
 */
struct CascadeOptions
{
  /// Global model options — serve as defaults for all levels.
  /// Per-level model_options override these when set.
  ModelOptions model_options {};
  /// Global SDDP options — serve as defaults for all levels.
  /// max_iterations here is the global iteration budget across all levels.
  SddpOptions sddp_options {};
  /// Array of cascade level configurations.
  Array<CascadeLevel> level_array {};
  /// When `true`, every active level except the last one also runs its
  /// SDDP simulation pass and writes a complete output set into its own
  /// subdirectory `<output_directory>/<level name>/`: per-element
  /// Parquet solution, `solution.csv`, the level's cuts
  /// (`cuts/`), a copy of `solver_status.json` and `level_summary.json`
  /// (bounds, gap, iterations, cuts, elapsed time, `system_file`).  The
  /// last active level keeps writing to `<output_directory>` itself.
  /// A cascade-wide `cascade_levels.csv` summary is written to
  /// `<output_directory>` regardless of this flag.  Default: `false`
  /// (intermediate levels skip the simulation pass — cheaper).
  OptBool write_level_outputs {};
  /// Default `model_options_inherit` for every level: `"cumulative"`
  /// (default, historical) or `"base"`.  In cumulative mode the cascade
  /// logs a warning naming every option a level inherits from an
  /// earlier level's override.
  OptName model_options_inherit {};
  /// Restart (`--recover` / `--hot-start`) on a checkpoint whose `done`
  /// level ran with other stopping options (`max_iterations`,
  /// `min_iterations`, `convergence_tol`, the `stationary_*` knobs,
  /// `simulation_mode`): `true` (default) re-enters the first such level
  /// with its own cuts (`max_iterations = 0`: simulation + output only;
  /// a raised cap: training continues); `false` skips it as before.
  /// Either way the changed options are logged.
  OptBool reenter_changed_levels {};
  /// When `true` (default), the base LP of the full `case.json` system is
  /// not built up front when the first cascade level never reuses it (it
  /// swaps in its own `system_file`, or it is inactive): each level then
  /// builds its own LP, the full system only at the first level that
  /// solves it.  `false` restores the eager base build (built, then
  /// discarded unsolved, with its build warnings).
  OptBool lazy_base_build {};

  void merge(
      CascadeOptions&&
          opts)  // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
  {
    model_options.merge(opts.model_options);
    sddp_options.merge(std::move(opts.sddp_options));
    merge_opt(write_level_outputs, opts.write_level_outputs);
    merge_opt(model_options_inherit, std::move(opts.model_options_inherit));
    merge_opt(reenter_changed_levels, opts.reenter_changed_levels);
    merge_opt(lazy_base_build, opts.lazy_base_build);

    // level_array merge rules:
    //  - overlay empty                 → keep base (no change)
    //  - base empty                    → adopt overlay (initial load)
    //  - sizes match, non-empty        → element-wise merge (enables
    //    `--set cascade_options.level_array.N.foo=bar` overlays, where
    //    the overlay array is constructed with (N - 1) empty placeholder
    //    objects and only index N filled — see
    //    build_set_option_json in gtopt_json_io_set.cpp)
    //  - sizes differ                  → replace wholesale (preserves
    //    existing "two JSON files with different level_array sizes
    //    → last-wins" semantics for full-file merges)
    if (opts.level_array.empty()) {
      return;
    }
    if (level_array.empty() || level_array.size() != opts.level_array.size()) {
      level_array = std::move(opts.level_array);
      return;
    }
    for (std::size_t i = 0; i < level_array.size(); ++i) {
      level_array[i].merge(std::move(opts.level_array[i]));
    }
  }
};

/// True when @p level serves the previous level's analytic line losses
/// (`transition.demand_loss_estimate = previous_level`).  An unknown name is
/// not one (the cascade and the validation reject it).
[[nodiscard]] inline bool wants_demand_loss_estimate(const CascadeLevel& level)
{
  if (!level.transition) {
    return false;
  }
  const auto& mode = level.transition->demand_loss_estimate;
  return (mode ? enum_from_name<DemandLossEstimateMode>(*mode)
               : DefaultRef<DemandLossEstimateMode> {"cascade",
                                                     "demand-loss-estimate"}
                     .value())
      == DemandLossEstimateMode::previous_level;
}

/// The first active level after position @p idx, nullopt when none.
[[nodiscard]] inline std::optional<std::size_t> next_active_cascade_level(
    std::span<const CascadeLevel> levels, std::size_t idx)
{
  for (std::size_t i = idx + 1; i < levels.size(); ++i) {
    if (levels[i].active.value_or(true)) {
      return i;
    }
  }
  return std::nullopt;
}

/// True when the next active level after @p idx needs the line losses of
/// level @p idx.
[[nodiscard]] inline bool successor_wants_demand_loss_estimate(
    std::span<const CascadeLevel> levels, std::size_t idx)
{
  const auto next = next_active_cascade_level(levels, idx);
  return next && wants_demand_loss_estimate(levels[*next]);
}

}  // namespace gtopt
