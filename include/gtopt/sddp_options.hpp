/**
 * @file      sddp_options.hpp
 * @brief     SDDP-specific solver configuration parameters
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cstddef>

#include <gtopt/planning_enums.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/**
 * @brief SDDP-specific solver configuration parameters
 *
 * Groups all SDDP-related options into a single sub-object for clearer
 * JSON organization.  Field names omit the `sddp_` prefix since they
 * already live inside the `sddp_options` namespace.
 *
 * All fields are optional — defaults are applied via `PlanningOptionsLP`.
 */
struct SddpOptions  // NOLINT(clang-analyzer-optin.performance.Padding)
{
  /** @brief Cut sharing mode: none (default), multicut, or markov
   * (opt-in, experimental — requires `markov_states` +
   * `markov_transition`).  The legacy expected/broadcast_mean,
   * accumulate, and max modes were REMOVED 2026-07-08 (invalid —
   * `docs/formulation/sddp-cut-validity.md` §7); their names now
   * hard-error at JSON parse time. */
  std::optional<CutSharingMode> cut_sharing_mode {};
  /** @brief Forward-pass sampling mode: persistent (default) or
   * resampled.
   *
   * `persistent` keeps each scene-driver on its own scenario path
   * (historical, byte-identical).  `resampled` re-draws a
   * probability-weighted scene realization at every phase boundary
   * (deterministic in (iteration, scene, phase)) and applies it via
   * the per-element `update_aperture` machinery (column-bound pins;
   * the AR equality-row RHS under `Flow.inflow_model`), so the
   * forward UB estimates the same stagewise-resampled process the
   * `cut_sharing_mode = multicut` LB certifies.  See
   * `ForwardSamplingMode` in `sddp_enums.hpp`. */
  std::optional<ForwardSamplingMode> forward_sampling_mode {};
  /** @brief Integer-cut mode for backward-pass cells whose LP carries
   * integer columns: none (default; an integer-bearing cell still gets
   * the strengthened cut, with one WARNING) or strengthened
   * (LP-relaxation cut + one-MIP Lagrangian intercept — Zou, Ahmed &
   * Sun 2019; see `IntegerCutsMode` in `sddp_enums.hpp` and
   * `docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md`).
   * Requires a MIP-capable solver backend (implied: LP-only backends
   * refuse integer columns at load).  Pure-LP cells are unaffected. */
  std::optional<IntegerCutsMode> integer_cuts_mode {};
  /** @brief Time limit [s] of the auxiliary Lagrangian MIP that tightens
   * each strengthened cut's intercept (`integer_cuts_mode =
   * strengthened`).  An administrative limit on one auxiliary sub-solve
   * per backward cell — NOT a limit on the forward or backward solves:
   * when it trips, the cell keeps the valid LP-relaxation cut (looser
   * intercept) and the iteration goes on.  Unset → 30 s, or the
   * backward `solver_options.time_limit` when that is set (historical
   * behaviour); `> 0` → that limit; `<= 0` → no limit. */
  OptReal strengthened_mip_time_limit {};
  /** @brief Scene → Markov-state assignment for
   * `cut_sharing_mode = markov`: one integer per scene (in scene
   * order), each in `[0, M)` where `M` is the transition matrix
   * dimension.  Static per scene (v1).  Validated at SDDP setup; see
   * `docs/formulation/sddp-markov.md` §1. */
  std::optional<Array<int>> markov_states {};
  /** @brief Row-major M×M row-stochastic Markov transition matrix for
   * `cut_sharing_mode = markov` (`M` inferred from the array length,
   * which must be a perfect square).  Rows must sum to ≈ 1
   * (tolerance 1e-6) with non-negative entries.  See
   * `docs/formulation/sddp-markov.md` §1. */
  std::optional<Array<double>> markov_transition {};
  /** @brief Directory for Benders cut files (default: `"cuts"`) */
  OptName cut_directory {};
  /** @brief Enable the SDDP monitoring API (writes JSON status file each
   * iteration; default: true) */
  OptBool api_enabled {};
  /** @brief Iterations to skip between update_lp dispatches.
   * 0 = update every iteration (default).  Applies to all volume-dependent
   * LP element updates (seepage, discharge limit, production factor). */
  OptInt update_lp_skip {};

  // ── Iteration control ──────────────────────────────────────────────────────
  /** @brief Maximum number of forward/backward iterations (default: 100) */
  OptInt max_iterations {};
  /** @brief Minimum iterations before declaring convergence (default: 2) */
  OptInt min_iterations {};
  /** @brief Relative gap tolerance for convergence (default: 1e-4) */
  OptReal convergence_tol {};

  // ── Advanced tuning ────────────────────────────────────────────────────────
  //
  // Naming conventions for fields below — kept stable on purpose:
  //
  //   * ``scale_*``       -> mirrors ``scale_objective`` / ``scale_theta``
  //                          in ``model_options`` and ``lp_matrix_options``
  //                          (any ``scale_X`` is "divisor that keeps the
  //                          LP coefficients of variable X near unity").
  //   * ``*_eps``         -> mirrors ``optimal_eps``, ``feasible_eps``,
  //                          ``barrier_eps``, ``stats_eps``, ``matrix_eps``
  //                          (numerical-tolerance parameters).
  //   * ``*_threshold``   -> trigger thresholds on derived metrics
  //                          (e.g. ``lp_coeff_ratio_threshold``,
  //                          ``prune_dual_threshold``).
  //
  // Renaming any of ``scale_alpha`` / ``multi_cut_threshold`` /
  // ``cut_coeff_eps`` would break: existing JSON inputs, golden test
  // fixtures, the formulation white paper, and external CI pipelines
  // that pin these keys.  The names are kept as the canonical
  // representation; the doxygen blocks below carry the
  // expert-facing explanation.
  /** @brief Penalty for elastic slack variables in feasibility.
   *  Default: `PlanningOptionsLP::default_sddp_elastic_penalty`
   *  (see `planning_options_lp.hpp`). */
  OptReal elastic_penalty {};
  /** @brief Scale divisor for future cost variable α (default: 0 = auto).
   *
   * The LP alpha variable is α_lp = α / scale_alpha, with an objective
   * coefficient of scale_alpha so that the physical contribution is
   * preserved.  When 0 (default), auto-computed as max(var_scale) across
   * all state variables — keeps α O(1) relative to the largest state
   * variable in LP units. */
  OptReal scale_alpha {};
  /** @brief Universal lower bound on the future-cost variable α [$].
   *
   * Unset (default): α is floored only by the cut-derived projection
   * (`apply_alpha_floor`), which can be very negative when cuts carry
   * steep state slopes over wide state ranges (e.g. capacity-expansion
   * `capainst` with large `capmax`).  Set to 0 when every stage cost is
   * non-negative — the cost-to-go can then never be negative, and the
   * floor stops early iterations from exploiting linear cut
   * extrapolation (over-building against a negative α).  Not valid with
   * negative-cost elements or `boundary_cuts_mean_shift`. */
  OptReal alpha_min {};
  /** @brief α floor after a cut: `auto` (default, `max(0, box min)` when
   * the future cost is provably ≥ 0) or `box_min` (cut box minimum
   * only, the behaviour before #947).  See `AlphaFloorMode`. */
  std::optional<AlphaFloorMode> alpha_floor_mode {};
  /** @brief Reported lower bound: `best` (default, running maximum of
   * the master values) or `last` (current master value).  The raw value
   * is kept as `lower_bound_raw`.  See `LowerBoundMode`. */
  std::optional<LowerBoundMode> lower_bound_mode {};

  // ── Cut file management ────────────────────────────────────────────────────
  /** @brief Cut persistence mode: none (default), keep, append, or replace.
   *  Controls whether to load cuts from a previous run and how to handle
   *  the combined output file on completion. */
  std::optional<HotStartMode> cut_recovery_mode {};
  /** @brief Recovery mode: none (0), cuts (1), or full (2).
   *  Controls what is recovered from a previous run:
   *  - none:  no recovery (cold start).
   *  - cuts:  recover only Benders cuts.
   *  - full:  recover cuts + state variable solutions (default). */
  std::optional<RecoveryMode> recovery_mode {};
  /** @brief Save cuts after each iteration (default: true).
   *  When false, cuts are only saved at the end of the solve or on stop. */
  OptBool save_per_iteration {};
  /** @brief File path for loading initial cuts (hot-start; empty = cold start)
   */
  OptName cuts_input_file {};
  /** @brief Path to a sentinel file; if it exists, the solver stops gracefully
   * after the current iteration (analogous to PLP's userstop) */
  OptName sentinel_file {};
  /** @brief A stop request (SIGTERM / SIGINT / SIGHUP, sentinel or API stop
   * file) during the α / state-link setup ends the run before any
   * iteration: the setup skips its remaining cells and no simulation pass
   * or solution output is run (false: the setup runs to completion first,
   * the previous behaviour).  Default: true. */
  OptBool setup_honours_stop {};
  /// Directory hot-start cuts enter the cut store (default true,
  ///): the combined / scene files rewritten under
  /// `cut_recovery_mode = replace` and the cascade transition keep them.
  /// `false`: the previous behaviour (LP rows only).  Not applied under
  /// `append` (the combined file already holds them).
  OptBool hot_start_cuts_persist {};
  /** @brief Elastic filter mode: chinneck (default, alias "iis"),
   *         single_cut (alias "cut"), multi_cut, state_repair
   *         (alias "plp"), or elastic_recursive.
   *         See ElasticFilterMode in sddp_enums.hpp for semantics.
   *         Serialization emits the canonical "state_repair"; the
   *         legacy "plp" spelling still parses.  The legacy
   *         "backpropagate" mode is no longer supported; it falls
   *         through to the default. */
  std::optional<ElasticFilterMode> elastic_mode {};
  /** @brief PLP FactEPS tolerance for `elastic_mode = state_repair`
   *         (alias plp) and `elastic_recursive` (default:
   *         `PlanningOptionsLP::default_sddp_fact_eps` = 1e-8).
   *         Single knob behind the ray-zero / dx-activation /
   *         emission-skip / RHS-margin tolerances of the PLP-exact
   *         builder, and the σ/ω zero-guard + RHS margin of the
   *         elastic_recursive builder.  Ignored by every other mode. */
  OptReal fact_eps {};
  /** @brief PLP FactMXC cycle cap for `elastic_mode = state_repair`
   *         (alias plp) and `elastic_recursive` (default:
   *         `PlanningOptionsLP::default_sddp_fact_max_cycles` = 500).
   *         Maximum solve cycles per (scene, phase) LP within one
   *         forward pass; exceeding it declares the scene infeasible
   *         for the iteration.  Ignored by every other elastic mode.
   *         Also, under `aperture_infeasibility =
   *         feasibility_cut_reforward` (any elastic mode), the cap of
   *         aperture solve cycles per (scene, phase) and iteration that
   *         may emit feasibility cuts (PLP fasedual's FactMXC); later
   *         cycles drop and renormalise. */
  OptInt fact_max_cycles {};
  /** @brief Write the PLP-style feasibility-cut debug log
   *         `gtopt_fcut.log` to the resolved `log_directory`
   *         (default: false).  The gtopt analogue of PLP's
   *         `plpfact.log` (FactDBL ≥ 1): one record per forward-pass
   *         infeasibility event with the emitted cut coefficients,
   *         RHS, and install / HOLGURAS / FAIL outcome, plus rollback
   *         events — for cross-tool cut comparison and debugging.
   *         Works with every `elastic_mode`.  CLI shorthand:
   *         `--fcut-log`.  See `FcutLogWriter` in `fcut_log.hpp`. */
  OptBool fcut_log {};
  /** @brief Which failed backward apertures get their LP saved to
   *         `<log_directory>/aperture_failures/` (`none`, `no_cut`
   *         (default), `all`, `timed_out` = only the apertures that hit
   *         `aperture_timeout`).  See `ApertureFailureDump`.  CLI:
   *         `--aperture-failure-dump`. */
  std::optional<ApertureFailureDump> aperture_failure_dump {};
  /** @brief Cap of aperture-failure dumps per run (default 20; also the
   *         cap of infeasibility-loop dumps, counted separately).
   *         CLI: `--aperture-failure-dump-max`. */
  OptInt aperture_failure_dump_max {};
  /** @brief Retry of an `abandoned` / `non_optimal` aperture solve
   *         (`none` = legacy cold barrier retry, `numerics` (default) =
   *         numerics-emphasis rescue).  See `ApertureRescueMode`.  CLI:
   *         `--aperture-rescue`. */
  std::optional<ApertureRescueMode> aperture_rescue {};
  /** @brief Handling of an aperture solve that hit `aperture_timeout`:
   *         `elastic` (default) = solve its real-cost elastic clone cold
   *         with barrier + crossover in a fresh `aperture_timeout` window
   *         (zero slack → value cut, positive slack → feasibility-cut
   *         path, failure → dropped as `timed_out_after_elastic`);
   *         `none` = drop it (legacy).  See `ApertureTimeoutRetry`.  CLI:
   *         `--aperture-timeout-retry`. */
  std::optional<ApertureTimeoutRetry> aperture_timeout_retry {};
  /** @brief Infeasibility-loop dump threshold T: when a (scene, phase)
   *         reaches T forward elastic events, or a (scene, phase,
   *         aperture) T proven-infeasible aperture solves, its LP, trial
   *         state and the feasibility cuts installed on the source phase
   *         (with their violation by the trial state) are dumped to
   *         `<log_directory>/infeasibility_loops/`, again at 2T, 3T, ...
   *         Unset or -1 = auto: T = ceil(infeasibility_dump_factor · M),
   *         M = the state variables coupling into the phase (at least 1);
   *         N > 0 = explicit T; 0 = off.  CLI:
   *         `--infeasibility-dump-after auto|N`. */
  OptInt infeasibility_dump_after {};
  /** @brief k of the auto threshold T = ceil(k · M) (default 1.0: a
   *         cut loop cannot need more feasibility cuts than the state
   *         dimension M to remove a trial state). */
  OptReal infeasibility_dump_factor {};
  /** @brief Infeasibility-loop dumps kept per key: the first plus the
   *         latest K-1 (default 3; older ones are deleted). */
  OptInt infeasibility_dump_keep {};
  /** @brief Byte cap of all infeasibility-loop dumps of a run, in MiB
   *         (default 2048 = 2 GiB).  Past it (or past
   *         `aperture_failure_dump_max` loop dumps) one WARNING; the
   *         loops are still counted and logged, nothing is written. */
  OptInt infeasibility_dump_max_mb {};
  /** @brief Add the backend's conflict refiner (CPLEX
   *         `CPXrefineconflict`) output to an infeasibility-loop dump
   *         (default true; backends without one skip it). */
  OptBool infeasibility_dump_iis {};
  /** @brief Optimality cut of a cell whose infeasible apertures produced
   *         feasibility cuts: `lower_bound` (default; with
   *         `aperture_drop_weighting = lower_bound`, the
   *         probability-preserving cut next to the feasibility cuts) or
   *         `skip` (feasibility cuts only, L-shaped).  See
   *         `ApertureFcutCellCut`. */
  std::optional<ApertureFcutCellCut> aperture_fcut_cell_cut {};
  /** @brief Value of an aperture that stays failed (no optimality cut):
   *         `wettest` (default, alias `cheapest`: the cut of the wettest
   *         feasible aperture of the cell at the failed aperture's own
   *         probability, next to its feasibility cut; else `stale`;
   *         else `drop_weighting`), `drop_weighting` (dropped, cell cut
   *         per `aperture_drop_weighting`), `elastic` (every failure without a
   *         feasibility cut: elastic solve with the original objective
   *         kept → value cut; else `stale`; else `drop_weighting`) or
   *         `stale` (last per-aperture cut of the triple; else
   *         `drop_weighting`).  A valued aperture keeps its
   *         probability mass and is NOT counted as dropped
   *         (`aperture_drop_tolerance`, weight lost).  See
   *         `ApertureFailureValue`. */
  std::optional<ApertureFailureValue> aperture_failure_value {};
  /** @brief Use `alpha_min` as the per-aperture floor L of the
   *         probability-preserving cut (`aperture_drop_weighting =
   *         lower_bound`, `aperture_fcut_cell_cut = lower_bound`).
   *         Default false: L comes only from the `alpha_floor_mode =
   *         auto` non-negativity proof.  Opt-in because `alpha_min`
   *         bounds the expected cost-to-go, not each aperture's: set it
   *         only when `alpha_min` <= Q_k(x) for EVERY aperture k and
   *         state x (in the alpha column's units). */
  OptBool aperture_drop_floor_alpha_min {};
  /** @brief Margin step of a repeated aperture feasibility cut (PLP
   *         FactEPS style; default 0 = off, today's cut).
   *
   * With `aperture_infeasibility = feasibility_cut` /
   * `feasibility_cut_reforward`, every proven-infeasible solve of a
   * (scene, phase, aperture) increments its repetition counter k
   * (starting at 0, kept for the whole solve).  With eps > 0 the cut
   * built for the k-th repetition, `Σ πᵢ xᵢ ≥ r` (r = Σ πᵢ·repairedᵢ),
   * gets
   *
   *     r ← r + k·eps·max(1, |r|)
   *
   * (r already holds the elastic repair Δ = Σ πᵢ (repairedᵢ − x̂ᵢ) of
   * the trial state x̂, so it is not charged twice).  The margin moves
   * the cut
   * OUTWARD, as PLP's `rhs = rhs + FactEPS·|rhs|` (plp-agrespd.f:722,
   * :791): the next trial state lands strictly inside the aperture's
   * feasible region, which makes its LP numerically more feasible.  A
   * cut whose separation Δ is ~0 (`degenerate`, otherwise dropped) is
   * kept once the margin separates it.  A margin > 0 is a heuristic,
   * not a certified cut: it can remove states feasible by less than
   * k·eps·max(1, |r|).  Capped by `aperture_fcut_max_repeats`. */
  OptReal aperture_fcut_eps {};
  /** @brief Feasibility cuts per (scene, phase, aperture) under
   *         `aperture_fcut_eps > 0`.  Once the repetition counter k
   *         reaches the cap the aperture is no longer cut: it is
   *         dropped as today (expected cut per
   *         `aperture_drop_weighting`, failure kind
   *         `infeasible_no_fcut`, reason "repetition cap").
   *         `-1` / unset = auto = number of state variables coupling
   *         into the phase × 2; `0` = never cut.  Ignored when
   *         `aperture_fcut_eps` is 0.  Past the cap
   *         `aperture_failure_value = elastic` values the aperture by
   *         its elastic solve instead of dropping it. */
  OptInt aperture_fcut_max_repeats {};
  /** @brief When a new aperture feasibility cut counts as a REPEAT of
   *         the previous cut of the same (scene, phase, aperture): the
   *         normalised distance `aperture_fcut_distance` (each cut
   *         divided by its largest |coefficient|; max of the
   *         coefficient differences and the relative rhs difference)
   *         is <= this tolerance.  Only a repeat gets the
   *         `aperture_fcut_eps` margin, with k = consecutive repeats
   *         (1 for the first repeat); a changed cut is a new cut:
   *         margin 0 and k restarts.  The repetition cap and the dump
   *         threshold count every proven infeasibility, changed cut or
   *         not.  Default 1e-4 (one constant, the `aperture-fcut-repeat-tol`
   *         line of the defaults file; to be tuned on real dumps): well
   *         above the solvers' 1e-6 feasibility tolerance, so cuts read
   *         off the same elastic vertex count as one cut even when the
   *         repaired point moves slightly; a vertex change (a different
   *         dual ray, O(1e-3) or more in the normalised coefficients)
   *         stays a new cut.  1e-6 left every cut "new" on the
   *         4-aperture test fixture.  Ignored when
   *         `aperture_fcut_eps` is 0. */
  OptReal aperture_fcut_repeat_tol {};
  /** @brief Proven infeasibilities of a (scene, phase, aperture) from
   *         which its LP and trial state (plus the repeat count) are
   *         saved to `log_directory/aperture_failures`, every
   *         occurrence up to the `aperture_fcut_max_repeats` cap (past
   *         it nothing is added for the aperture: no cut, no margin, no
   *         dump).  `-1` / unset = auto = floor(state variables / 2) + 1;
   *         `0` = off.  Independent of `aperture_failure_dump` (same
   *         `aperture_failure_dump_max` caps).  Ignored when
   *         `aperture_fcut_eps` is 0. */
  OptInt aperture_fcut_dump_after {};
  /** @brief Largest fraction of an iteration's backward aperture
   *         solves that may be infeasible — dropped (any failure) or
   *         replaced by a feasibility cut — and still let a convergence
   *         stop (gap, stationary, statistical) through.  Default 0 =
   *         the strict rule (any infeasible aperture blocks the stop).
   *         The stationary stop counts only the dropped apertures
   *         unless `stationary_stop_with_fcuts` is false.
   *         Example: 0.001 accepts up to 0.1 %.  An accepted stop logs
   *         the count and the fraction.  The per-scene async gate
   *         applies it to the scene's own aperture solves. */
  OptReal aperture_drop_tolerance {};
  /** @brief Forward-pass infeasibility count threshold for switching
   *         from single_cut to multi_cut.  Default:
   *         `PlanningOptionsLP::default_sddp_multi_cut_threshold`
   *         (see `planning_options_lp.hpp`).  `0 = always multi_cut`;
   *         `< 0 = disabled`.
   *
   *         The counter is **persistent**: it accumulates across
   *         iterations and is not reset when a (scene, phase) solves
   *         feasibly.  Switch fires when `infeas_count >= threshold`. */
  OptInt multi_cut_threshold {};
  /** @brief Aperture UIDs for the backward pass.
   *
   * - absent (nullopt) – use per-phase `Phase::apertures` (default)
   * - empty array `[]` – no apertures (pure Benders)
   * - non-empty `[1,2,3]` – use exactly these aperture UIDs,
   *   overriding per-phase apertures
   */
  std::optional<Array<Uid>> apertures {};

