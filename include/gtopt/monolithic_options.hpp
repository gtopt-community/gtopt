/**
 * @file      monolithic_options.hpp
 * @brief     Monolithic solver configuration parameters
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <string_view>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/monolithic_enums.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// ─── MipStartOptions: staged warm-start configuration ───────────────────────
//
// The initial-MIP-solution (warm-start) pipeline runs as a sequence of cleanly
// separated stages immediately before the monolithic MIP solve:
//
//   relax → dive (propagate → verify → repair) → [scip_repair] → inject
//
// The default `dive` generator (MipStartDive) produces a VERIFIED feasible
// start; `dive.enabled=false` restores the legacy round → domain_rules
// candidate.
// `enabled` is the master on/off switch (replaces the old `method != none`).
// Stage 0 (relax) ALSO runs when `relax.check` is true on its own, for a
// diagnosis-only pass with no injection.  `from_file` swaps the round+rules
// candidate source for a replayed dump (cross-solver hand-off).  Every field
// is optional; defaults are applied at the consume site.

/// A peak/solar hour-of-day sub-window `[start, end)` for the peak-injection
/// domain rule.  Hour-of-day is `(stage.timeinit + intra-stage cumulative
/// duration) mod 24` (the planning horizon starts at hour 0).
struct MipStartWindow
{
  /** @brief Inclusive start hour-of-day `[0, 24)`. */
  OptReal start {};
  /** @brief Exclusive end hour-of-day `[0, 24]`. */
  OptReal end {};

  void merge(MipStartWindow&& opts)
  {
    merge_opt(start, opts.start);
    merge_opt(end, opts.end);
    auto _ = std::move(opts);
  }
};

/// STAGE 2 add-on: peak-injection domain rule (battery + hydro seeding).
///
/// Seeds storage / hydro injection units to be committed ON during the
/// relevant window in the rounded integer start (the `PeakInjectionRule`).
/// Two unit classes, distinguished by topology:
///   - reservoir-fed HYDRO (any turbine-linked generator): commit ON across
///     the evening `peak_window` so it injects when the system is most
///     stressed.
///   - BATTERY discharge (any converter's discharge generator): seed the unit
///     ACTIVE across BOTH the `solar_window` (charge) and the evening
///     `peak_window` (discharge), approximating a single daily charge→discharge
///     cycle.  An `expand_batteries` battery exposes a SINGLE shared activity
///     binary, so the binary marks "active" in both windows while the
///     continuous charge/discharge columns (which the MIP optimizes) pick the
///     direction.
/// Conservative — only ever flips a status binary toward ON inside a window
/// (never OFF, never outside), so the MIP still validates and re-optimizes.
/// `enabled` default TRUE.
struct MipStartPeakInjection
{
  /** @brief Master on/off for the peak-injection rule (default true). */
  OptBool enabled {};
  /** @brief Evening peak / discharge window (default 18→23). */
  MipStartWindow peak_window {};
  /** @brief Battery solar-charge window (default 9→17). */
  MipStartWindow solar_window {};

  void merge(MipStartPeakInjection&& opts)
  {
    merge_opt(enabled, opts.enabled);
    peak_window.merge(std::move(opts.peak_window));
    solar_window.merge(std::move(opts.solar_window));
    auto _ = std::move(opts);
  }
};

/// STAGE 2: domain (power-system) commitment-repair rules applied to the
/// rounded candidate.  Each toggle gates one rule in the default pipeline.
struct MipStartDomainRules
{
  /** @brief Register the min-up/min-down run-length rule (default true). */
  OptBool min_up_down {};
  /** @brief Register the commitment-logic (u/v/w consistency) rule, run LAST
   * (default true). */
  OptBool commitment_logic {};
  /** @brief Peak-injection seeding (battery + hydro). */
  MipStartPeakInjection peak_injection {};

  void merge(MipStartDomainRules&& opts)
  {
    merge_opt(min_up_down, opts.min_up_down);
    merge_opt(commitment_logic, opts.commitment_logic);
    peak_injection.merge(std::move(opts.peak_injection));
    auto _ = std::move(opts);
  }
};

/// STAGE 0: LP-relaxation analysis & diagnosis.  Runs whenever the pipeline is
/// `enabled` (the generator needs the relaxation) or `check` is explicitly true
/// (diagnosis-only, no injection).
struct MipStartRelax
{
  /** @brief Solver options (algorithm, params, time limit, …) applied to the
   * LP-relaxation solve only — overlaid on the monolithic solver options so
   * the relaxation can use a different algorithm than the MIP. */
  std::optional<SolverOptions> solver_options {};
  /** @brief Run the LP-relaxation feasibility analysis even when the pipeline
   * is not `enabled` (diagnosis-only). Default false. */
  OptBool check {};
  /** @brief Print the saturated / binding constraints (nonzero dual) from the
   * LP relaxation. Default false. */
  OptBool report_saturated {};
  /** @brief Policy when the LP relaxation is infeasible: stop (default),
   * warn, or feasopt (diagnose then stop). */
  std::optional<RelaxInfeasibleAction> on_infeasible {};