  /** @brief Per-phase aperture count: keeps N entries of each phase's
   *  wettest → driest aperture order (`aperture_selection_mode` says
   *  which N).
   *
   * - absent (nullopt) – no truncation; use the full per-phase list
   * - `0`              – no apertures (pure Benders, same as `apertures=[]`)
   * - `N > 0`          – keep N entries per phase (default rule
   *                      `strata`: nested quantile points, weighted)
   *
   * The order is the phase's wetness order (`aperture_order`): gtopt's
   * own per-phase ranking by inflow energy (`"auto"`, the default for
   * every case) — an index over the list, the list itself is never
   * changed — or the list as written when set to `"given"` by hand.
   *
   * **Interaction with `apertures`**: the two compose.  `apertures` is
   * the global UID whitelist for `aperture_array` lookup; truncation
   * by `num_apertures` happens on `Phase::apertures` first, then each
   * surviving UID is resolved against the (possibly whitelisted)
   * aperture pool by `build_effective_apertures`.  A UID truncated
   * away by `num_apertures` is dropped before the whitelist check;
   * a UID present after truncation but absent from the whitelist is
   * dropped at lookup time.
   *
   * **Cascade levels**: each `CascadeLevelMethod` can override
   * `num_apertures` via the existing `merge_opt` path — e.g. L0
   * (uninodal) sets `num_apertures = 5`, L1 (transport) sets
   * `num_apertures = 9`, L2 (full) leaves it absent (= all apertures
   * per phase).  No `apertures` whitelist is needed at any level.
   */
  OptInt num_apertures {};

  /** @brief Selection rule used by `num_apertures` to pick a subset
   *  from each phase's `Phase::apertures` list.
   *
   * - `"strata"` (default since 1.5.0): N ranges around the quantile
   *   points of the wetness order at cumulative water Σ p E = j / (N − 1)
   *   of the list's water (two quantiles in one wet aperture count
   *   once), each weighted by its own probability (never moved or
   *   rescaled) and represented by its median aperture, moved wetter
   *   inside its range only when the subset would be drier than the
   *   whole list, at the least excess: never drier, as close as
   *   possible.  The wettest / driest are not forced in and the subsets
   *   are not nested in general.  Without per-phase
   * energies (`aperture_order = "given"`, unrankable phase) it selects like
   * `stride`.
   * - `"strata_probability"`: as `"strata"`, the quantile points at
   *   cumulative probability j / (N − 1).
   * - `"head"` / `"first"`: take the first N entries = the N
   *   **wettest** apertures per phase.  Concentrates on the wet tail.
   * - `"stride"` / `"spread"` / `"interleave"`: N entries spread over
   *   the M ordered apertures at positions `round(i × (M − 1) / (N − 1))`,
   *   `i = 0..N-1` — the first pick is the wettest, the last the driest;
   *   N = 1 keeps the middle entry (`M / 2`).  Samples the full wetness
   *   spectrum (rounded since 1.5.0; truncated before).
   * - `"tail"` / `"last"`: take the last N entries = the N **driest**
   *   apertures per phase (mirror of `head`).  Useful for value-function
   *   exploration of dry-tail scenarios.
   *
   * Has no effect when `num_apertures` is absent or `≥ len(Phase::apertures)`.
   * Each cascade level can override via its own `sddp_options`.
   */
  OptName aperture_selection_mode {};

  /** @brief Quantile aperture selection: the exceedance probability in
   *  [0, 1] of the per-phase hydrology `num_apertures` keeps.
   *
   * When set (and `num_apertures` is set), `num_apertures = N` keeps the
   * N entries of the wettest → driest `Phase::apertures` list nearest
   * this exceedance probability, weighted by `Phase::aperture_probabilities`
   * when given (equal weights otherwise); `aperture_selection_mode` is
   * then ignored.  `0.10` with `num_apertures = 1` is the P10 (wet, not
   * extreme) hydrology; `0` is the wettest entry (= `head`), `1` the
   * driest.  Unset (default): `aperture_selection_mode` decides.  Each
   * cascade level can override it via its own `sddp_options`.
   */
  OptReal aperture_quantile {};

  /** @brief Wetness-order safeguard for `num_apertures` sub-selection.
   *
   * `head` / `tail` / `stride` assume `Phase.apertures` is ordered
   * wettest → driest; an arbitrary-order list makes `head` silently train
   * on the driest hydrology (see `ApertureOrderCheck`).  At validation
   * time, when sub-selection is active, the check compares the selected
   * extreme against the per-phase inflow energy of every listed aperture
   * and warns when they disagree.
   *
   * - `"warn"` (default): one warning per offending phase.
   * - `"off"`: no check.
   *
   * The check never changes what `head`/`tail`/`stride` select — it only
   * advertises the order assumption is broken.  With `aperture_order =
   * "auto"` (default) gtopt follows its own inflow-energy ranking for
   * every phase list it can rank, so only the order of `"given"` cases
   * (and the "could not verify" reasons) is reported.
   */
  OptName aperture_order_check {};

  /** @brief Whose wetness order `num_apertures`, `aperture_solve_order`
   *  and `aperture_failure_value = wettest` follow.
   *
   * - `"auto"` (default): gtopt ranks each phase's `Phase.apertures`
   *   wettest → driest by its per-phase inflow energy (the measure of
   *   `aperture_order_check`; stable, equal energies by ascending
   *   aperture uid) and keeps that ranking as a per-phase index — the
   *   list and the aperture data are never moved.  A phase that cannot
   *   be ranked (no scenario-varying inflow, unreadable data, no
   *   wetness spread) or has no list of its own keeps its order.
   * - `"given"`: the list as written is the wetness order (identity
   *   index).  Set by hand to keep a list's order (e.g. a converter's
   *   own ranking); no converter writes it, `"auto"` is the default for
   *   every case.
   *
   * See `ApertureOrder`.
   */
  OptName aperture_order {};

  /** @brief Order in which the backward pass solves the apertures of a
   *  (scene, phase), applied after `num_apertures` selected them.
   *
   * - `"given"`: the phase's wetness order, wettest → driest (the
   *   `aperture_order` index over `Phase::apertures`; the list as
   *   written under `aperture_order = "given"`).
   * - `"reverse"` (default): that order backwards (driest → wettest).
   * - `"uid"`: ascending aperture uid (PLP's order).
   *
   * `given` and `reverse` are monotone sweeps of the wetness order: each
   * aperture after a chunk's first re-solves with dual simplex from the
   * previous one's basis (only the inflow bounds change), so neighbours
   * in wetness should need fewer pivots than a shuffled order.  Parallel
   * chunks (`aperture_chunk_mode`) are contiguous slices of this list.
   * Only the warm-chain pivot path changes: the aperture set, the
   * probabilities and so the expected cut are the same up to the choice
   * among degenerate optima.  A cascade applies the value to every level
   * (no per-level override).  See `ApertureSolveOrder`.
   */
  OptName aperture_solve_order {};

  /** @brief How the backward pass treats stages flagged
   *  `Stage.dependent_hydrology` (PLP `FDesh = T`).
   *
   * - `"apertures"` (default): in such a stage an aperture re-draws only
   *   the flows marked `Flow.independent_hydrology`; every other Flow
   *   keeps the scene's forward inflow (PLP's snowmelt-stage apertures).
   * - `"persistent"`: `apertures`, plus PLP's pricing of a dependent
   *   phase: with `cut_sharing_mode = multicut` its LP prices only the
   *   scene's own future-cost column, so the hydrological year persists
   *   across the boundary that leaves the phase.
   * - `"off"`: the flag is ignored, every Flow follows the aperture in
   *   every stage (the behaviour before the option).
   *
   * No effect on a case without flagged stages.  See
   * `DependentHydrologyMode`.
   */
  OptName dependent_hydrology_mode {};