  void merge(MipStartRelax&& opts)
  {
    if (opts.solver_options.has_value()) {
      if (solver_options.has_value()) {
        // A per-pass block: `merge` alone drops the non-optional fields
        // (algorithm, crossover, presolve, max_fallbacks, ...).
        solver_options->merge_pass(*opts.solver_options);
      } else {
        solver_options = opts.solver_options;
      }
    }
    merge_opt(check, opts.check);
    merge_opt(report_saturated, opts.report_saturated);
    merge_opt(on_infeasible, opts.on_infeasible);
    auto _ = std::move(opts);
  }
};

/// STAGE 1: round the relaxation's integer columns.
struct MipStartRound
{
  /** @brief Threshold for rounding a relaxed binary up to 1 (default 0.5). */
  OptReal threshold {};

  void merge(MipStartRound&& opts)
  {
    merge_opt(threshold, opts.threshold);
    auto _ = std::move(opts);
  }
};

/// STAGE 4 (optional): SCIP feasibility repair.  When `enabled`, the
/// round+rules (or file) candidate is handed to SCIP, whose completesol/repair
/// heuristics turn it into a genuinely feasible integer solution before
/// injection.  Composable with ANY active solver; requires the SCIP plugin
/// (self-skips, keeping the pre-SCIP candidate, when absent).  Default false.
struct MipStartScipRepair
{
  OptBool enabled {};

  void merge(MipStartScipRepair&& opts)
  {
    merge_opt(enabled, opts.enabled);
    auto _ = std::move(opts);
  }
};