  /** @brief Directory for aperture-specific scenario data.
   *
   * When present, scenarios referenced by `Aperture::source_scenario` are
   * first looked up in this directory.  If not found there, they fall back
   * to the regular `input_directory`.  This allows backward-pass apertures
   * to use different affluent data than the forward-pass scenarios.
   */
  OptName aperture_directory {};

  /** @brief Global default **aperture system** for the SDDP backward pass.
   *
   * Path to a Planning JSON whose `.system` (and its
   * `.options.model_options`) replaces the regular forward system when
   * solving apertures in the backward pass.  This is the global tier of
   * the resolution chain: `Phase::aperture_system_file` →
   * `CascadeLevel::aperture_system_file` → this field → regular system.
   *
   * The parent `simulation` is reused unchanged; the reduced system must
   * keep the same reservoir/storage/α inter-phase state elements (matched
   * by `uid`).  Lets the backward pass solve a cheaper, simplified model
   * (aggregated thermals, single-bus, no Kirchhoff) while the forward pass
   * keeps full detail — the per-aperture cuts are averaged anyway, so the
   * forward detail is largely lost after averaging.
   */
  OptName aperture_system_file {};

  /** @brief Timeout in seconds for individual aperture LP solves in the
   *  SDDP backward pass.
   *
   * When an aperture LP exceeds this time, it is treated as infeasible
   * (skipped), a WARNING is logged, and the solver continues with the
   * remaining apertures.  Default 30 seconds.  0 = no timeout.
   */
  OptReal aperture_timeout {};

  /** @brief Adaptive time-out of the warm aperture solves: k x the cold
   *         barrier + crossover time of the (scene, phase) aperture LP.
   *
   * A warm aperture solve (dual simplex off the resident / seed basis) is
   * normally much faster than a cold barrier + crossover, but now and then
   * it stalls (CEN: dual 22.4 s / 39 708 it vs barrier + crossover 3.2 s on
   * the same LP).  With k > 0 each (scene, phase) cell keeps a reference
   * T_ref = wall seconds of a cold barrier + crossover solve of its
   * aperture LP, and a warm aperture solve gets the time limit
   * `min(aperture_timeout, max(2 s, k * T_ref))` (no `aperture_timeout`
   * cap when that is 0).  A warm solve stopped by that limit is a time-out
   * and takes the time-out rescue (`aperture_timeout_retry = elastic`:
   * the elastic retry, barrier + crossover, in a fresh `aperture_timeout`
   * window; `none`: one cold barrier + crossover re-solve in what is left
   * of `aperture_timeout`).  T_ref is measured on the first chain start of
   * the cell that has none (forced cold barrier + crossover instead of the
   * seed) and refreshed (mean of the old value and the new time) by every
   * optimal cold barrier + crossover aperture solve of the cell: cold
   * anchors, barrier rescues and the elastic retry.  Until a cell has one,
   * its warm solves keep `aperture_timeout`.  Candidates: k = 0.5 or 1.
   *
   * Default: `nullopt` -> 0 (off: the fixed `aperture_timeout` only).
   */
  OptReal aperture_timeout_barrier_factor {};

  /** @brief Time-outs of a cell after which its apertures go straight to
   *  barrier + crossover.
   *
   * With N > 0 each (scene, phase) cell counts its warm (dual simplex)
   * aperture solves stopped by their time limit (the fixed
   * `aperture_timeout` or the adaptive one).  From the N-th on, within
   * the same backward pass, every aperture of the cell is solved cold with
   * barrier + crossover for the rest of the run (of the cascade level):
   * a stalling cell stalls again in the next iteration (CEN 12-block
   * months: 88 % of the cells with 3 time-outs), so each stalled dual
   * solve only delays the barrier that ends up solving the LP.
   *
   * Default: `nullopt` -> 0 (off: every warm solve tries the dual
   * simplex first).
   */
  OptInt aperture_barrier_after_timeouts {};

  /** @brief Shortest adaptive warm aperture time-out [s]
   *  (`aperture_timeout_barrier_factor`).
   *
   * The limit is max(floor, k * T_ref).  Where the barrier takes about 1 s
   * the default floor decides alone, and a stalled dual solve wastes twice
   * the barrier's time.  On the CEN 12-block months a warm dual solve that
   * does not stall takes 0.3 s (0.7 s in the hard months), so 1.2 s cuts few
   * healthy solves.  Below about 1 s scheduling noise stops them.
   *
   * Default: `nullopt` -> 2 s (two retry slices of the resolve fallback).
   */
  OptReal aperture_timeout_floor {};

  /** @brief Give the dual simplex a new chance in every backward pass
   *  (`aperture_barrier_after_timeouts`).
   *
   * A cell that went to barrier tries ONE warm dual solve at the start of
   * each backward pass: an optimal one clears its time-out count and the
   * cell is back on the simplex; a time-out keeps it on barrier for that
   * pass.  Without it a cell never returns, although 12 % of the cells with
   * 3 time-outs have none in the next iteration (CEN 12-block months).
   *
   * Default: `nullopt` -> true.
   */
  OptBool aperture_barrier_reset {};

  /** @brief Save LP files for infeasible apertures to the log directory.
   *
   * When true, each infeasible aperture clone is written as
   * ``error_aperture_sc_<scene>_ph_<phase>_ap_<uid>.lp`` in the log
   * directory.  Useful for debugging but expensive in large cases.
   * Default: false (disabled).
   */
  OptBool save_aperture_lp {};

  /** @brief Comma-separated list of SDDP passes whose LP-debug dump
   *  is active.  Honoured only when `PlanningOptions::lp_debug=true`
   *  (the umbrella toggle).  Empty / unset defaults to
   *  `"forward,aperture"` (legacy behaviour); set to
   *  `"forward,backward,aperture"` (or simply `"all"`) to add the
   *  backward-pass tgt LP dump used during the off↔compress
   *  symmetry investigation.
   *
   *  Each pass writes via the shared `LpDebugWriter` to
   *  `log_directory` and respects the
   *  `lp_debug_scene_min/max` + `lp_debug_phase_min/max` filter
   *  window.  Filenames follow `sddp_file::debug_lp_fmt` (forward),
   *  `debug_backward_lp_fmt` (backward), and `debug_aperture_lp_fmt`
   *  (aperture).
   *
   *  Recognised tokens (case-insensitive, comma-separated):
   *  `forward`, `backward`, `aperture`, `all`.  Unknown tokens emit
   *  a one-time warning and are skipped.
   *
   *  Replaces the old `--lp-dump-backward <dir>` CLI flag and
   *  `GTOPT_DUMP_BACKWARD_LP=<dir>` env var (both still honoured as
   *  translation shims that set `lp_debug=true`,
   *  `lp_debug_passes=backward`, and `log_directory=<dir>`).
   */
  OptName lp_debug_passes {};

  /** @brief Use the manual (load_flat) clone route for aperture clones
   *  instead of the backend's native `clone()` (`CPXcloneprob`).
   *
   * When true, `solve_apertures_for_phase` builds each aperture clone
   * by replaying the source phase LP's stored `FlatLinearProblem`
   * snapshot through `load_flat()` on a fresh `LinearInterface`.  The
   * manual route uses only env-local solver calls and does NOT
   * acquire `s_global_clone_mutex`, so 80 aperture clones can be
   * built simultaneously instead of one-at-a-time under the lock.
   *
   * When false (default), the legacy native route is used —
   * `phase_li.clone(CloneKind::shallow)` calls the backend's
   * `clone()` (e.g. `CPXcloneprob`) under `s_global_clone_mutex`.
   * That path is structurally serialised because the previous
   * unguarded design crashed three CPLEX threads at the same
   * instruction pointer (commit `1d7a05c1`).
   *
   * Pre-condition for `true`: the source phase LP must hold an
   * uncompressed `FlatLinearProblem` snapshot — i.e.
   * `low_memory_mode = compress` (or `snapshot`).  The aperture
   * pass already decompresses the source via
   * `DecompressionGuard` (sddp_aperture_pass.cpp:390, 579), so
   * this is satisfied for typical SDDP runs.  When the
   * pre-condition is not met, the call site falls back to the
   * native route with a one-time WARN log.
   *
   * Default: true (`PlanningOptionsLP::sddp_aperture_use_manual_clone`).
   */
  OptBool aperture_use_manual_clone {};

  /** Under low_memory_mode = off, release each solver backend after its solve
   * and rebuild it from an uncompressed flat-LP snapshot on the next visit,
   * warm-starting from the saved basis (false: keep every LP live for the whole
   * run, the previous default). Under compress backends are always released.
   * Default: true. */
  OptBool release_backends {};

  /** Free the CPLEX / Gurobi / MindOpt copy-out getter scratch after each solve
   * under low_memory = off (false: keep it, the previous behaviour). Default:
   * true. */
  OptBool free_solver_scratch {};

  /** Release each low-memory backend right after alpha registration (false:
   * keep it live until the post-initialisation sweep, the previous behaviour).
   * Default: true. */
  OptBool release_after_alpha {};

  /** Under low_memory = compress, share each cell's scale metadata (column /
   * row scale vectors, objective scale types) with the bit-identical copies
   * of the other scenes of its phase instead of one private copy per cell
   * (false: one copy per cell, the previous behaviour).  Same values either
   * way.  Default: true. */
  OptBool share_cell_scales {};

  /** @brief DEPRECATED, ignored.  Was "drop feasibility cuts from aperture
   *  clone replay"; no solver code has read it since it was re-added to the
   *  JSON contract (2026-05-12), and the backward pass never adds
   *  feasibility cuts.  Still parsed so existing case JSONs load;
   *  `validate_planning` warns when it is set. */
  OptBool aperture_drop_fcuts {};

  /** @brief How backward-pass apertures are grouped into work-pool tasks
   *         (`per_scene` / `per_aperture` / `chunked`).
   *
   * Each task clones the phase LP **once** and solves its apertures in
   * series on that clone; under `aperture_solve_mode = warm` (the
   * effective default) every aperture after the first re-optimizes the
   * resident basis (a few dual-simplex pivots) instead of a cold solve.
   *
   * - `per_scene` (**default**): one task per (scene, phase) holding all
   *   of its apertures — maximum warm-start reuse, one clone per cell,
   *   backward parallelism capped at the number of scenes.  On the CEN
   *   y24 case (16 scenes × 16 apertures, CPLEX) the backward pass runs
   *   7.7× faster than `per_aperture` (2.5 vs 19.3 min/iteration) with
   *   identical bounds and peak memory.
   * - `per_aperture`: one task per aperture on a fresh clone, cold solve
   *   (the pre-2026-11 effective default).
   * - `chunked`: `aperture_chunk_size = K` apertures per task; K unset →
   *   `compute_auto_aperture_chunk_size` formula.
   *
   * Pairs with the per-phase aperture wetness sort applied by `plp2gtopt`
   * (consecutive apertures have similar bounds → cheap warm re-solves).
   *
   * Default: `nullopt` → `per_scene` (unless the legacy integer
   * `aperture_chunk_size` selects another mode, see below).  Resolved at
   * SDDPMethod setup by `resolve_aperture_chunk()` (`sddp_aperture.hpp`).
   */
  std::optional<ApertureChunkMode> aperture_chunk_mode {};

  /** @brief Apertures per task for `aperture_chunk_mode = chunked` (K).
   *
   * Only meaningful with `aperture_chunk_mode = chunked`; with
   * `per_scene` / `per_aperture` a contradicting value is ignored with a
   * warning.
   *
   * **Deprecated as a mode selector.**  When `aperture_chunk_mode` is
   * unset the legacy integer encoding still selects the mode (with a
   * deprecation warning):
   *
   *   * absent / `0` ("auto") → `per_scene` (the default; silent).
   *   * `-1` → `per_scene`.
   *   * `1`  → `per_aperture`.
   *   * `K > 1` → `chunked` with K.
   *
   * Default: `nullopt`.
   */
  OptInt aperture_chunk_size {};

  /** @brief How each backward-pass aperture is solved and how its cut's
   *         coefficients are recovered (`cold` / `warm` / `reduced_cost` /
   *         `dual_shared` / `screened`).
   *
   * See `ApertureSolveMode` for the full per-mode rationale.  Summary:
   *
   * - `cold`: independent cold barrier + crossover per aperture; cut
   *   coefficients are the exact vertex reduced costs.  Byte-for-byte the
   *   legacy behaviour.
   * - `warm` (**effective default** — an unset option resolves to `warm`
   *   in `PlanningOptionsLP::sddp_aperture_solve_mode()`, and plp2gtopt
   *   emits it explicitly): engages whenever a task holds more than one
   *   aperture (`aperture_chunk_mode = per_scene`, the default, or
   *   `chunked` with K > 1); the first aperture in a chunk seeds a basis
   * (barrier + crossover) and every subsequent aperture re-optimizes it with a
   * warm simplex solve (via `SolverOptions::advanced_basis` → CPLEX `ADVIND=1`)
   *   instead of a fresh cold barrier.  Aperture deltas (column bounds;
   *   equality-row RHS under AR inflows / profile elements) preserve
   *   dual feasibility, so the basis stays valid across apertures.
   * - `reduced_cost`: cold barrier WITHOUT crossover per aperture; the
   *   cut coefficients come straight from the interior-point reduced
   *   costs, filtered by `cut_coeff_eps`.  Skips crossover on big LPs
   *   (~35% faster per aperture than `cold`).
   * - `dual_shared` (opt-in): solve only the highest-weight
   *   representative aperture; synthesize every other aperture's cut from
   *   the representative's vertex duals via the Infanger–Morton
   *   bound-delta correction (Lemma AP2,
   *   `docs/formulation/sddp-cut-validity.md` §6).  Skips all
   *   non-representative re-solves — the remaining lever on backends
   *   without any warm-start path (e.g. cuOpt/PDLP; ledger F10).
   * - `screened` (opt-in): `dual_shared`, then the `aperture_screen_count`
   *   synthesized cuts with the largest |intercept correction| are
   *   re-solved exactly on the resident basis.
   *
   * Absent / `nullopt` resolves to `warm`.
   */
  std::optional<ApertureSolveMode> aperture_solve_mode {};

  /** @brief Number of dual-shared aperture cuts re-solved exactly under
   *         `aperture_solve_mode = screened`.
   *
   * After the representative solve and the dual-shared synthesis pass,
   * the `screened` mode picks the N synthesized cuts with the largest
   * absolute intercept correction |Σ max(d,0)Δl + Σ min(d,0)Δu| — the
   * apertures whose shared support is loosest — and re-solves them
   * exactly (warm dual simplex on the resident basis), replacing their
   * synthesized cuts with exact ones.  Ignored by every other mode.
   *
   * Default: `nullopt` → `default_sddp_aperture_screen_count`
   * (2, `sddp_enums.hpp`).
   */
  OptInt aperture_screen_count {};