/// STAGES 1-3 (default generator): relaxation-guided propagation DIVE +
/// fixed-integer LP verification + elastic / sub-MIP repair.  Replaces the
/// legacy round → domain-rules candidate, which on real UC MIPs (combined-cycle
/// configuration exclusivity, operational `u <= 0` rows, min up/down windows)
/// produced starts the backend rejected outright.  The dive is generic: it
/// fixes the integer columns one at a time in relaxation-confidence order and
/// runs activity-based bound propagation over EVERY LP row (no element names,
/// no PAMPL knowledge), so any pure-integer structure — exclusivity, plant
/// configuration ⇒ unit, min up/down, logic, fixed status — is satisfied by
/// construction; the fixed-integer LP then checks the mixed rows.
struct MipStartDive
{
  /** @brief Use the dive generator (default true).  false ⇒ legacy
   * round + domain-rules candidate. */
  OptBool enabled {};
  /** @brief Bound propagation during the dive (default true; needs the
   * retained flat LP, otherwise the dive degrades to round + rules). */
  OptBool propagate {};
  /** @brief Solve the fixed-integer LP of the candidate to verify it and to
   * complete the continuous dispatch (default true). */
  OptBool verify {};
  /** @brief Elastic repair rounds when the fixed-integer LP is infeasible
   * (default 3; 0 disables). */
  OptInt repair_rounds {};
  /** @brief Bounded sub-MIP over the still-violating integer cells when the
   * repair rounds fail (default true). */
  OptBool sub_mip {};
  /** @brief Wall-clock limit [s] of the repair sub-MIP.  Unset (default) ⇒
   * max(120, 4 × the LP relaxation solve time): the sub-MIP's root LP is
   * that relaxation with most integers fixed, about as costly on a network
   * UC, so a fixed 120 s could end it before its root (CEN PCP day). */
  OptReal sub_mip_time_limit {};
  /** @brief Elastic deviation penalty in RAW objective units per unit of
   * integer deviation, added to the original objective.  Unset (default) ⇒
   * a pure feasibility elastic LP (deviation only, original costs ignored),
   * which is better conditioned and warm-starts primal feasible. */
  OptReal penalty {};
  /** @brief LP algorithm of the elastic repair LP (also used by the
   * `unserved_guard` repair of the legacy candidate).
   *
   *  - `barrier` (default): cold barrier, without crossover unless
   *    `elastic_crossover`.  Scales with the model: on the CEN PCP week (1.5 M
   * columns, 95 k binaries) a warm primal simplex ran for more than 30 min per
   *    repair round, while barrier solves the same matrix in a few minutes.
   *  - `primal`: warm primal simplex from the relaxation basis (primal
   *    feasible for the pure feasibility objective).  The previous
   *    behaviour; cheap on small UC slices only.
   *  - `dual`: warm dual simplex from the relaxation basis.
   *  - `default`: the backend's own choice, cold. */
  std::optional<LPAlgo> elastic_algorithm {};
  /** @brief Crossover of the fixed-integer verify LP (also the
   * `unserved_guard` verify and the repair sub-MIP's fixed-LP check).
   *
   *  - unset / false (default): cold barrier WITHOUT crossover.  The verify
   *    reads only the status, the objective and the primal, never a basis.
   *    On the daily weekly UC (CPLEX, ~950 k rows, ~70 k binaries) the
   *    barrier was fast but the forced primal crossover ended with primal
   *    infeasibility ~900 and CPLEX then ran a devex simplex cleanup for
   *    more than 50 min.  A no-basis status that is neither optimal nor
   *    proven infeasible is re-solved once with barrier + primal crossover.
   *  - true: the previous behaviour, cold barrier + forced primal crossover
   *    (vertex solution) on every verify. */
  OptBool verify_crossover {};
  /** @brief What a no-crossover verify LP that ends neither optimal nor
   * proven infeasible means.
   *  - false / unset (default): not feasible; the candidate goes to the
   *    next elastic repair round.  On the daily weekly UC (CPLEX) the
   *    barrier diverged on an infeasible fixed LP and the crossover retry
   *    ran a primal phase I for more than 95 min.
   *  - true: re-solve once with barrier + primal crossover and let that
   *    solve decide (behaviour before 2026-12-20). */
  OptBool verify_unclear_retry {};
  /** @brief A verify LP that ends neither optimal nor proven infeasible is
   * still a FEASIBLE start when the interior point it returned has a
   * measured primal infeasibility (max violation of every row and bound,
   * `SolverBackend::solution_quality`) at or below this value times
   * max(1, max|x|) (relative).  A start needs primal feasibility only; the
   * point's objective is an upper bound of the fixed LP's optimum and no
   * dual of it is published.  Unset = 1e-8; <= 0 = off (the status alone
   * decides, `verify_unclear_retry`).  Checked before the retry.  Also
   * applied to the elastic repair LPs: a primal feasible point of a barrier
   * that ended not optimal is used without a re-solve with crossover. */
  OptReal verify_accept_tol {};
  /** @brief Crossover of the elastic repair LP when `elastic_algorithm` is
   * `barrier` (the default; also the `unserved_guard` repair).
   *
   *  - unset / false (default): cold barrier WITHOUT crossover.  The repair
   *    reads only the column values (which integer cells move), never a
   *    basis or duals.  A non-optimal result is re-solved once with
   *    barrier + primal crossover.
   *  - true: the previous behaviour, cold barrier + forced primal
   *    crossover (vertex solution).
   *
   *  The warm `primal` / `dual` simplex choices are unaffected. */
  OptBool elastic_crossover {};
  /** @brief Vertex polish of a VERIFIED start (dive or repair sub-MIP).
   *
   *  The verify LP is a barrier without crossover: its point is feasible
   *  for the verdict but not to the solver's tolerances, so a backend
   *  `check_feasibility` start discards it, and `solve_fixed` makes the
   *  backend re-solve the fixed-integer LP itself (CPLEX:
   *  single-thread start processing, hours on a national weekly UC, after
   *  which it discarded the start).
   *
   *  - unset / false (default): no polish; the verified start is injected
   *    with `solve_fixed` (the backend completes the dispatch).
   *  - true: once, after the verdict, the fixed-integer LP of the start is
   *    re-solved by a warm dual simplex from the relaxation's optimal basis
   *    (only integer bounds changed, so the basis stays dual feasible).
   *    An optimal vertex replaces the start and is injected complete with
   *    `check_feasibility` (no backend LP); any other result keeps the
   *    barrier start and `solve_fixed`.  An explicit `inject.effort` always
   *    wins. */
  OptBool polish_vertex {};
  /** @brief LP algorithm of the vertex polish (`polish_vertex = true`).
   *
   *  - unset / `dual` (default): warm dual simplex from the relaxation's
   *    optimal basis (one thread; 4 980 s on the daily weekly UC, CPLEX).
   *  - `primal`: warm primal simplex from the same basis.
   *  - `barrier`: cold parallel barrier + FORCED crossover (no basis
   *    needed); the crossover delivers the vertex.
   *  - `default`: the backend's choice, cold. */
  std::optional<LPAlgo> polish_algorithm {};
  /** @brief Wall-clock limit [s] of EACH elastic repair LP solve (dive and
   * `unserved_guard` repair).  Unset (default) ⇒ max(120, 2 × the LP
   * relaxation solve time), capped by the solve's `time_limit`: the elastic
   * LP is the relaxation's matrix with another objective, so a solve past
   * twice the relaxation time is stalled, and before this limit a stalled
   * one ran on the solve's whole `time_limit` (HiGHS, CEN PCP week: 3 h of
   * a 4 h budget).  > 0 ⇒ that limit (still capped by `time_limit`).
   * <= 0 ⇒ no own limit: the relaxation's `time_limit` (the behaviour
   * before this option).  A timed-out elastic LP ends the elastic rounds;
   * the repair sub-MIP still runs. */
  OptReal elastic_time_limit {};
  /** @brief How the elastic repair LP's moves become integer targets.
   *
   *  - unset / true (default): per commitment unit.  The status u is rounded
   *    (raised cells up, lowered cells down) and the startup / shutdown cells
   *    are derived from it, so the unit's targets satisfy its logic rows and
   *    the dive fixes the unit as a whole.  On the CEN PCP week (HiGHS) the
   *    per-cell rounding set a status and a shutdown of the same hour to 1;
   *    the dive undid three of 25 moves and a second round was needed.
   *  - false: per cell, each moved integer cell rounded on its own (the
   *    behaviour before 2026-12-21).
   *
   *  Integer cells outside commitment units are always rounded per cell. */
  OptBool repair_by_unit {};
  /** @brief Smallest elastic-LP move of an integer cell that counts as a
   *  move (absolute, in the cell's units).
   *
   * The elastic repair LP is solved by barrier without crossover, so every
   * integer cell carries the solver's residual: a cell the LP keeps at its
   * candidate comes back a few 1e-6 off it, and with a threshold of 1e-6
   * each such cell was rounded to the other integer.  On the CEN PCP week
   * (cuOpt, default barrier tolerances) the LP moved 18 cells by 1e-2 to
   * 2e-2 and left 4877 cells 1e-6 to 1e-5 off their candidate; the repair
   * rounded 3075 cells (4649 and 9986 in the next rounds) and never found a
   * feasible start, where HiGHS moved 23.  Moves at or below this value are
   * ignored; unset = 1e-4.  1e-6 restores the behaviour before 2026-12-21. */
  OptReal repair_move_tol {};