  /** @brief Seed each iteration's first backward aperture from the previous
   *         iteration's first-aperture simplex basis (dual warm start).
   *
   * Orthogonal to `aperture_solve_mode`; acts for every basis-capable
   * (vertex) mode — all modes except `reduced_cost`, which has no basis
   * to capture.  One basis per `(scene, phase)` cell is kept
   * across iterations (PhaseStateInfo) — `O(cells)` memory, not
   * `O(cells × apertures)`.  Same realization each iteration (the first
   * aperture), so the only delta is the incoming state (a bound pin)
   * plus appended cut rows; the captured basis is an exact dual-simplex
   * seed and
   * the gap shrinks as the policy converges.  The within-chunk resident
   * basis carries the remaining apertures (`per_scene` / `chunked`).
   *
   * Default: `nullopt` → `false` (every first aperture solves cold, the
   * legacy behaviour).
   */
  OptBool aperture_seed_basis {};

  /**
   * @brief Keep solver presolve ON for the warm (basis-resident) aperture
   *        re-solves of a chunk.
   *
   * The warm dual re-solves of apertures 2..N run with presolve OFF by
   * default (`false`, the legacy behaviour).  CPLEX crushes an advanced
   * basis through its LP presolve (ADVIND = 1), so with `true` the warm
   * solve keeps the resident basis AND gets the reduced model — the PLP
   * setting (`osi_lp_dualopt` with presolve on).  Other backends may
   * drop the basis when presolving (HiGHS does), so leave it `false`
   * there.  Correctness-neutral: only the pivot path changes.
   *
   * Default: `nullopt` → `false`.
   */
  OptBool aperture_warm_presolve {};

  /**
   * @brief Re-evaluate the volume-dependent LP coefficients before the
   *        backward pass of the same iteration.
   *
   * The forward pass re-evaluates the volume-dependent coefficients of a
   * (scene, phase) LP (turbine production factor, seepage segment,
   * discharge limit) before solving it.  The backward / aperture solves
   * of that cell must use the SAME LP the forward solved: the cut is a
   * supporting hyperplane of that LP's value function at the forward
   * trial state.
   *
   * - `false` (default): the backward / aperture LPs keep the forward's
   *   coefficients (they persist on the live backend and in the replay
   *   buffer, so `compress` reconstructs them too).  The coefficients
   *   are refreshed only by the next forward pass, like PLP's `Rendim`.
   * - `true`: legacy behaviour.  `update_lp_for_phase` runs again before
   *   the backward / aperture solves and re-evaluates the coefficients at
   *   the forward SOLUTION of the cell ((vini + vfin) / 2), so the cut is
   *   built from an LP whose turbine efficiencies differ from the one the
   *   forward solved.
   *
   * Default: `nullopt` → `false`.
   */
  OptBool backward_update_lp {};

  /**
   * @brief Solve identical backward apertures once.
   *
   * Two apertures of a (scene, phase) are identical when they write the
   * same values into the aperture LP (every inflow / profile value they
   * provide, after the dependent-hydrology rule; exact comparison, no
   * tolerance).  With `true` (default) each distinct aperture is solved
   * once and enters the expected cut with the summed weight of its
   * copies — the same cut as solving every copy.  A phase whose list has
   * repeats is reported once (N apertures, K distinct): repeating a
   * hydrology is a modelling problem of the case.  `false` solves every
   * listed aperture (the behaviour before the option) and reports
   * nothing.
   *
   * Default: `nullopt` → `true`.
   */
  OptBool aperture_dedup {};

  /** @brief Handling of an aperture LP proven infeasible in the backward
   *         pass.
   *
   * - `feasibility_cut` (alias `fcut`, default): build a Benders
   *   feasibility cut from an elastic clone of the infeasible aperture at
   *   phase s and install it on phase s-1 at the iteration boundary
   *   (active from the next forward pass).  The cell's optimality cut is
   *   skipped in that iteration.  When the cut cannot be built the
   *   aperture falls back to `drop` (WARNING, counted as a fallback).
   *   See `ApertureInfeasibilityMode`.
   * - `drop`: drop the aperture and build the expected cut over the
   *   remaining ones as `aperture_drop_weighting` says (1.2.0 behaviour
   *   = `renormalise`).
   * - `feasibility_cut_reforward` (alias `reforward`): PLP `fasedual`
   *   parity.  The same cut, from the first infeasibility, installed on
   *   phase s-1 at once; the scene's forward pass is re-run over phases
   *   s-1..s (or s-1..T, see `aperture_fcut_reduced_iterations`) and the
   *   apertures of phase s are re-solved before the optimality cut is
   *   built, in the same iteration.  Capped by `fact_max_cycles`.
   *
   * Default: `nullopt` → `feasibility_cut`.
   */
  std::optional<ApertureInfeasibilityMode> aperture_infeasibility {};

  /** @brief Install each aperture feasibility cut on phase s-1 of EVERY
   *         scene instead of only the scene that produced it.
   *
   * Valid when the aperture LP of phase s has the same state-feasible set
   * in every scene, i.e. scenes differ only in data the apertures
   * overwrite (inflows): the aperture data comes from the aperture's
   * source scenario, not from the scene.  Checked at start-up: a cut is
   * copied only inside a group of the exchangeability check (the
   * `exchangeable` groups, the input check under `one_phi` /
   * `exchangeable`, else the start-up LP check), and the option is
   * switched off (WARNING) when no two scenes share a group, when
   * `exchangeability_check = off`, or when a coefficient is
   * re-linearised at each scene's trial state (volume-dependent
   * production factor, multi-segment seepage / discharge limit).  Under
   * `cut_sharing_mode = one_phi` the feasibility cuts follow the
   * optimality cuts to every scene instead (a WARNING when the scenes are
   * not proven to share the aperture LPs: an approximation, PLP-like).
   * Ignored under the async (`max_async_spread`) path, where scenes run
   * unsynchronised.
   *
   * Default: `nullopt` → `false` (scene-local, always valid).
   */
  OptBool aperture_fcut_sharing {};

  /** @brief Proven-infeasible drops an aperture takes before it switches
   *         to feasibility cuts (`aperture_infeasibility =
   *         feasibility_cut`).
   *
   * Counted per (scene, phase, aperture): every time that aperture's LP
   * is proven infeasible and handled soft (drop-and-rescale) its counter
   * grows.  Once the counter reaches N the triple switches to "hard"
   * (INFO log with scene, phase, aperture and drop count) and from its
   * next infeasibility on gets a feasibility cut, with the
   * drop-plus-WARNING fallback when the cut cannot be built.  So the
   * first N infeasibilities of an aperture are dropped and the (N+1)-th
   * is cut; `0` → cut from the first infeasibility.  Apertures that are
   * infeasible only occasionally (fewer than N times) are never cut.
   * Counters persist across the iterations of one solve and restart for
   * every solve (each cascade level starts from zero).  Ignored when
   * `aperture_infeasibility = drop`.
   *
   * Default: `nullopt` → 0 (`default_aperture_fcut_after_drops`): the
   * L-shaped rule from the first infeasibility.  N > 0 (2 was the default
   * before 2026-12) drops the first N infeasibilities and builds the
   * cell's expected cut with `aperture_drop_weighting`.
   */
  OptInt aperture_fcut_after_drops {};

  /** @brief Expected optimality cut of a (scene, phase) cell some of
   *         whose apertures were dropped.
   *
   * Applies wherever a cut is still built with dropped apertures:
   * `aperture_infeasibility = drop`, the soft window of
   * `aperture_fcut_after_drops > 0`, and every fallback (feasibility cut
   * not buildable, time-out, abandoned / non-optimal solve).
   *
   * - `lower_bound` (default): probability-preserving
   *   α ≥ Σ_F pₖ cₖ(x) + Σ_D pₖ·alpha_min.  Needs a finite `alpha_min`
   *   (a valid lower bound on every aperture's cost-to-go, e.g. 0 with
   *   non-negative costs); without it the cell falls back to `skip_cut`.
   * - `skip_cut`: no optimality cut for the cell in that iteration.
   * - `renormalise` (alias `renormalize`): the pre-2026-12 cut,
   *   renormalised over the feasible apertures.  Possibly invalid
   *   (overestimates Q when the cheap apertures are the infeasible
   *   ones); tagged `rcut`, counted and warned about.
   *
   * See `ApertureDropWeighting`.  Default: `nullopt` → `lower_bound`.
   */
  std::optional<ApertureDropWeighting> aperture_drop_weighting {};

  /** @brief Iterations whose aperture re-forward is reduced (PLP
   *         DualFactIter, `aperture_infeasibility =
   *         feasibility_cut_reforward` only).
   *
   * While the iteration (counted from the first iteration of this solve,
   * 0-based) is below N, an aperture feasibility cut on phase s-1 is
   * followed by a re-forward of phases s-1..s only (PLP "Fase dual
   * reducida").  From iteration N on the re-forward runs to the last
   * phase and the scene's backward pass restarts from the last phase
   * down to s, as PLP does.  `0` → always the full window.
   *
   * Default: `nullopt` → 10 (`default_aperture_fcut_reduced_iterations`,
   * PLP's DualFactIter).
   */
  OptInt aperture_fcut_reduced_iterations {};

  /** @brief State links kept in the aggregated forward-pass feasibility
   *         cut.
   *
   * - `all` (default): every link with a nonzero fixing-row dual — the
   *   classical Benders / L-shaped feasibility cut, valid with any number
   *   of coupled reservoirs.
   * - `plp`: PLP parity (`osicallsc.cpp`): also drop links whose elastic
   *   slack barely moved.  Valid only with a single reservoir; with
   *   several coupled reservoirs it can remove feasible states.
   *
   * Applies to `elastic_mode = single_cut` and to the aggregated fallback
   * of `multi_cut` / `chinneck`.  See `FeasibilityCutLinks`.
   *
   * Default: `nullopt` → `all`.
   */
  std::optional<FeasibilityCutLinks> feasibility_cut_links {};

  /** @brief Cross-pass simplex-basis warm-start reuse between the forward and
   *         backward SDDP passes.
   *
   * Generalizes `aperture_seed_basis`: in addition to the within-backward
   * resident-basis chain, the forward-pass solve's basis can seed the backward
   * dual/aperture solve of the same `(scene, phase)` and vice versa (a
   * bidirectional cross cache in `PhaseStateInfo`).  A cross basis is only a
   * warm start — it cannot change the optimum or corrupt a cut — so every mode
   * is correctness-neutral; it silently degrades to a cold solve on backends
   * without basis save/restore (only CPLEX and HiGHS support it) and is gated
   * off where the row structure is not tail-append compatible
   * (e.g. `aperture_system_file`).
   *
   * See `BasisCrossMode`.  Default: `nullopt` → `off`, except with the
   * HiGHS and CPLEX backends, where an unset value resolves to
   * `full_cross` in `build_sddp_options` (`solver_defaults_to_full_cross`;
   * HiGHS: perf/highs-hotstart, issue #1076, -30..-32 % solver time vs
   * `off` on gtopt 1.4 + HiGHS 1.16.1 with identical convergence; CPLEX:
   * 2026-12-19, less forward solver time, same bounds).  The `off` default
   * stands for the other backends.  An explicit value — even `off` —
   * always wins.
   */
  std::optional<BasisCrossMode> basis_cross_mode {};

  /** @brief Solver parameter profile of a seeded forward solve.
   *
   * `warm` (default since 2026-12-18): a forward solve with a seed basis
   * (`basis_cross_mode` warm / backward_to_forward / full_cross) is a warm
   * re-solve — advanced_basis + dual simplex + presolve off + the warm
   * sibling (`cplex_warmstart.prm`, `highs_warmstart.opts`).  The first
   * forward solve of each cell has no seed and stays cold (the pass
   * method, barrier + crossover by default), so the run is "barrier +
   * crossover once, then basis + dual simplex"; see
   * `forward_warm_fallback_ratio` for the per-cell guard.  `main`: the
   * seeded forward keeps the forward pass's own method and parameters
   * (main `param_file` + typed `forward_solver_options`); with the
   * barrier pass default the seed is never read (internal #1108).
   * Measured (Guatemala sddp_plp_2025-2026, 36 phases, iterations 2-4,
   * forward solver seconds, HiGHS 1.16.1-dse.3): 569 -> 202 (-65 %),
   * identical lower bounds (docs/methods/sddp.md, Warm forward pass).
   * See `ForwardParamProfile`.
   */
  std::optional<ForwardParamProfile> forward_param_profile {};

  /** @brief Warm forward guard: slow-warm factor of a cell.
   *
   * Per (scene, phase) cell, each warm forward solve (seed basis + simplex)
   * is timed against the cell's last cold forward solve.  After two
   * consecutive warm solves slower than this factor times the cold one,
   * the cell's next forward solve skips the seed (cold: the pass method,
   * barrier + crossover by default), which also re-captures a fresh basis
   * and cold reference; the warm solves resume afterwards.  One slow warm
   * solve (the second iteration, where the trial states still move a lot)
   * never triggers it.  `<= 0` turns the guard off.
   *
   * The guard decides on wall seconds: with it on, two runs of one case
   * can trip it in different iterations and take another vertex of a
   * degenerate phase, so they are not reproducible bit for bit.
   *
   * Default: `nullopt` -> 0 (off; 2.0 before 2026-12-19).
   */
  OptReal forward_warm_fallback_ratio {};

  /** @brief Seed basis of the first solve of each backward aperture chain.
   *
   * `auto` (default): the previous iteration's first-aperture basis under
   * `aperture_seed_basis` (unless `basis_cross_mode` = forward_to_backward /
   * full_cross), else the cell's forward basis of this iteration when the
   * forward solve is a vertex (the default; `auto` never turns the forward
   * crossover on itself) (since
   * 2026-12-19; before, no seed — barrier — under `basis_cross_mode = off`,
   * the CPLEX default; measured on Guatemala sddp_plp_2025-2026: a much
   * faster backward pass, identical bounds).
   * `forward`: the cell's forward basis of this iteration, whatever
   * `basis_cross_mode` is (the forward pass captures it and crosses over).
   * `previous`: the previous iteration's first-aperture basis (iteration 1:
   * barrier + primal crossover, the cold anchor).  `none`: no seed.  The
   * later apertures of a chain re-solve warm off the resident basis either
   * way.  See `BackwardSeedSource`.
   *
   * Default: `nullopt` -> `auto`.
   */
  std::optional<BackwardSeedSource> backward_seed_source {};

  /** @brief Backward warm guard: slow-warm factor of a cell.
   *
   * Same rule as `forward_warm_fallback_ratio`, for the first solve of a
   * cell's backward aperture chain: each seeded start is timed against the
   * cell's last cold start (or, while there is none, the cell's cold
   * forward solve); after two consecutive seeded starts slower than this
   * factor times the cold one, the cell's next chain start skips the seed
   * (cold), and the seeded starts resume afterwards.  `<= 0` turns the
   * guard off.
   *
   * Default: `nullopt` -> 0 (off).
   */
  OptReal backward_warm_fallback_ratio {};

  /** @brief Training forward crosses over because a simulation pass
   *         follows.
   *
   * The final simulation pass always crosses over (its duals are written
   * out).  `true` (default): the training forward also crosses over
   * whenever a simulation pass follows (the 2026-12-06 b59c11bd5d
   * coupling), so training and simulation walk the same vertex.  `false`
   * (opt-in): the training forward pass stays barrier
   * WITHOUT crossover every iteration (crossover is the expensive part)
   * unless something consumes its vertex — forward duals
   * feeding the cuts (no aperture set), or forward basis capture
   * (`basis_cross_mode` warm / forward_to_backward / full_cross).  On a
   * degenerate phase the simulation vertex can then meet cuts trained
   * around the barrier centre and its upper bound can depart from the
   * training bound; that is logged, not hidden (gtopt2sddp round trip
   * +26.7 %; hydro_thermal_eflow fixed_soft SDDP: gap 18.06 % vs
   * 13.01 % with crossover, the reason the default went back to `true`).
   * An explicit non-`auto` `forward_solver_options.crossover` always
   * wins.
   *
   * Default: `nullopt` → `true`.
   */
  OptBool forward_crossover_with_simulation {};

  /** @brief Mixed LP algorithm schedule: iteration of the switch.
   *
   * `N > 0`: the first `N` training iterations of the run (of each cascade
   * level: the count restarts at every level) solve with the configured
   * forward / backward algorithms (e.g. barrier); from iteration `N` on,
   * both passes solve with `algorithm_after_switch` (default dual simplex)
   * and `advanced_basis` on, warm-started from the bases saved per
   * (scene, phase) cell.  When `basis_cross_mode` is `off` the run uses
   * `full_cross` from the last pre-switch iteration on (that iteration is
   * crossed over when its solve would stay interior, so the first
   * post-switch solves get a vertex basis to start from).  Dual simplex
   * profits from the warm basis once the policy settles; barrier is
   * faster while the cuts still move the solution a lot.
   *
   * Default: `nullopt` → 0 (off: the configured algorithms all run long).
   */
  OptInt algorithm_switch_iteration {};

  /** @brief LP algorithm after `algorithm_switch_iteration`.
   *
   * Default: `nullopt` → `dual`.
   */
  std::optional<LPAlgo> algorithm_after_switch {};

  /** @brief REMOVED in 1.5.0 (`simulation_state_mode`, 1.4.0): the
   * simulation pass is always free again.  Still parsed so 1.4 inputs
   * load (``"training"`` / ``"free"``); ignored with one validation
   * warning. */
  OptName simulation_state_mode {};

  /** @brief Simulation-vs-training upper bound check.
   *
   * `warn_and_unconverge` (default) | `warn` | `off`.  See
   * `SimulationUbCheck`.
   */
  std::optional<SimulationUbCheck> simulation_ub_check {};

  /** @brief CSV file with boundary (future-cost) cuts for the last phase.
   *
   * These are analogous to PLP's "planos de embalse" — external optimality
   * cuts that approximate the expected future cost beyond the planning
   * horizon.  Each cut is of the form:
   *
   *   α ≥ rhs + Σ_i  coeff_i · state_var_i
   *
   * The CSV header row names the state variables (reservoir / battery);
   * subsequent rows provide the cut name, iteration, scene UID,
   * RHS, and gradient coefficients.
   *
   * Format:
   *
   * ```text
   * name,iteration,scene,rhs,Reservoir1,Reservoir2,...
   * cut_001,1,1,-5000.0,0.25,0.75,...
   * ```
   *
   * The `scene` column contains the scene UID (matching the `uid` field
   * in gtopt's `scene_array`).  The solver maps column headers to the LP
   * state-variable columns in the last phase and adds each cut as a
   * lower-bound constraint on the future cost variable α.
   * If empty, no boundary cuts are loaded.
   */
  /// DEPRECATED alias of `FutureCost::cuts_file` (honoured only for method =
  /// sddp / cascade); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  OptName boundary_cuts_file {};

  /** @brief How boundary cuts are loaded: noload, separated (default),
   * or combined.
   *
   * - noload — do not load boundary cuts even if a file is given.
   * - separated — load cuts per scene (scene UID matching; default).
   * - combined — load all cuts into all scenes (broadcast).
   */
  /// DEPRECATED alias of `FutureCost::mode` (honoured only for method = sddp /
  /// cascade); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  std::optional<BoundaryCutsMode> boundary_cuts_mode {};

  /** @brief How terminal/boundary cuts are shared across scenes on the
   * terminal α — the terminal-phase analogue of `cut_sharing_mode`.
   * - per_scene (default): each scene's terminal α bounded only by its own
   *   scenario's boundary cuts (valid; pairs with cut_sharing none/multicut).
   * - shared: broadcast each boundary cut onto every scene's single terminal α
   *   (valid only when the post-horizon value is scenario-identical).
   * - multicut: N terminal α columns, cut s → varphi_s, priced at the M4
   *   weight w_r = p_s (= 1/N under uniform probabilities; pairs with
   *   cut_sharing_mode=multicut).
   * When unset, derived from the legacy `boundary_cuts_mode` scope:
   * separated→per_scene, combined→shared; else per_scene.
   */
  /// DEPRECATED alias of `FutureCost::sharing` (honoured only for method = sddp
  /// / cascade); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  std::optional<BoundaryCutSharingMode> boundary_cut_sharing_mode {};

  /** @brief Maximum number of SDDP iterations to load from the boundary
   * cuts file.  Only cuts from the last N iterations (by `iteration`
   * column, i.e. PLP's IPDNumIte) are loaded.  0 = load all (default).
   */
  /// DEPRECATED alias of `FutureCost::iteration_limit` (honoured only for
  /// method = sddp / cascade); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  OptInt boundary_max_iterations {};

  /** @brief How to handle cuts referencing state variables not in the model.
   *
   * - `skip_coeff` (default): drop the missing coefficient, load the cut.
   * - `skip_cut`: skip the entire cut if any missing variable has a
   *   non-zero coefficient.
   */
  /// DEPRECATED alias of `FutureCost::missing_cut_var_mode` (honoured only for
  /// method = sddp / cascade); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  std::optional<MissingCutVarMode> missing_cut_var_mode {};

  /** @brief Apply an α-rebase (mean-shift) to boundary cuts on load.
   *
   * When enabled, for each scene the per-cut RHS is shifted so the
   * scene's cut intercepts sum to zero, and the offset is carried
   * via `LinearInterface::add_obj_constant` so `get_obj_value()`
   * remains algebraically identical to the unshifted formulation.
   *
   * The rewrite is mathematically exact: α' = α − c̄ where c̄ is the
   * per-scene mean of installed cut RHSs (post-`bc_discount`).
   * Cuts on disk round-trip cleanly (the shift is recomputed each
   * load) and all `get_obj_value()` readers (SDDP bounds, cut
   * intercepts, forward-pass costs) see the same physical value
   * whether the shift is on or off.
   *
   * Default: false — pre-existing tests assert against the on-disk
   * RHS magnitudes, so the shift is opt-in for measurement /
   * conditioning experiments.  Enable to centre boundary cut RHSs
   * around 0 (helps LP equilibration on cases where boundary cut
   * intercepts dominate runtime cut intercepts by orders of
   * magnitude).
   */
  /// DEPRECATED alias of `FutureCost::mean_shift` (honoured only for method =
  /// sddp / cascade); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  OptBool boundary_cuts_mean_shift {};

  // ``named_cuts_file`` (the CSV-based "named hot-start cuts" option)
  // was retired in 2026-05.  Internal hot-start cuts now travel via
  // ``cuts_input_file`` (Parquet) only — the typed schema is faster
  // to parse, lossless on float coefficients, and carries scene /
  // phase / iteration / extra directly without a name column.

  /// Maximum retained cuts per (scene, phase) LP.  0 = unlimited (default).
  OptInt max_cuts_per_phase {};
  /// Iterations between cut pruning passes.  Default: 10.
  OptInt cut_prune_interval {};
  /// Dual threshold for inactive cut detection.  Default: 1e-8.
  OptReal prune_dual_threshold {};

  /// Use single cut storage: store in per-scene vectors only.  Default: false.
  OptBool single_cut_storage {};
  /// Maximum total stored cuts per scene (0 = unlimited).  Default: 0.
  OptInt max_stored_cuts {};

  /** @brief Dominated-cut filter mode ("fase A", exact):
   *         `off` (default) or `dominance`.  In `dominance` mode every
   *         `cut_filter_interval` iterations each (scene, phase) cell
   *         holding more than `cut_filter_min_cell_cuts` stored
   *         optimality cuts is swept: a cut whose hyperplane lies above
   *         another same-pivot cut on the whole frozen state box is
   *         deleted (exact — Q̂ and the lower bound do not move on any
   *         feasible state; see `gtopt/cut_dominance_filter.hpp`).  Only
   *         optimality cuts are candidates; cuts of the last
   *         `cut_filter_keep_recent_iters` iterations and feasibility /
   *         boundary cuts are never deleted.  Deletion goes through
   *         `SDDPCutManager::forget_cuts` (LP rows + store + low-memory
   *         replay stay consistent). */
  std::optional<CutFilterMode> cut_filter_mode {};
  /** @brief Iterations between dominance-filter sweeps.  Default: 10
   *         (the `cut_prune_interval` cadence).  Over-threshold cells are
   *         visited in a round-robin schedule, so the per-iteration cost
   *         stays bounded on cases with thousands of cells. */
  OptInt cut_filter_interval {};
  /** @brief Never delete cuts younger than this many iterations (per
   *         cell).  Default: 10.  This also guarantees a cut is never
   *         filtered in the iteration that created it. */
  OptInt cut_filter_keep_recent_iters {};
  /** @brief Only cells with more than this many stored optimality cuts
   *         are swept.  Default: 50 — small cells keep every cut (their
   *         sweep would save little and they are usually still
   *         tightening fast). */
  OptInt cut_filter_min_cell_cuts {};
  /** @brief Dominance tolerance: a cut `k` is deleted when the box-test
   *         margin `δ(k, j)` is `>= -cut_filter_tol` for some kept cut
   *         `j` (δ ≥ 0 is exact dominance; the tolerance only absorbs
   *         floating-point roundoff of sibling cuts).  Default: 1e-7. */
  OptReal cut_filter_tol {};

  /// Run in simulation mode: no training iterations (max_iterations=0),
  /// forward-only evaluation of the policy from loaded cuts.
  /// No cuts are saved.  Default: false.
  OptBool simulation_mode {};

  /// Low memory mode: off or compress (default for SDDP/cascade).
  /// `compress` releases the solver backend after each per-(scene, phase)
  /// solve and keeps only the flat LP snapshot (optionally compressed via
  /// `memory_codec`), trading CPU time (reconstruction + decompression on the
  /// next touch) for significant memory savings on large problems.
  ///
  /// (The former `rebuild` mode was removed 2026-05-13; the JSON aliases
  /// `"rebuild"` and `"snapshot"` now both parse to `compress`.)
  ///
  /// When unset, `PlanningOptionsLP::sddp_low_memory()` resolves to
  /// `compress` for SDDP/cascade methods (the historical default was
  /// `off`).  Pass `--memory-saving off` to restore the eager-resident
  /// behaviour.
  std::optional<LowMemoryMode> low_memory_mode {};

  /// In-memory compression codec for low_memory level 2.
  /// Selects the algorithm used to compress the saved FlatLinearProblem.
  /// Default: auto (resolves to zstd level 1; set `lz4` for the fastest
  /// decompress at a ~30% larger snapshot).
  /// Accepted values: "auto", "none", "lz4", "snappy", "zstd", "gzip".
  std::optional<CompressionCodec> memory_codec {};

  /// Integrity checksum of the in-memory LP snapshots (default true).
  /// Every compressed snapshot stores the XXH3-64 of its ORIGINAL bytes
  /// (before the cross-scene XOR delta and before compression); restoring
  /// it recomputes the hash and fails the run on a mismatch instead of
  /// solving a silently different LP (RAM bit flip, dedup bug).  Costs one
  /// hash per compress and per decompress (XXH3 runs at tens of GB/s,
  /// far faster than any codec).  false: legacy unchecked buffers.
  OptBool memory_checksum {};

  /** @brief Absolute tolerance for filtering numerically tiny Benders cut
   * coefficients.
   *
   * When constructing an optimality cut, any state-variable coefficient
   * (reduced cost or row dual) whose absolute value is below this threshold
   * is dropped — both the coefficient and its corresponding RHS adjustment
   * are skipped.  This removes solver numerical noise that would otherwise
   * produce ill-conditioned cuts.
   *
   * Inspired by PLP's OptiEPS mechanism (default 1e-8 there).
   *
   * Unset ⇒ `PlanningOptionsLP::default_sddp_cut_coeff_eps` (1e-8, the
   * PLP value).  Set 0 to keep every coefficient.
   * Typical useful values: 1e-12 to 1e-8.
   */
  OptReal cut_coeff_eps {};

  // ── Convergence criteria
  // ────────────────────────────────────────────────────

  /** @brief Convergence criterion mode selection.
   *
   * - `gap_only`:        deterministic gap test only.
   * - `gap_stationary`:  gap + stationary gap detection.
   * - `statistical`:     gap + stationary + CI (default, PLP-style).
   *
   * The `statistical` mode degrades gracefully to `gap_stationary` when
   * only one scene is present (no apertures / pure Benders).
   */
  std::optional<ConvergenceMode> convergence_mode {};

  /** @brief Tolerance for stationary-gap convergence criterion.
   *
   * When the relative change in the convergence gap over the last
   * `stationary_window` iterations falls below this value, the gap is
   * considered stationary (no longer improving).  This triggers
   * convergence in two situations:
   *
   *  1. Standalone: gap is stationary → declare convergence even if
   *     gap > convergence_tol (non-zero gap accepted).
   *  2. Combined with convergence_confidence: when the CI test fails
   *     (gap > z*σ) but the gap is stationary → declare convergence
   *     (the non-zero gap has stabilised and further iterations won't
   *     help).
   *
   * Formula (after min_iterations and stationary_window completed):
   *   gap_change = |gap[i] − gap[i − window]| / max(1e-10, gap[i − window])
   *   if gap_change < stationary_tol → gap is stationary
   *
   * Default: 0.01 (1%).  Set to 0.0 to disable.
   */
  OptReal stationary_tol {};