  void merge(MipStartDive&& opts)
  {
    merge_opt(enabled, opts.enabled);
    merge_opt(propagate, opts.propagate);
    merge_opt(verify, opts.verify);
    merge_opt(repair_rounds, opts.repair_rounds);
    merge_opt(sub_mip, opts.sub_mip);
    merge_opt(sub_mip_time_limit, opts.sub_mip_time_limit);
    merge_opt(penalty, opts.penalty);
    merge_opt(elastic_algorithm, opts.elastic_algorithm);
    merge_opt(verify_crossover, opts.verify_crossover);
    merge_opt(verify_unclear_retry, opts.verify_unclear_retry);
    merge_opt(verify_accept_tol, opts.verify_accept_tol);
    merge_opt(elastic_crossover, opts.elastic_crossover);
    merge_opt(polish_vertex, opts.polish_vertex);
    merge_opt(polish_algorithm, opts.polish_algorithm);
    merge_opt(elastic_time_limit, opts.elastic_time_limit);
    merge_opt(repair_by_unit, opts.repair_by_unit);
    merge_opt(repair_move_tol, opts.repair_move_tol);
    auto _ = std::move(opts);
  }
};

/// STAGE 3b: unserved-energy guard.
///
/// Rounding the relaxation can switch off units the relaxation needs, and a
/// start whose commitment is short of capacity is still FEASIBLE: the
/// shortfall lands on the demand-failure (unserved-load) variables.  Its
/// failure cost may be well inside the MIP gap, so the solver accepts that
/// incumbent at the root and the run reports load shedding (and VoLL prices)
/// that a feasible commitment avoids.
///
/// With the guard on, the generator runs with every penalised served-load
/// column floored at its LP-relaxation value (minus `tolerance`): the start
/// may not shed more than the relaxation does.  The dive's verify/repair (or,
/// for the legacy `warmstart` candidate, a fixed-LP check plus elastic
/// repair rounds) then turns units on until the commitment covers the load.
/// The floors are lifted again before injection, so the MIP itself is
/// unchanged.  When no such start is found the guard falls back to the
/// unguarded start (`drop_on_fail=false`, default) or injects nothing
/// (`drop_on_fail=true`).  Coupled loads (battery charge, pump) and demands
/// without a failure cost are never floored.  A `from_file` replay is never
/// guarded (the dump is the user's explicit start).
struct MipStartUnservedGuard
{
  /** @brief Master switch (default true).  false restores the earlier
   * behaviour: the start may shed load the relaxation serves. */
  OptBool enabled {};
  /** @brief When no start serving the relaxation's load is found: false
   * (default) injects the unguarded start, true injects nothing. */
  OptBool drop_on_fail {};
  /** @brief Shedding allowed above the relaxation's, per served-load column,
   * in raw LP units (default 1e-3, `mip_start_default_floor_tolerance`:
   * at 1e-6 the fixed floors left the verify LP no slack and the barrier
   * stalled on a feasible start). */
  OptReal tolerance {};
  /** @brief Elastic repair rounds of the `warmstart` guard (default 3). */
  OptInt repair_rounds {};
  /** @brief When no start serving the relaxation's load is found: true
   * always re-runs the whole start pipeline without the floors (the
   * behaviour before 2026-12-18).  false (default) re-runs it only when
   * the floors may have caused the failure: the guarded candidate feasible
   * without the floors is injected as a verified (possibly shedding)
   * start; an infeasible one is injected for backend repair, without a
   * rerun, when a dive without the floors reproduces the guarded first
   * dive (on the CEN PCP day the rerun repeated every repair round and the
   * sub-MIP row for row, 268 s for the same candidate). */
  OptBool rerun_unguarded {};