  /** @brief Number of iterations to look back when checking for a stationary
   * gap.  Used by both the standalone stationary criterion and the
   * statistical+stationary criterion.  Default: 10.
   */
  OptInt stationary_window {};

  /** @brief Confidence level for statistical convergence criterion (0-1).
   *
   * When > 0 and multiple scenes exist, convergence is checked via
   * PLP-style confidence interval: UB - LB <= z_{α/2} * σ.
   * Combined with stationary_tol, also handles the non-zero-gap case
   * where the gap stabilises above the CI threshold.
   *
   * Default: 0.95 (95% CI).  Set to 0.0 to disable. */
  OptReal convergence_confidence {};

  /** @brief LB stall tolerance of the ``ub_lb`` stationary stop.
   *
   * The stop needs the current UB not moving by more than
   * ``stationary_tol`` and the LB only MODERATELY stationary: its relative
   * change over the window below ``max(stationary_tol,
   * stationary_lb_tol)``.  The goal is to minimise the UB; the UB-LB gap
   * (either sign) is not a convergence criterion.
   *
   * Default: 0.02 (2 %). */
  OptReal stationary_lb_tol {};

  /** @brief Accept a stationary stop on an iteration whose backward pass
   *         built aperture feasibility cuts.
   *
   * ``true`` (default, owner rule 2026-12-21): once the bounds watched by
   * ``stationary_bound`` have stalled, aperture feasibility cuts of the
   * iteration do not refuse the stop; their count is logged (WARNING when
   * they are more than 5 % of the aperture solves).  Dropped apertures
   * beyond ``aperture_drop_tolerance`` still refuse it.  ``false``: the
   * previous rule, a cut aperture blocks the stationary stop like a
   * dropped one.  The gap test, the statistical CI test and the stateless
   * LB = UB stop always count the feasibility cuts. */
  OptBool stationary_stop_with_fcuts {};

  /** @brief Signed gap floor for the stationary convergence stop.
   *
   * A ΔUB-stationary stop is refused (with a WARNING) while the signed
   * relative gap is at or below this floor: LB that far above UB means
   * the loaded cuts are not valid lower bounds for this system (foreign
   * or hot-start cuts from a system with less capacity).
   *
   * Default: -1e30 (off): a negative gap is expected when the loaded
   * cuts come from a different system (foreign boundary / hot-start base
   * cuts).  Opt-in, e.g. -0.05, refuses LB more than 5 % above UB.  A
   * stationary stop with LB more than 5 % above UB logs an INFO note. */
  OptReal stationary_gap_floor {};

  /** @brief Which bound signal the stationary stop watches.
   *
   * ``"ub_best"``: stop when the best (minimum) UB seen so far
   * has not improved by more than ``stationary_tol`` (relative) over the
   * last ``stationary_window`` iterations — robust to a noisy UB; ignores
   * the LB and the gap sign.  ``"ub"``: the pre-2026-12 ``|ΔUB|`` rule;
   * ``"lb"``: LB stall only; ``"either"``: UB or LB stalled;
   * ``"both"``: both must stall; ``"ub_best_lb"`` (alias
   * ``"ub_best_and_lb"``): best UB not improving AND LB stalled;
   * ``"ub_lb"`` (default): current UB stalled (``|ΔUB|``) AND LB
   * moderately stationary (``stationary_lb_tol``);
   * ``"off"``: no stationary stop
   * (``convergence_tol`` decides, like ``stationary_tol = 0``).  The
   * window, the opt-in gap floor and ``min_iterations`` gate every mode;
   * the UB-LB gap itself is not a criterion. */
  std::optional<StationaryBound> stationary_bound {};

  /** @brief Which iterations the best-UB stall signal ranks (#975).
   *
   * ``"none"`` (default): the raw minimum UB over every iteration.
   * ``"clean"``: only iterations with no lost scene probability, an
   * effective gap ``<= stationary_ub_best_max_gap`` and a UB not below the
   * current LB (eviction skipped when the gap is ``<=
   * stationary_gap_floor`` or the current UB is below the current LB),
   * ranked on the effective (boundary-corrected) UB.  Feeds ``ub_best``
   * and the best-UB half of ``ub_best_lb``.  Unset with a sampled training
   * forward pass (``forward_sampling_mode`` ``apertures`` / ``resampled``):
   * ``"clean"`` (gtopt 1.5.0). */
  std::optional<UbBestFilter> stationary_ub_best_filter {};

  /** @brief Largest effective gap of an iteration eligible for the best
   * UB under ``stationary_ub_best_filter = clean``.  Default 0.10;
   * ``<= 0`` disables the clause. */
  OptReal stationary_ub_best_max_gap {};

  /** @brief Which iterations the stationary window counts at a cascade
   * level.  ``"cumulative"`` (default): the (UB, LB) pairs seeded from the
   * previous levels count toward the ``stationary_window`` minimum and
   * the look-back; ``"level"``: the level's own iterations only (the rule
   * before 2026-12-07).  No effect outside a cascade. */
  std::optional<StationaryWindowScope> stationary_window_scope {};

  /** @brief Independent cut-validity oracle (diagnostic, default off).
   *
   * ``"off"`` (default): nothing runs.  ``"sample"``: after every
   * backward pass, each new cut is compared at sampled states (forward
   * trial point, state-box corners, random points) with the expected
   * value of the next-phase LPs over ALL backward apertures; runs on real
   * cases at about one extra backward pass per sampled state.
   * ``"full"``: exact check against the deterministic equivalent of the
   * backward scenario tree, one adversarial LP per cut, plus the reported
   * lower bound against the tree optimum — small cases only.  Violations
   * are logged at WARNING and counted in the iteration results; the
   * oracle never changes a cut or a bound.  See
   * ``gtopt/sddp_cut_oracle.hpp``. */
  std::optional<CutAuditOracleMode> cut_audit_oracle {};

  /** @brief When the other scenes' cuts reach a scene's LP under
   * ``cut_sharing_mode = one_phi | exchangeable``: ``"barrier"``
   * (default; per-phase synchronised backward pass) or ``"lagged"`` (no
   * per-phase wait; the iteration's cuts are copied when the backward
   * pass ends, so a scene sees the others' cuts one iteration late).
   * See ``CutSharingSync``. */
  std::optional<CutSharingSync> cut_sharing_sync {};

  /** @brief How the scenes are proven to share the same future under
   * ``cut_sharing_mode = one_phi | exchangeable``: ``"input"`` (default;
   * input-data check before the LP build, groups in
   * ``Scene.exchange_group``), ``"full"`` (start-up LP check, every
   * backward aperture of every phase), ``"sample"`` (LP check, first /
   * middle / last aperture), ``"both"`` (input + LP ``full``) or
   * ``"off"`` (no check; ``one_phi`` only).  Under ``one_phi`` the LP
   * comparison never runs (``full`` / ``sample`` ignored with a warning,
   * ``both`` = its input check) and every result is a warning.  See
   * ``ExchangeabilityCheck``. */
  std::optional<ExchangeabilityCheck> exchangeability_check {};

  /** @brief Solve the first phase once for all scenes in the training
   * forward passes: ``"off"`` (default; every scene solves phase 0) or
   * ``"auto"`` (when a start-up check finds the scenes' phase-0 LPs
   * identical and ``cut_sharing_mode`` is ``multicut`` or ``one_phi``,
   * the first scene solves phase 0 and the others adopt its solution;
   * otherwise a warning and ``off``).  The simulation pass always solves
   * every scene.  See ``SharedRootPhase``. */
  std::optional<SharedRootPhase> shared_root_phase {};

  /** @brief Consecutive structural failures before terminal-skip kicks in.
   *
   * After this many iterations of "elastic filter produced no
   * feasibility cut" failures at the same scene, mark it terminal:
   * skip its forward pass each iter until *new* cuts arrive
   * globally.  Default: 2.  Set to 0 to disable. */
  OptInt terminal_failure_threshold {};

  // ── LP solver options (per-pass override)
  // ───────────────────────────────────

  /** @brief Maximum algorithm fallback attempts for forward-pass solves.
   *
   *  Controls how many alternative algorithms the solver tries when a
   *  forward-pass LP returns non-optimal.  Default: 2 (full cycle).
   */
  OptInt forward_max_fallbacks {};

  /** @brief Scene-level fail-stop forward pass (default: false, see
   *  `PlanningOptionsLP::default_sddp_forward_fail_stop`).
   *
   *  When true (opt-in), an infeasible phase that produces a
   *  feasibility cut on its predecessor causes the scene's forward pass
   *  to **stop immediately for the current iteration**: the cut is
   *  installed on phase p-1, the scene is marked failed-this-iter, and
   *  control returns to the caller.  The next iteration starts fresh
   *  from p1 with the newly accumulated cuts (preserved in the global
   *  cut store).
   *
   *  When false (default), the PLP-style backtracking forward pass
   *  runs: after installing the fcut on p-1, `phase_idx` is
   *  decremented and p-1 is re-solved under the new cut.  If p-1 is
   *  still infeasible, a fresh fcut is installed on p-2 and the
   *  cascade continues — bounded by `forward_max_attempts`.  Kept
   *  available for regression tests and academic fixtures that depend
   *  on the cascade dynamics.
   */
  OptBool forward_fail_stop {};

  /** @brief Stop a forward backtrack that makes no progress (default:
   *  true, see `PlanningOptionsLP::default_sddp_forward_no_progress_stop`).
   *
   *  When true, the backtracking forward pass declares the scene
   *  infeasible for the iteration as soon as a feasibility cut cannot
   *  change the trial state of the previous phase: none of the
   *  installed cut rows is violated at that trial state (the elastic
   *  repair lies outside the state box and the cut was clamped to it),
   *  or the previous phase returns a trial state it already returned
   *  in this pass.  The warning names the phase, the state links and
   *  their required values.  false = the legacy loop, bounded only by
   *  `forward_max_attempts` (5000 solves per scene and pass).
   */
  OptBool forward_no_progress_stop {};

  /** @brief Tolerance snap of a no-progress backtrack (default: 1e-6,
   *  see `PlanningOptionsLP::default_sddp_forward_snap_tol`).
   *
   *  When the elastic repair of an infeasible forward phase p moves every
   *  state link by at most `forward_snap_tol × max(1, |box|)` and no
   *  installed feasibility-cut row cuts off the trial state of p-1, the
   *  infeasibility is below the solver tolerance: p is re-solved once,
   *  cold, with its incoming state pinned at the repaired values, before
   *  `forward_no_progress_stop` may declare the scene infeasible.
   *  0 disables the snap.
   */
  OptReal forward_snap_tol {};

  /** @brief Solver-tolerance factor k of the numerical accept
   *  (default: 10, see
   * `PlanningOptionsLP::default_sddp_forward_tolerance_factor`).
   *
   *  A forward phase or a backward aperture the solver declares
   *  infeasible whose elastic repair V, in the units of its feasibility
   *  cut (the unit cut), is at most
   *  `max(forward_roundoff_factor · eps · |rhs|, k · feasible_eps)` is
   *  feasible within tolerance (NUMERICAL_ACCEPT): no feasibility cut, no
   *  backtrack, no re-solve; its real-cost elastic solution is taken as
   *  the phase's solution (forward) or values the aperture (backward).
   *  The `forward_` name is kept although it governs the apertures too.
   *  0 drops the solver-tolerance part.
   */
  OptReal forward_tolerance_factor {};

  /** @brief Roundoff factor c of the numerical accept (default: 1000,
   *  see `PlanningOptionsLP::default_sddp_forward_roundoff_factor`):
   *  V ≤ c · eps · |rhs| is roundoff of the cut itself.  0 drops the
   *  roundoff part; both 0 disable the numerical accept (forward phases
   *  and apertures).
   */
  OptReal forward_roundoff_factor {};

  /** @brief Inward safety margin of forward feasibility cuts, in units
   *  of the solver feasibility tolerance (default: 0 = off, see
   *  `PlanningOptionsLP::default_sddp_fcut_inward_margin`).
   *
   *  A feasibility cut on p-1 is satisfied by the solver only to its
   *  feasibility tolerance ε, so the next trial state can land up to
   *  ε·(row scale) short of the boundary and p is infeasible again by the
   *  same tolerance-sized amount.  The bound is moved inward by
   *  `fcut_inward_margin × ε × max(1, max_i |π_i|·col_scale_i)` (capped
   *  at the row's maximum over the state box), so the trial lands
   *  strictly inside.  It cuts off only states within that margin of the
   *  boundary, so it is opt-in: a case whose only feasible state lies on
   *  the boundary becomes infeasible.  0 disables.
   */
  OptReal fcut_inward_margin {};

  /** @brief Valid per-state multi_cut bounds (default: true, see
   *  `PlanningOptionsLP::default_sddp_multi_cut_projection`).
   *
   *  When true, every per-state bound of the multi_cut feasibility cut
   *  family is replaced by the projection of the infeasible phase's
   *  feasible region on that state (min / max of the state with every
   *  other incoming state free in its box, `project_multi_cuts`), and
   *  dropped when that projection does not cut off the trial state —
   *  the state is substitutable and a per-state bound would cut off
   *  feasible states.  false = the legacy bounds at the elastic
   *  repair's values (can be invalid when several states can supply
   *  the same shortfall).
   */
  OptBool multi_cut_projection {};

  /** @brief Deepest aggregated feasibility cut (default: true, see
   *  `PlanningOptionsLP::default_sddp_fcut_deepen`).
   *
   *  An aggregated forward feasibility cut `π·x ≥ r` takes its right-hand
   *  side from the elastic repair at the trial state, so each cut shaves
   *  only the current vertex: with many substitutable states the
   *  backtrack enumerates vertices for thousands of attempts (2026-12-06
   *  CL-BO, 16 reservoirs, infeas_count 789 on one phase).  When true the
   *  right-hand side is raised to `min π·x` over the infeasible phase's
   *  feasible region with every incoming state free in its box: the cut
   *  then supports that region (still valid, as deep as possible in the
   *  direction π).  false = the elastic right-hand side.
   */
  OptBool fcut_deepen {};

  /** @brief Skip forward feasibility-cut rows already implied by an
   *  installed fcut (default: true, see
   *  `PlanningOptionsLP::default_sddp_fcut_skip_implied`).
   *
   *  A predecessor phase solved to its feasibility tolerance keeps an
   *  installed bound only to that tolerance, so the next elastic repair
   *  re-emits the same row.  When true such a row is neither installed
   *  nor counted as backtrack progress, so the aggregated fallback and
   *  the no-progress escalation still act.  false = legacy behaviour.
   */
  OptBool fcut_skip_implied {};