  void merge(MipStartUnservedGuard&& opts)
  {
    merge_opt(enabled, opts.enabled);
    merge_opt(drop_on_fail, opts.drop_on_fail);
    merge_opt(tolerance, opts.tolerance);
    merge_opt(repair_rounds, opts.repair_rounds);
    merge_opt(rerun_unguarded, opts.rerun_unguarded);
    auto _ = std::move(opts);
  }
};

/// Post-MIP unserved-energy check.
///
/// The start-side guard (`MipStartUnservedGuard`) only controls the injected
/// start; the solver's own heuristics can still find an incumbent that sheds
/// load, and a relative MIP gap accepts it whenever the shedding costs less
/// than the gap's absolute slack (`mip_gap × |objective|`).  On a weekly UC
/// with a 500 EUR/MWh VoLL a 1 % gap is ~1 MEUR, so several hundred MWh of
/// avoidable unserved energy fit inside it.
///
/// With the check on, every MIP solve that ends optimal (within its gap) is
/// measured: the unserved energy in excess of the LP relaxation (when the
/// MIP-start pipeline solved one; otherwise all unserved energy) and its
/// objective cost `C`.  When `C` could hide inside the gap, the MIP is
/// re-solved with the relative gap tightened to
/// `gap_fraction × C / |objective|` (the absolute gap, if set, to
/// `gap_fraction × C`) and the previous incumbent injected as the start, so
/// the result is within `gap_fraction × C` of the optimum: shedding that a
/// commitment avoids for less is removed.  Up to `max_rounds` re-solves;
/// unserved energy that remains is reported (a warning while the gap could
/// still hide it).  Shedding that costs more than the gap slack divided by
/// `gap_fraction` (genuine scarcity) never triggers a re-solve.  The MIP
/// itself is never modified.
struct MipUnservedCheck
{
  /** @brief Master switch (default true).  false restores the pre-check
   * behaviour: the MIP result is accepted as the solver returns it. */
  OptBool enabled {};
  /** @brief true (default) re-solves with a tightened gap; false only
   * reports (logs a warning) the unserved energy the gap accepted. */
  OptBool tighten {};
  /** @brief Maximum tightened re-solves (default 3). */
  OptInt max_rounds {};
  /** @brief Target absolute gap as a fraction of the unserved-energy cost
   * (default 0.5). */
  OptReal gap_fraction {};
  /** @brief Floor of the tightened relative gap (default 1e-6). */
  OptReal min_gap {};
  /** @brief Unserved energy below this many MWh is ignored (default 1e-3). */
  OptReal min_unserved {};
  /** @brief Shedding below the reference per served-load column, in raw LP
   * units, that is ignored (default 1e-6). */
  OptReal tolerance {};

  void merge(MipUnservedCheck&& opts)
  {
    merge_opt(enabled, opts.enabled);
    merge_opt(tighten, opts.tighten);
    merge_opt(max_rounds, opts.max_rounds);
    merge_opt(gap_fraction, opts.gap_fraction);
    merge_opt(min_gap, opts.min_gap);
    merge_opt(min_unserved, opts.min_unserved);
    merge_opt(tolerance, opts.tolerance);
    auto _ = std::move(opts);
  }
};

/// STAGE 5: inject the candidate as a backend MIP start.
struct MipStartInject
{
  /** @brief Backend effort for the injected start (default `repair` — the
   * rounded+repaired commitment is near-feasible but usually still nicks a few
   * Pmin/UC/reserve rows, so the solver's repair heuristic mends them and
   * lands the optimum at the root; `check_feasibility` only accepts an
   * already-feasible start). */
  std::optional<MipStartEffort> effort {};
  /** @brief Hand the relaxation's optimal basis to the MIP solve with the
   * start, so the relaxation bound is known before MIP presolve (HiGHS-dse
   * `mip_root_user_basis` = 1): a start within the MIP gap of it ends the
   * MIP at once, instead of after solving the relaxation again.
   * Unset = on for HiGHS (the backend it was measured on), off for the
   * others (CPLEX ignores a basis under its barrier root; not measured
   * there).  `true` forces it on any backend that accepts a basis; plain
   * HiGHS (no `mip_root_user_basis`) ignores the basis of a MIP. */
  OptBool root_basis {};

  /// Whether to hand the relaxation basis to the MIP on backend `solver`.
  [[nodiscard]] bool root_basis_for(std::string_view solver) const noexcept
  {
    return root_basis.value_or(solver == "highs");
  }

  void merge(MipStartInject&& opts)
  {
    merge_opt(effort, opts.effort);
    merge_opt(root_basis, opts.root_basis);
    auto _ = std::move(opts);
  }
};

/// Skip the MIP solve when the verified start is already proven within the
/// MIP gap by the LP relaxation bound.
///
/// The relaxation objective `z_LP` (Stage 0, solved to optimality before the
/// unserved-energy guard's floors) is a lower bound of the MIP; a VERIFIED
/// start (its fixed-integer LP solved to optimality) is an upper bound
/// `z_start`.  When `z_start − z_LP ≤ gap_factor · max(mip_gap · |z_start|,
/// mip_gap_abs)` the MIP solve can prove nothing the solver's own gap test
/// would not already accept: it would return the start as its incumbent
/// (a weekly PCP unit commitment: HiGHS 1,050 s, CPLEX 361 s of MIP, both
/// ending at the start).  The MIP is then skipped and the start's
/// fixed-integer LP is solved as the final LP (primal, objective and duals,
/// like the post-MIP polish); its cell is reported optimal.
struct MipStartSkipProven
{
  /** @brief Master switch (default true).  Needs `solver_options.mip_gap`
   * and / or `mip_gap_abs` set explicitly (a gap left to the solver's own
   * default or a solver parameter file is unknown here: no skip). */
  OptBool enabled {};
  /** @brief Safety factor on the MIP gap tolerance, in (0, 1] (default 0.5):
   * the start must be within this share of the gap the MIP would accept. */
  OptReal gap_factor {};

  /// Default of `enabled`.
  static constexpr DefaultRef<bool> default_enabled {
      "monolithic.mip-start.skip-proven",
      "enabled",
  };
  /// Default of `gap_factor`.
  static constexpr DefaultRef<double> default_gap_factor {
      "monolithic.mip-start.skip-proven",
      "gap-factor",
  };

  void merge(MipStartSkipProven&& opts)
  {
    merge_opt(enabled, opts.enabled);
    merge_opt(gap_factor, opts.gap_factor);
    auto _ = std::move(opts);
  }
};

/// Initial-MIP-solution (warm-start) configuration: a staged pipeline.
struct MipStartOptions
{
  /** @brief Master on/off switch for the warm-start pipeline.  Replaces the
   * legacy `method != none`.  When false the pipeline still runs Stage 0 iff
   * `relax.check` is true (diagnosis-only). Default false. */
  OptBool enabled {};
  /** @brief STAGE 0 — LP relaxation analysis & diagnosis. */
  MipStartRelax relax {};
  /** @brief STAGE 1 — round the relaxation's integer columns. */
  MipStartRound round {};
  /** @brief STAGE 2 — power-system domain commitment-repair rules. */
  MipStartDomainRules domain_rules {};
  /** @brief STAGES 1-3 — propagation dive + verify + repair (default). */
  MipStartDive dive {};
  /** @brief STAGE 4 (optional) — SCIP feasibility repair. */
  MipStartScipRepair scip_repair {};
  /** @brief STAGE 3b — keep the start from shedding load the relaxation
   * serves. */
  MipStartUnservedGuard unserved_guard {};
  /** @brief Post-MIP unserved-energy check: re-solve with a tighter gap when
   * the MIP gap hides avoidable load shedding.  Runs after every MIP
   * solve, with or without an injected start. */
  MipUnservedCheck unserved_check {};
  /** @brief STAGE 5 — inject the candidate as a backend MIP start. */
  MipStartInject inject {};
  /** @brief Optional path to an externally-computed start to REPLAY instead of
   * the round+rules candidate: a dump produced by a previous solve's
   * `dump_file`.  A complete dump (integers AND continuous) reconstructs a
   * consistent start — replaying an optimal dump is accepted verbatim under
   * `inject.effort=check_feasibility`.  Enables a cross-solver hand-off (e.g.
   * HiGHS dumps a feasible incumbent, cuOpt replays it as its start).  Pair
   * with `skip_relaxation` to inject without solving the throwaway Stage-0
   * relaxation. */
  OptName from_file {};
  /** @brief Optional path to DUMP this solve's COMPLETE solution to (every
   * column, integer and continuous), after the MIP solve completes.  A later
   * run replays it via `from_file`. */
  OptName dump_file {};
  /** @brief Optional path to an external commitment SEED — a CSV
   * `generator_uid,block_uid,u` and/or `commitment_uid,block_uid,u` consumed
   * by `SeedCommitmentRule` (registered FIRST in the domain pipeline).  A
   * generator row seeds the status of the commitment gating that generator; a
   * commitment row seeds that commitment's own integer status (for a
   * configuration commitment its y, never the member shares) and wins over a
   * generator row.  Both key columns may share one file (empty cell = the
   * other key).  Unmatched elements keep the rounded-relaxation value, a
   * seeded value never overrides a fixed column bound, and the standard rules
   * then repair v/w and run-lengths.  The generic loader — any strategy
   * (previous-day PLEXOS / gtopt, nearest-historical, ML predictor) simply
   * produces this CSV. */
  OptName seed_solution_file {};
  /** @brief Skip the Stage-0 LP relaxation solve when a `seed_solution_file`
   * fully specifies the integer commitment or a `from_file` dump is being
   * replayed.  The relaxation exists only to fill the rounded candidate; a
   * seed/dump overrides it, so the relaxation is a throwaway LP solve that
   * the MIP's own root then repeats.  With this set, the start is built
   * directly (seed: zero base + domain rules; file: the dumped complete
   * solution) and injected; the backend completes any missing continuous
   * dispatch as the single warm root LP (effort defaults to `solve_fixed` →
   * dual simplex off the fixed integers, no crossover). Default false. */
  OptBool skip_relaxation {};
  /** @brief Optional path to a cached ROOT LP basis (Experiment A).
   *
   * The full-model root LP relaxation is IDENTICAL across warm-start runs (the
   * integer MIP-start only feeds the incumbent heuristic, not the relaxation),
   * yet CPLEX recomputes a cold barrier+crossover on every run.  When set:
   *   - file MISSING → solve cold as usual, then capture the root LP basis
   *     (`get_basis`) and `save_basis` it here for later runs.
   *   - file PRESENT → `load_basis` and install it (`set_basis`, reconciled to
   *     current dims) before the MIP solve, switching the MIP root LP to primal
   *     simplex + Advance so CPLEX enters at the optimal vertex (≈0 simplex
   *     iterations), skipping the barrier.  Barrier (`LPMethod=4`) IGNORES an
   *     installed basis, so a loaded basis MUST force the root to primal
   *     simplex — done via `SolverOptions::advanced_basis` (which the CPLEX
   *     backend maps to `ADVIND=1` + primal `LPMethod`/`StartAlgorithm`).
   * Only honored by the CPLEX backend; other backends ignore it (no basis I/O
   * path).  Default unset (no caching; legacy behaviour). */
  OptName root_basis_cache_file {};
  /** @brief Re-save the basis after a solve that LOADED one (rolling use).
   *
   * Default false: a present cache file is only read, so every later run
   * starts from the FIRST run's basis.  `true`: the basis of every
   * successful solve overwrites the file, so a chain of runs of the same
   * LP structure (the windows of a rolling sub-hourly re-dispatch, where
   * only bounds / RHS / costs change) warm-starts each run from the
   * previous one.  CPLEX only, like the cache itself. */
  OptBool root_basis_cache_refresh {};
  /** @brief Simplex used on a loaded basis: `"primal"` (default) or
   * `"dual"`.
   *
   * `primal` suits the identical-LP use (the cached vertex is optimal).
   * When only the RHS / bounds changed since the basis was saved (the next
   * window of a rolling re-dispatch: new demand, ramp windows, initial
   * state) the old basis stays DUAL feasible, so `dual` re-optimises in a
   * few pivots — the aperture warm-start argument. */
  OptName root_basis_cache_algorithm {};
  /** @brief Skip the MIP when the verified start is proven within the gap
   * by the relaxation bound (see `MipStartSkipProven`). */
  MipStartSkipProven skip_proven {};
  /** @brief Warm-start the final fixed-integer LP from the verify LP's
   * optimal basis (default true).
   *
   * The dive's verify LP solves the start's fixed-integer LP to optimality.
   * When the final integer solution is the verified start (always under
   * `skip_proven`; after a MIP solve when its incumbent's integers equal the
   * start's), the post-MIP fixed-integer LP (polish / dual recovery) is that
   * same LP, except for the unserved-energy guard's floors, which the verify
   * ran under.  With this on, the verify basis — its nonbasic columns moved
   * to the bound their verify value sits at, so the lifted floors keep it
   * close to primal feasible — is installed and the LP is re-solved by
   * dual simplex in a few pivots instead of from scratch (a weekly PCP
   * unit commitment: HiGHS 142 s cold).  A failed warm solve falls back to
   * the cold one.
   * Needs a backend with basis I/O (CPLEX, HiGHS, CLP); no SOS2 sets. */
  OptBool reuse_verify_basis {};