  /** @brief Cheap sign check of the optimality cuts after each backward
   *  pass (default: true, see
   *  `PlanningOptionsLP::default_sddp_cut_sign_check`).
   *
   *  Warns when a cut has a positive future-cost slope d(alpha)/d(state)
   *  on a volume-like state (Reservoir / VolumeRight / Battery / other
   *  storage `efin`): more stored volume should mean a lower or equal
   *  future cost.  Aggregated per state (count, max slope in USD per
   *  state unit); one summary line when every slope is <= 0.  Reads only
   *  the coefficients of the cuts just added.  false = off.
   */
  OptBool cut_sign_check {};

  /** @brief Box limit of new feasibility cuts before installing them
   *  (default: `clip`, see
   * `PlanningOptionsLP::default_sddp_fcut_box_check`):
   *  `clip` | `off`.  See `FcutBoxMode`.
   */
  std::optional<FcutBoxMode> fcut_box_check {};

  /** @brief Second solve of the forward elastic clone (default: `dual`,
   *  see `PlanningOptionsLP::default_sddp_elastic_second_pass`,
   *). See `ElasticSecondPass`.
   */
  std::optional<ElasticSecondPass> elastic_second_pass {};

  /** @brief Accept the priced elastic repair of a phase at a forward
   *  no-progress point (default: `box_clipped`, see
   *  `PlanningOptionsLP::default_sddp_forward_accept_elastic`,
   *): `never` | `box_clipped` | `always`. See
   *  `ForwardAcceptElastic`.
   */
  std::optional<ForwardAcceptElastic> forward_accept_elastic {};

  /** @brief LP algorithm of pass 1 of the forward elastic clone
   *  (default: `dual`,
   *  see `PlanningOptionsLP::default_sddp_elastic_algorithm`,
   *). See `ElasticAlgorithm`.
   */
  std::optional<ElasticAlgorithm> elastic_algorithm {};

  /** @brief Energy share α of the elastic slack price, in [0, 1]
   *  (default: 1, see `PlanningOptionsLP::default_sddp_elastic_energy_alpha`).
   *
   *  Under `model_options.elastic_cost_model = energy` each elastic
   *  slack (every elastic filter and the elastic value cut) costs, in
   *  money per physical unit, `max((1 − α) · b · VOLL + α · VOLL · |f_i|,
   *  1e-3 · b · VOLL) × cost_factor`, VOLL = `demand_fail_cost`, f_i the
   *  state's energy_equivalent_factor, b = `elastic_base_cost`.  α = 1 is
   *  the per-state energy price, α = 0 the uniform price b · VOLL (the
   *  `penalty` model).
   */
  OptReal elastic_energy_alpha {};

  /** @brief Uniform part of the elastic slack price (> 0).  Unset
   *  (default): the mean normalised energy weight `w_i` over the
   *  energy-priced incoming states of the infeasible phase, so both
   *  terms of the blend have the same scale and α means the same in
   *  every case.  An explicit number (e.g. 1) overrides the mean.
   */
  OptReal elastic_base_cost {};

  /** @brief Strip box-edge duals from elastic feasibility cuts (default:
   *  true, see `PlanningOptionsLP::default_sddp_fcut_strip_edge_duals`).
   *
   *  A state whose trial sits exactly on its box edge (emin / emax) gets
   *  a degenerate fixing-row dual in the elastic clone: any value between
   *  0 and the slack price is optimal and solvers return the slack price.
   *  The aggregated cut then lets the previous phase satisfy it by moving
   *  that unrelated state (2026-12-07 XM case: 500 fcut cycles).  When
   *  true the clone evaluates such a state just inside its box, where the
   *  dual is the true sensitivity (the cut stays valid).  false = legacy.
   */
  OptBool fcut_strip_edge_duals {};

  /** @brief Cost factor of the elastic slacks on installed fcut rows
   *  (default: 2, see
   *  `PlanningOptionsLP::default_sddp_fcut_slack_cost_factor`).
   *
   *  Under `fcut_strip_edge_duals` the elastic clone relaxes the phase's
   *  own installed feasibility-cut rows with slacks priced at
   *  `factor × row_scale`.  At factor 1 a cut the incoming state relieves
   *  1:1 ties with the state slack: the fixing-row dual is degenerate,
   *  solvers return 0 and the scene ends with no usable cut (HOLGURAS).
   *  Any factor > 1 breaks the tie; the cut stays valid for every
   *  positive factor.  1 = legacy.
   */
  OptReal fcut_slack_cost_factor {};

  /** @brief Consumed edge-nudge shrink κ (default: 0.1, see
   *  `PlanningOptionsLP::default_sddp_fcut_edge_nudge_shrink`,
   *). See `ElasticSecondPass`.
   *
   *  When the `fcut_strip_edge_duals` nudge covers the whole elastic
   *  repair, the clone is re-solved at the trial and then inside the box
   *  with the nudge scaled to κ × the true repair, so the fcut keeps the
   *  interior (non-degenerate) duals.  0 = legacy at-trial clone, whose
   *  edge duals price every state parked at emin / emax.
   */
  OptReal fcut_edge_nudge_shrink {};

  /** @brief Box-edge dual handling of the elastic fcuts (default:
   *  `free_bound`, see
   *  `PlanningOptionsLP::default_sddp_fcut_edge_dual_mode`,
   *): `free_bound` | `rc_strip` | `nudge` | `both` | `off`. See
   *  `FcutEdgeDualMode`.
   */
  std::optional<FcutEdgeDualMode> fcut_edge_dual_mode {};

  /** @brief The multicut broadcast also re-installs each cut on the
   *  scene that produced it (default: false, see
   *  `PlanningOptionsLP::default_sddp_share_cut_own_scene`).
   *
   *  The backward pass already installs every cut on its own scene's LP,
   * so the copy is a repeated row (N+1 rows per LP
   *  instead of N, degenerate duals on the pair).  true = legacy.
   */
  OptBool share_cut_own_scene {};

  /** @brief Relative cut-coefficient threshold (default: 1e-9, see
   *  `PlanningOptionsLP::default_sddp_cut_coeff_rel_eps`).
   *
   *  A cut term a_i x_i is dropped when |a_i| (u_i - l_i) is below
   *  `cut_coeff_rel_eps` times the largest such product of the row (over
   *  terms with a finite box), with the row bound relaxed by the term's
   *  worst case over the box so the cut stays valid
   *  (`cut_coeff_filter.hpp`).  0 disables the relative rule.
   */
  OptReal cut_coeff_rel_eps {};

  /** @brief Validity-preserving cut-coefficient drop (default: true, see
   *  `PlanningOptionsLP::default_sddp_cut_coeff_safe_drop`).
   *
   *  true: a term dropped by `cut_coeff_eps` relaxes the row bound by
   *  its worst case over the column box (kept when the box is
   *  unbounded).  false: the legacy plain drop, which can make a cut
   *  invalid.
   */
  OptBool cut_coeff_safe_drop {};

  /** @brief Per-scene rollback on forward-pass infeasibility (default:
   *  true, see `PlanningOptionsLP::default_sddp_forward_infeas_rollback`).
   *
   *  When `true`, a scene declared infeasible in the forward pass has
   *  every cut it has accumulated in the global cut store deleted from
   *  its LP cells and from `m_cut_store_.scene_cuts()[scene]` — both
   *  forward-pass feasibility cuts and earlier backward-pass
   *  optimality cuts go.  The bad trajectory that produced any of
   *  them is no longer trusted, and the scene starts fresh next
   *  iteration with whatever cuts arrive from peers via cut sharing
   *  or their own backward-pass.
   *
   *  Stall guard: at iteration k+1's forward dispatch, a scene that
   *  failed at iteration k retries iff the global stored-cut count
   *  has grown since the failure.  If every previously-failed scene
   *  is "stalled" (no new cuts arrived), the run aborts with a
   *  `SolverError`/`no recovery path` error to avoid an infinite loop
   *  on degenerate single-scene runs or all-scenes-failed iterations.
   *
   *  When `false` (opt-out): cuts persist across iterations even when
   *  the scene that produced them was declared infeasible — the legacy
   *  behaviour.
   */
  OptBool forward_infeas_rollback {};

  /** @brief Cuts the rollback deletes: `all` (default) or
   *  `fcuts_only` (the optimality cuts stay; they are valid whatever
   *  the trajectory).  See `RollbackScope`. */
  std::optional<RollbackScope> forward_infeas_rollback_scope {};

  /** @brief Re-solve target phase t LP before extracting cut data
   *  (default: true).
   *
   *  When ``true`` (default), the backward pass at phase t re-solves
   *  LP_t at the forward-pass trial state v̂_{t-1} **before** building
   *  the cut for α_{t-1}.  Cuts on α_t added earlier in the same
   *  backward pass — when this loop processed phase t+1 — are now
   *  reflected in z_t and the reduced costs, producing a textbook
   *  one-iter-tight Benders cut on α_{t-1}.  The aperture-success
   *  path picks up the same in-pass cuts automatically because each
   *  aperture clone is forked from LP_t (with cut replay under both
   *  native ``CPXcloneprob`` and manual ``clone_from_flat`` routes).
   *
   *  When ``false``, cuts use the forward-pass cached
   *  ``forward_full_obj_physical`` and StateVariable-mirrored reduced
   *  costs.  Cheaper per iteration, but a fresh cut at phase T takes
   *  ≈ T iterations to fully ripple to phase 1.
   *
   *  Cost: one extra LP resolve per (scene, phase) per backward pass.
   *  On the large hydrothermal case scale (50 phases × 7 scenes ≈ 350 extra
   * resolves per iter, ≈75 ms each) this is +26 s per iter — typically
   *  recovered by needing 5-10× fewer iterations to converge. */
  OptBool backward_resolve_target {};

  /** @brief Re-solve the source phase LP after installing each aperture
   *  backward cut, as an optimality check (default: false).
   *
   *  The aperture path builds the expected cut on α_{t-1} from the
   *  aperture clones and installs it on LP_{t-1}.  Nothing downstream
   *  reads LP_{t-1}'s post-cut solution: the next backward step clones
   *  LP_{t-1} and seeds its apertures from the forward basis, and the
   *  next forward pass re-solves it anyway.  The re-solve only guards
   *  against a numerically broken cut (non-optimal → revert the row and
   *  install the forward-data bcut instead).  It costs one extra LP
   *  solve per (scene, phase) per iteration — a sizeable share of the
   *  backward pass on large cases — and PLP has no equivalent step.
   *  Set true to restore the check. */
  OptBool aperture_cut_resolve {};

  /** @brief Maximum algorithm fallback attempts for backward-pass and
   *  aperture solves.
   *
   *  Controls how many alternative algorithms the solver tries when a
   *  backward-pass or aperture LP returns non-optimal.  Default: 0
   *  (no fallback — fail immediately).
   */
  OptInt backward_max_fallbacks {};

  /** @brief SDDP work pool CPU over-commit factor.
   *  Multiplied by hardware_concurrency to set max pool threads.
   *  Default 4.0 — extra threads keep CPUs busy while others block on
   *  the clone mutex. */
  OptReal pool_cpu_factor {};

  /** @brief Process memory limit in MB for the SDDP work pool.
   *  When non-zero, the pool blocks task dispatch if process RSS exceeds
   *  this value.  Accepts values parsed by parse_memory_size (e.g. 5G).
   *  0 = no limit (default). */
  OptReal pool_memory_limit_mb {};

  /** @brief Work-pool cap on process swap usage (VmSwap) in MB.
   *  Task dispatch is throttled while the process VmSwap is at/above
   *  this value AND still growing by more than `pool_swap_growth_mb`
   *  per 5 s window, i.e. only while the process is actively being
   *  swapped out.  A large but static VmSwap (cold pages parked on
   *  swap) never throttles.  Applies to every work pool of the run
   *  (LP build, SDDP, monolithic, output).  0 = gate off.
   *  Default 2048. */
  OptReal pool_max_process_swap_mb {};

  /** @brief VmSwap growth (MB per 5 s window) above which the process
   *  counts as actively swapping for `pool_max_process_swap_mb`.
   *  0 = any net growth counts.  Default 64. */
  OptReal pool_swap_growth_mb {};

  /** @brief Maximum iteration spread between fastest and slowest scene
   *  when cut_sharing is none and multiple scenes exist.
   *
   * When > 0, the solver runs scenes asynchronously: each scene
   * progresses through its own forward/backward iteration loop.  The
   * pool's SDDPTaskKey priority naturally schedules slower scenes first
   * (lower iteration -> higher priority), self-regulating the spread.
   *
   * EXPERIMENTAL (a WARNING says so at the start): a graceful stop loses
   * the output of the scenes that have not run their simulation pass, and
   * runs are not reproducible.
   *
   * 0 = synchronous (default).
   */
  OptInt max_async_spread {};

  /** @brief How to drain in-flight cuts after the aggregate-convergence
   *  stop signal fires in `SDDPMethod::solve_async`.
   *
   *  See `CutDrainMode` for the full rationale.  Summary:
   *   - `count`     — per-scene count snapshot; legacy asymmetric.
   *   - `iteration` — filter by `cut.iteration_index <= certified`;
   *                   symmetric, deterministic.  Default.
   *   - `all`       — keep every cut; maximises retention, gives up
   *                   run-to-run determinism.
   */
  std::optional<CutDrainMode> cut_drain_mode {};

  /** @brief What a graceful stop leaves of the simulation pass (default
   *  `no_backtrack`, see `StopSimulationMode`).
   */
  std::optional<StopSimulationMode> stop_simulation_mode {};

  /** @brief What a problem without state variables does (default `auto`:
   *  skip the training, solve every phase once; `train`: iterate as
   *  before).  See `StatelessMode`.
   */
  std::optional<StatelessMode> stateless_mode {};

  /** @brief Which backward optimality cuts equal to an installed one are
   *  skipped (default `stateless`: the constant cuts of a problem without
   *  state variables; `all`; `off` installs every cut, the behaviour
   *  before the option).  Never under cut sharing across scenes.  See
   *  `CutDedupMode`.
   */
  std::optional<CutDedupMode> cut_dedup {};

  /** @brief Which stop / sentinel files are trusted (default `owner`:
   *  own regular file, not a symlink, not world-writable, group-writable
   *  only by the user's primary group; `any` = legacy existence test).
   *  See `ApiStopAuth`.
   */
  std::optional<ApiStopAuth> api_stop_auth {};

  /** @brief File mode of `solver_status.json` (default `owner` = 0600;
   *  `group` = 0640; `umask` = legacy).  See `ApiStatusMode`.
   */
  std::optional<ApiStatusMode> api_status_mode {};

  /** @brief Optional LP solver configuration for SDDP forward pass.
   *
   * When set, these options are merged with the global
   * `PlanningOptions::solver_options`.  Forward-pass-specific options
   * take precedence over the global ones.
   *
   * Typical use: use barrier for the forward pass (fresh solves) while
   * using dual simplex for the backward pass (warm-started resolves).
   */
  std::optional<SolverOptions> forward_solver_options {};