  /** @brief Publish the verify LP's solution as the final one (default
   * true).
   *
   * When the final integer solution is the verified start, the final
   * fixed-integer LP differs from the verify LP only by the unserved-energy
   * guard's floors.  If the verify ended optimal and no floor carries a
   * multiplier (`detail::check_floor_multipliers`), its primal and duals are
   * optimal for the final LP too, and they are published without solving it
   * again.  Otherwise the LP is solved as without this option.  Only when
   * the final LP would give the same kind of duals: a verify without
   * crossover (interior duals) is reused only with
   * `solver_options.mip_polish_crossover = none`. */
  OptBool reuse_verify_solution {};

  /// Whether the verify LP's solution may be published as the final one.
  [[nodiscard]] bool reuse_verify_solution_enabled() const noexcept
  {
    return reuse_verify_solution.value_or(
        DefaultRef<bool> {"monolithic.mip-start", "reuse-verify-solution"});
  }

  /// Whether the final fixed-integer LP is warm-started from the verify basis.
  [[nodiscard]] bool reuse_verify_basis_enabled() const noexcept
  {
    return reuse_verify_basis.value_or(
        DefaultRef<bool> {"monolithic.mip-start", "reuse-verify-basis"});
  }

  /// True when the loaded basis is to be solved with the dual simplex.
  [[nodiscard]] bool root_basis_cache_dual() const noexcept
  {
    return root_basis_cache_algorithm.value_or(DefaultRef<std::string> {
               "monolithic.mip-start", "root-basis-cache-algorithm"})
        == "dual";
  }

  void merge(MipStartOptions&& opts)
  {
    merge_opt(enabled, opts.enabled);
    relax.merge(std::move(opts.relax));
    round.merge(std::move(opts.round));
    domain_rules.merge(std::move(opts.domain_rules));
    dive.merge(std::move(opts.dive));
    scip_repair.merge(std::move(opts.scip_repair));
    unserved_guard.merge(std::move(opts.unserved_guard));
    unserved_check.merge(std::move(opts.unserved_check));
    inject.merge(std::move(opts.inject));
    merge_opt(from_file, std::move(opts.from_file));
    merge_opt(dump_file, std::move(opts.dump_file));
    merge_opt(seed_solution_file, std::move(opts.seed_solution_file));
    merge_opt(skip_relaxation, opts.skip_relaxation);
    merge_opt(root_basis_cache_file, std::move(opts.root_basis_cache_file));
    merge_opt(root_basis_cache_refresh, opts.root_basis_cache_refresh);
    merge_opt(root_basis_cache_algorithm,
              std::move(opts.root_basis_cache_algorithm));
    skip_proven.merge(std::move(opts.skip_proven));
    merge_opt(reuse_verify_basis, opts.reuse_verify_basis);
    merge_opt(reuse_verify_solution, opts.reuse_verify_solution);

    auto _ = std::move(opts);
  }
};

// ─── MonolithicOptions struct ───────────────────────────────────────────────

/**
 * @brief Monolithic solver configuration parameters
 *
 * Groups monolithic-solver-specific options into a single sub-object for
 * clearer JSON organization.  All fields are optional — defaults are
 * applied via `PlanningOptionsLP`.
 */
struct MonolithicOptions
{
  /** @brief Solve mode: monolithic (default) or sequential */
  std::optional<SolveMode> solve_mode {};
  /** @brief CSV file with boundary (future-cost) cuts.
   *
   * When non-empty, the monolithic solver loads boundary cuts from this
   * file before solving.  The cuts approximate the expected future cost
   * beyond the planning horizon (analogous to SDDP boundary cuts).
   */
  /// DEPRECATED alias of `FutureCost::cuts_file` (honoured only for method =
  /// monolithic); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  OptName boundary_cuts_file {};
  /** @brief Boundary cuts load mode: noload, separated (default),
   * or combined */
  /// DEPRECATED alias of `FutureCost::mode` (honoured only for method =
  /// monolithic); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  std::optional<BoundaryCutsMode> boundary_cuts_mode {};
  /** @brief Terminal-α sharing for boundary cuts: per_scene (default),
   * shared, or multicut.
   *
   * Mirrors `SddpOptions::boundary_cut_sharing_mode`.  Under `multicut` the
   * terminal phase carries N α columns (varphi_0..N-1) and each scenario's
   * boundary cut is routed to its own varphi_s in every scene-LP. */
  /// DEPRECATED alias of `FutureCost::sharing` (honoured only for method =
  /// monolithic); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  std::optional<BoundaryCutSharingMode> boundary_cut_sharing_mode {};
  /** @brief Maximum iterations to load from boundary cuts file (0 = all) */
  /// DEPRECATED alias of `FutureCost::iteration_limit` (honoured only for
  /// method = monolithic); folded into the FutureCost element by
  /// `resolve_future_cost_aliases` and then cleared.
  OptInt boundary_max_iterations {};

  // ── LP solver options (per-method override) ────────────────────────────────
  /** @brief Optional LP solver configuration for monolithic.
   *
   * When set, these options are merged with (and override) the global
   * `Options::solver_options`.  Allows the monolithic solver to use a
   * different time limit or algorithm than SDDP.
   */
  std::optional<SolverOptions> solver_options {};

  // ── Initial-MIP-solution (warm-start) options ──────────────────────────────
  /** @brief Optional initial-MIP-solution generator configuration.
   *
   * When `mip_start.enabled` is true, the monolithic solver computes a starting
   * integer solution (relax → round → domain_rules → [scip_repair]) and injects
   * it into the backend before branch-and-cut (see `MipStartOptions`).
   */
  std::optional<MipStartOptions> mip_start {};

  void merge(MonolithicOptions&& opts)
  {
    merge_opt(solve_mode, opts.solve_mode);
    merge_opt(boundary_cuts_file, std::move(opts.boundary_cuts_file));
    merge_opt(boundary_cuts_mode, opts.boundary_cuts_mode);
    merge_opt(boundary_cut_sharing_mode, opts.boundary_cut_sharing_mode);
    merge_opt(boundary_max_iterations, opts.boundary_max_iterations);
    if (opts.mip_start.has_value()) {
      if (mip_start.has_value()) {
        mip_start->merge(std::move(*opts.mip_start));
      } else {
        mip_start = std::move(opts.mip_start);
      }
    }
    if (opts.solver_options.has_value()) {
      if (solver_options.has_value()) {
        solver_options->merge_pass(*opts.solver_options);
      } else {
        solver_options = opts.solver_options;
      }
    }

    auto _ = std::move(opts);
  }
};

}  // namespace gtopt