  /** @brief Optional LP solver configuration for SDDP backward pass.
   *
   * When set, these options are merged with the global
   * `PlanningOptions::solver_options`.  Backward-pass-specific options
   * take precedence over the global ones.
   *
   * Typical use: use dual simplex for the backward pass.
   */
  std::optional<SolverOptions> backward_solver_options {};

  /// Number of JSON-facing fields in this struct.  MUST be bumped when
  /// a field is added, together with the THREE position-synced lists in
  /// `json_sddp_options.hpp` (constructor parameters, `json_member_list`,
  /// `to_json_data` tuple), the `merge()` below, the
  /// `PlanningOptionsLP` accessor, the `planning_method.cpp` copy line,
  /// and `SDDP_OPTION_KEYS` in `scripts/gtopt_shared/options_meta.py`
  /// (a schema-parity pytest enforces the Python side; a `static_assert`
  /// in `json_sddp_options.hpp` enforces the tuple against this count).
  static constexpr std::size_t json_field_count = 170;

  void merge(SddpOptions&& opts)
  {
    merge_opt(cut_sharing_mode, opts.cut_sharing_mode);
    merge_opt(forward_sampling_mode, opts.forward_sampling_mode);
    merge_opt(integer_cuts_mode, opts.integer_cuts_mode);
    merge_opt(strengthened_mip_time_limit, opts.strengthened_mip_time_limit);
    merge_opt(markov_states, std::move(opts.markov_states));
    merge_opt(markov_transition, std::move(opts.markov_transition));
    merge_opt(cut_drain_mode, opts.cut_drain_mode);
    merge_opt(stop_simulation_mode, opts.stop_simulation_mode);
    merge_opt(stateless_mode, opts.stateless_mode);
    merge_opt(cut_dedup, opts.cut_dedup);
    merge_opt(api_stop_auth, opts.api_stop_auth);
    merge_opt(api_status_mode, opts.api_status_mode);
    merge_opt(cut_directory, std::move(opts.cut_directory));
    merge_opt(api_enabled, opts.api_enabled);
    merge_opt(update_lp_skip, opts.update_lp_skip);
    merge_opt(max_iterations, opts.max_iterations);
    merge_opt(min_iterations, opts.min_iterations);
    merge_opt(convergence_tol, opts.convergence_tol);
    merge_opt(elastic_penalty, opts.elastic_penalty);
    merge_opt(scale_alpha, opts.scale_alpha);
    merge_opt(alpha_min, opts.alpha_min);
    merge_opt(alpha_floor_mode, opts.alpha_floor_mode);
    merge_opt(lower_bound_mode, opts.lower_bound_mode);
    merge_opt(cut_recovery_mode, opts.cut_recovery_mode);
    merge_opt(recovery_mode, opts.recovery_mode);
    merge_opt(save_per_iteration, opts.save_per_iteration);
    merge_opt(cuts_input_file, std::move(opts.cuts_input_file));
    merge_opt(sentinel_file, std::move(opts.sentinel_file));
    merge_opt(setup_honours_stop, opts.setup_honours_stop);
    merge_opt(hot_start_cuts_persist, opts.hot_start_cuts_persist);
    merge_opt(elastic_mode, opts.elastic_mode);
    merge_opt(fact_eps, opts.fact_eps);
    merge_opt(fact_max_cycles, opts.fact_max_cycles);
    merge_opt(fcut_log, opts.fcut_log);
    merge_opt(aperture_failure_dump, opts.aperture_failure_dump);
    merge_opt(aperture_failure_dump_max, opts.aperture_failure_dump_max);
    merge_opt(aperture_rescue, opts.aperture_rescue);
    merge_opt(aperture_timeout_retry, opts.aperture_timeout_retry);
    merge_opt(infeasibility_dump_after, opts.infeasibility_dump_after);
    merge_opt(infeasibility_dump_factor, opts.infeasibility_dump_factor);
    merge_opt(infeasibility_dump_keep, opts.infeasibility_dump_keep);
    merge_opt(infeasibility_dump_max_mb, opts.infeasibility_dump_max_mb);
    merge_opt(infeasibility_dump_iis, opts.infeasibility_dump_iis);
    merge_opt(aperture_fcut_cell_cut, opts.aperture_fcut_cell_cut);
    merge_opt(aperture_failure_value, opts.aperture_failure_value);
    merge_opt(aperture_drop_floor_alpha_min,
              opts.aperture_drop_floor_alpha_min);
    merge_opt(aperture_fcut_eps, opts.aperture_fcut_eps);
    merge_opt(aperture_fcut_max_repeats, opts.aperture_fcut_max_repeats);
    merge_opt(aperture_fcut_repeat_tol, opts.aperture_fcut_repeat_tol);
    merge_opt(aperture_fcut_dump_after, opts.aperture_fcut_dump_after);
    merge_opt(aperture_drop_tolerance, opts.aperture_drop_tolerance);
    merge_opt(multi_cut_threshold, opts.multi_cut_threshold);
    merge_opt(apertures, std::move(opts.apertures));
    merge_opt(num_apertures, opts.num_apertures);
    merge_opt(aperture_selection_mode, std::move(opts.aperture_selection_mode));
    merge_opt(aperture_quantile, opts.aperture_quantile);
    merge_opt(aperture_order_check, std::move(opts.aperture_order_check));
    merge_opt(aperture_order, std::move(opts.aperture_order));
    merge_opt(aperture_solve_order, std::move(opts.aperture_solve_order));
    merge_opt(dependent_hydrology_mode,
              std::move(opts.dependent_hydrology_mode));
    merge_opt(aperture_directory, std::move(opts.aperture_directory));
    merge_opt(aperture_system_file, std::move(opts.aperture_system_file));
    merge_opt(aperture_timeout, opts.aperture_timeout);
    merge_opt(aperture_timeout_barrier_factor,
              opts.aperture_timeout_barrier_factor);
    merge_opt(aperture_barrier_after_timeouts,
              opts.aperture_barrier_after_timeouts);
    merge_opt(aperture_timeout_floor, opts.aperture_timeout_floor);
    merge_opt(aperture_barrier_reset, opts.aperture_barrier_reset);
    merge_opt(save_aperture_lp, opts.save_aperture_lp);
    merge_opt(lp_debug_passes, std::move(opts.lp_debug_passes));
    merge_opt(aperture_use_manual_clone, opts.aperture_use_manual_clone);
    merge_opt(release_backends, opts.release_backends);
    merge_opt(free_solver_scratch, opts.free_solver_scratch);
    merge_opt(release_after_alpha, opts.release_after_alpha);
    merge_opt(share_cell_scales, opts.share_cell_scales);
    merge_opt(aperture_drop_fcuts, opts.aperture_drop_fcuts);
    merge_opt(aperture_chunk_mode, opts.aperture_chunk_mode);
    merge_opt(aperture_chunk_size, opts.aperture_chunk_size);
    merge_opt(aperture_solve_mode, opts.aperture_solve_mode);
    merge_opt(aperture_screen_count, opts.aperture_screen_count);
    merge_opt(aperture_seed_basis, opts.aperture_seed_basis);
    merge_opt(aperture_warm_presolve, opts.aperture_warm_presolve);
    merge_opt(backward_update_lp, opts.backward_update_lp);
    merge_opt(aperture_dedup, opts.aperture_dedup);
    merge_opt(aperture_infeasibility, opts.aperture_infeasibility);
    merge_opt(aperture_fcut_sharing, opts.aperture_fcut_sharing);
    merge_opt(aperture_fcut_after_drops, opts.aperture_fcut_after_drops);
    merge_opt(aperture_drop_weighting, opts.aperture_drop_weighting);
    merge_opt(aperture_fcut_reduced_iterations,
              opts.aperture_fcut_reduced_iterations);
    merge_opt(feasibility_cut_links, opts.feasibility_cut_links);
    merge_opt(basis_cross_mode, opts.basis_cross_mode);
    merge_opt(forward_param_profile, opts.forward_param_profile);
    merge_opt(forward_warm_fallback_ratio, opts.forward_warm_fallback_ratio);
    merge_opt(backward_seed_source, opts.backward_seed_source);
    merge_opt(backward_warm_fallback_ratio, opts.backward_warm_fallback_ratio);
    merge_opt(forward_crossover_with_simulation,
              opts.forward_crossover_with_simulation);
    merge_opt(algorithm_switch_iteration, opts.algorithm_switch_iteration);
    merge_opt(algorithm_after_switch, opts.algorithm_after_switch);
    merge_opt(simulation_state_mode, std::move(opts.simulation_state_mode));
    merge_opt(simulation_ub_check, opts.simulation_ub_check);
    merge_opt(boundary_cuts_file, std::move(opts.boundary_cuts_file));
    merge_opt(boundary_cuts_mode, opts.boundary_cuts_mode);
    merge_opt(boundary_cut_sharing_mode, opts.boundary_cut_sharing_mode);
    merge_opt(boundary_max_iterations, opts.boundary_max_iterations);
    merge_opt(boundary_cuts_mean_shift, opts.boundary_cuts_mean_shift);
    merge_opt(missing_cut_var_mode, opts.missing_cut_var_mode);
    merge_opt(max_cuts_per_phase, opts.max_cuts_per_phase);
    merge_opt(cut_prune_interval, opts.cut_prune_interval);
    merge_opt(prune_dual_threshold, opts.prune_dual_threshold);
    merge_opt(single_cut_storage, opts.single_cut_storage);
    merge_opt(max_stored_cuts, opts.max_stored_cuts);
    merge_opt(cut_filter_mode, opts.cut_filter_mode);
    merge_opt(cut_filter_interval, opts.cut_filter_interval);
    merge_opt(cut_filter_keep_recent_iters, opts.cut_filter_keep_recent_iters);
    merge_opt(cut_filter_min_cell_cuts, opts.cut_filter_min_cell_cuts);
    merge_opt(cut_filter_tol, opts.cut_filter_tol);
    merge_opt(simulation_mode, opts.simulation_mode);
    merge_opt(low_memory_mode, opts.low_memory_mode);
    merge_opt(memory_codec, opts.memory_codec);
    merge_opt(memory_checksum, opts.memory_checksum);
    merge_opt(cut_coeff_eps, opts.cut_coeff_eps);
    merge_opt(convergence_mode, opts.convergence_mode);
    merge_opt(stationary_tol, opts.stationary_tol);
    merge_opt(stationary_window, opts.stationary_window);
    merge_opt(convergence_confidence, opts.convergence_confidence);
    merge_opt(stationary_lb_tol, opts.stationary_lb_tol);
    merge_opt(stationary_stop_with_fcuts, opts.stationary_stop_with_fcuts);
    merge_opt(stationary_gap_floor, opts.stationary_gap_floor);
    merge_opt(stationary_bound, opts.stationary_bound);
    merge_opt(stationary_ub_best_filter, opts.stationary_ub_best_filter);
    merge_opt(stationary_ub_best_max_gap, opts.stationary_ub_best_max_gap);
    merge_opt(stationary_window_scope, opts.stationary_window_scope);
    merge_opt(cut_audit_oracle, opts.cut_audit_oracle);
    merge_opt(cut_sharing_sync, opts.cut_sharing_sync);
    merge_opt(exchangeability_check, opts.exchangeability_check);
    merge_opt(shared_root_phase, opts.shared_root_phase);
    merge_opt(terminal_failure_threshold, opts.terminal_failure_threshold);
    merge_opt(forward_max_fallbacks, opts.forward_max_fallbacks);
    merge_opt(forward_fail_stop, opts.forward_fail_stop);
    merge_opt(forward_no_progress_stop, opts.forward_no_progress_stop);
    merge_opt(forward_snap_tol, opts.forward_snap_tol);
    merge_opt(forward_tolerance_factor, opts.forward_tolerance_factor);
    merge_opt(forward_roundoff_factor, opts.forward_roundoff_factor);
    merge_opt(fcut_inward_margin, opts.fcut_inward_margin);
    merge_opt(multi_cut_projection, opts.multi_cut_projection);
    merge_opt(fcut_deepen, opts.fcut_deepen);
    merge_opt(fcut_skip_implied, opts.fcut_skip_implied);
    merge_opt(cut_sign_check, opts.cut_sign_check);
    merge_opt(fcut_box_check, opts.fcut_box_check);
    merge_opt(elastic_algorithm, opts.elastic_algorithm);
    merge_opt(elastic_second_pass, opts.elastic_second_pass);
    merge_opt(forward_accept_elastic, opts.forward_accept_elastic);
    merge_opt(elastic_energy_alpha, opts.elastic_energy_alpha);
    merge_opt(elastic_base_cost, opts.elastic_base_cost);
    merge_opt(fcut_strip_edge_duals, opts.fcut_strip_edge_duals);
    merge_opt(fcut_slack_cost_factor, opts.fcut_slack_cost_factor);
    merge_opt(fcut_edge_nudge_shrink, opts.fcut_edge_nudge_shrink);
    merge_opt(fcut_edge_dual_mode, opts.fcut_edge_dual_mode);
    merge_opt(share_cut_own_scene, opts.share_cut_own_scene);
    merge_opt(cut_coeff_rel_eps, opts.cut_coeff_rel_eps);
    merge_opt(cut_coeff_safe_drop, opts.cut_coeff_safe_drop);
    merge_opt(forward_infeas_rollback, opts.forward_infeas_rollback);
    merge_opt(forward_infeas_rollback_scope,
              opts.forward_infeas_rollback_scope);
    merge_opt(backward_resolve_target, opts.backward_resolve_target);
    merge_opt(aperture_cut_resolve, opts.aperture_cut_resolve);
    merge_opt(backward_max_fallbacks, opts.backward_max_fallbacks);
    merge_opt(max_async_spread, opts.max_async_spread);
    merge_opt(pool_cpu_factor, opts.pool_cpu_factor);
    merge_opt(pool_memory_limit_mb, opts.pool_memory_limit_mb);
    merge_opt(pool_max_process_swap_mb, opts.pool_max_process_swap_mb);
    merge_opt(pool_swap_growth_mb, opts.pool_swap_growth_mb);
    if (opts.forward_solver_options.has_value()) {
      if (forward_solver_options.has_value()) {
        forward_solver_options->merge_pass(*opts.forward_solver_options);
      } else {
        forward_solver_options = opts.forward_solver_options;
      }
    }
    if (opts.backward_solver_options.has_value()) {
      if (backward_solver_options.has_value()) {
        backward_solver_options->merge_pass(*opts.backward_solver_options);
      } else {
        backward_solver_options = opts.backward_solver_options;
      }
    }

    auto _ = std::move(opts);
  }
};

}  // namespace gtopt
