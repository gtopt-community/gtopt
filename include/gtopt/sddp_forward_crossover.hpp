// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      sddp_forward_crossover.hpp
 * @brief     Forward-pass crossover policy and the interior-dual cut guard
 * @date      2026-11-21
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The SDDP forward pass only needs a VERTEX solution (barrier crossover)
 * when something consumes it:
 *
 *  - plain Benders (no aperture set resolves): the cut is built from the
 *    forward duals, or, with `backward_resolve_target` (default), from
 *    the backward re-solve at the forward trial state — whose fallback
 *    is still the forward values, and whose trial states and upper
 *    bound are the forward solution: kept at the vertex (an interior
 * forward stalled a CPLEX cascade at a tight gap); or
 *  - its basis is captured to warm-start later solves
 *    (`basis_cross_mode` = warm / forward_to_backward / full_cross); or
 *  - `sddp_options.forward_crossover_with_simulation` (default `true`)
 *    and a simulation pass follows the training: the simulation crosses over
 *    (vertex output duals), so the training forward walks the same
 *    vertex trajectory.  On a degenerate phase the barrier centre and
 *    the crossover vertex are different optimal points; cuts built only
 *    around the centre can under-estimate the future cost at the vertex
 *    the simulation picks, and its upper bound overshoots the converged
 *    training bound (gtopt2sddp round trip: 875,234.83 vs 690,563.10
 * cost units, +26.7 %). `false` is opt-in: crossover
 *    is the expensive part of the forward solve, but on hydro_thermal_eflow
 *    fixed_soft the interior forward left an 18.06 % gap vs 13.01 %.
 *
 * Otherwise (aperture cuts, basis_cross_mode = off / backward_to_forward)
 * the training forward solve is barrier WITHOUT crossover.  An explicit
 * non-`auto` `forward_solver_options.crossover` always wins; simplex algorithms
 * are left untouched (they already end on a vertex).
 *
 * Cuts built from interior (non-crossed-over) forward data — the aperture
 * bcut fallback, or the plain path under an explicit `crossover = none` —
 * have their intercept lowered by the barrier's relative optimality
 * tolerance, so primal–dual gap noise can never lift the lower bound
 * above the upper bound.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// Relative intercept shift applied to cuts built from interior
/// (barrier, no crossover) forward data: the default barrier relative
/// optimality gap of the supported backends (CPLEX / HiGHS: 1e-8).
inline constexpr double interior_cut_rel_gap = 1e-8;

/// True when @p opts solves an LP by barrier (or the solver default /
/// automatic choice, which may pick barrier on these LPs) without
/// crossover — the solution and its duals are an interior point, not a
/// vertex.
[[nodiscard]] constexpr bool is_interior_solve(
    const SolverOptions& opts) noexcept
{
  return opts.crossover == CrossoverMode::none
      && may_run_barrier(opts.algorithm);
}

/// True when @p mode captures the forward solve's basis for later reuse.
[[nodiscard]] constexpr bool forward_basis_needed(BasisCrossMode mode) noexcept
{
  return mode == BasisCrossMode::warm
      || mode == BasisCrossMode::forward_to_backward
      || mode == BasisCrossMode::full_cross;
}

/// Resolve the forward-pass solver options (see the file comment).
///
/// @param fwd               forward options (explicit or the base LP ones)
/// @param explicit_options  `forward_solver_options` was given
/// @param duals_feed_cuts   plain Benders: no aperture set resolves
/// @param basis_mode        effective `basis_cross_mode`
/// @param simulation_pass   a (vertex) simulation pass follows training AND
///                          `forward_crossover_with_simulation` is on
[[nodiscard]] constexpr SolverOptions resolve_forward_solver_options(
    SolverOptions fwd,
    bool explicit_options,
    bool duals_feed_cuts,
    BasisCrossMode basis_mode,
    bool simulation_pass) noexcept
{
  if (!may_run_barrier(fwd.algorithm)) {
    return fwd;  // simplex ends on a vertex anyway
  }
  if (explicit_options && fwd.crossover != CrossoverMode::automatic) {
    return fwd;  // explicit primal / dual / none
  }
  const bool vertex =
      duals_feed_cuts || forward_basis_needed(basis_mode) || simulation_pass;
  fwd.crossover = vertex ? CrossoverMode::automatic : CrossoverMode::none;
  return fwd;
}

/// Why `resolve_forward_solver_options` chose the forward crossover it
/// did (same arguments, @p resolved = its result) — for the once-per-run
/// info line.
[[nodiscard]] constexpr std::string_view forward_crossover_reason(
    const SolverOptions& resolved,
    bool explicit_options,
    bool duals_feed_cuts,
    BasisCrossMode basis_mode,
    bool simulation_pass) noexcept
{
  if (!may_run_barrier(resolved.algorithm)) {
    return "simplex forward, a vertex anyway";
  }
  const bool vertex_needed =
      duals_feed_cuts || forward_basis_needed(basis_mode) || simulation_pass;
  if (explicit_options
      && (resolved.crossover == CrossoverMode::primal
          || resolved.crossover == CrossoverMode::dual
          || (resolved.crossover == CrossoverMode::none && vertex_needed)))
  {
    return "explicit forward_solver_options.crossover";
  }
  if (duals_feed_cuts) {
    return "forward crossover on: plain Benders, no apertures";
  }
  if (forward_basis_needed(basis_mode)) {
    return "forward crossover on: forward basis capture (basis_cross_mode)";
  }
  if (simulation_pass) {
    return "forward crossover on: forward_crossover_with_simulation";
  }
  return "forward crossover off: nothing consumes the forward vertex";
}

/// Dual infeasibility of an LP solution (minimisation, solver space):
/// reduced-cost sign violations on one-sided / free columns and dual
/// sign violations on one-sided rows (|bound| ≥ @p inf is infinite).
/// `weighted` = Σ_j violation_j · max(1, |x_j|) over the columns — the
/// first-order error a cut inherits at the trial point.
struct DualInfeasibility
{
  double max_col {0.0};
  double max_row {0.0};
  double weighted {0.0};
};

[[nodiscard]] inline DualInfeasibility dual_infeasibility(
    std::span<const double> col_low,
    std::span<const double> col_upp,
    std::span<const double> reduced_cost,
    std::span<const double> col_sol,
    std::span<const double> row_low,
    std::span<const double> row_upp,
    std::span<const double> row_dual,
    double inf) noexcept
{
  DualInfeasibility out;
  const auto finite = [inf](double v) { return std::abs(v) < inf; };
  const auto nc = std::min(
      {col_low.size(), col_upp.size(), reduced_cost.size(), col_sol.size()});
  for (std::size_t j = 0; j < nc; ++j) {
    const bool lo = finite(col_low[j]);
    const bool up = finite(col_upp[j]);
    const double d = reduced_cost[j];
    double viol = 0.0;
    if (lo && !up) {
      viol = std::max(0.0, -d);
    } else if (!lo && up) {
      viol = std::max(0.0, d);
    } else if (!lo && !up) {
      viol = std::abs(d);
    }
    out.max_col = std::max(out.max_col, viol);
    out.weighted += viol * std::max(1.0, std::abs(col_sol[j]));
  }
  const auto nr = std::min({row_low.size(), row_upp.size(), row_dual.size()});
  for (std::size_t i = 0; i < nr; ++i) {
    const bool lo = finite(row_low[i]);
    const bool up = finite(row_upp[i]);
    const double y = row_dual[i];
    double viol = 0.0;
    if (lo && !up) {
      viol = std::max(0.0, -y);
    } else if (!lo && up) {
      viol = std::max(0.0, y);
    }
    out.max_row = std::max(out.max_row, viol);
  }
  return out;
}

/// Cut intercept from forward data: lowered by `interior_cut_rel_gap ·
/// max(1, |z|)` when the data come from an interior solve.
[[nodiscard]] inline double guarded_cut_intercept(double z,
                                                  bool interior) noexcept
{
  if (!interior) {
    return z;
  }
  return z - (interior_cut_rel_gap * std::max(1.0, std::abs(z)));
}

/// What `lower_bound_mode = best` may remember of one master value.
///
/// The running maximum must hold lower bounds only:
///   * a non-finite value is not remembered;
///   * @p bootstrap_unproven — the first phase has no optimality cut yet
///     (its α is still pinned at the bootstrap value 0) and the future
///     cost is not proven non-negative: the master value can be ABOVE the
///     optimum (negative cost-to-go), so it is not remembered;
///   * @p interior — the value is the primal value of an interior point
///     (barrier, crossover none), above the LP optimum by the barrier
///     gap: it is remembered lowered by `interior_cut_rel_gap`.
[[nodiscard]] inline std::optional<double> remembered_lower_bound(
    double raw, bool interior, bool bootstrap_unproven) noexcept
{
  if (!std::isfinite(raw) || bootstrap_unproven) {
    return std::nullopt;
  }
  return guarded_cut_intercept(raw, interior);
}

/// Solver options of a forward solve whose seed basis was installed
/// (`basis_cross_mode` warm / backward_to_forward / full_cross).
///
/// - `ForwardParamProfile::main` (default): the method and parameters come
///   from the main `param_file` plus the typed forward options; no
///   `advanced_basis`, so the warm-start sibling is not read, and
///   presolve-off is not forced.  One exception: a method left to the
///   solver (`default_algo`) with no `param_file` to choose it becomes dual
///   simplex, the method that reads the installed seed.  The solver's own
///   choice is not a single simplex everywhere: CPLEX automatic with more
///   than one thread is the CONCURRENT optimizer (dual, primal and barrier
///   race; see `plp2gtopt/solvers/cplex.prm`), and in the opportunistic
///   parallel mode gtopt sets by default the winner depends on the machine
///   load.  The vertex is the same, but the objective and the basis handed
///   to the next solve move by a few ulps from run to run, and with them
///   the UB of a synchronous run (gtopt 1.5.0 gate: `solution cache
///   storage - SDDP identical across storages` with GTOPT_TEST_THREADS=2,
///   once the per-phase wetness index made the backward seed the wettest
///   aperture's basis, a few pivots away from the forward optimum).  A
///   `param_file` keeps its method.
/// - `ForwardParamProfile::warm`: the warm re-solve profile —
///   `advanced_basis` + dual simplex + presolve off (+ the warm sibling in
///   the backend).
[[nodiscard]] constexpr SolverOptions seeded_forward_options(
    SolverOptions pass_opts, ForwardParamProfile profile) noexcept
{
  if (profile == ForwardParamProfile::warm) {
    pass_opts.advanced_basis = true;
    pass_opts.algorithm = LPAlgo::dual;
    pass_opts.presolve = false;
  } else if (pass_opts.algorithm == LPAlgo::default_algo
             && (!pass_opts.param_file.has_value()
                 || pass_opts.param_file->empty()))
  {
    pass_opts.algorithm = LPAlgo::dual;
  }
  return pass_opts;
}

/// Whether a forward solve with @p seeded_opts (what
/// `seeded_forward_options` returns) starts from an installed seed basis.
/// A simplex start reads it — primal, dual, or the solver's own choice
/// (HiGHS `choose` and CPLEX automatic pick the simplex when a basis is
/// resident); a barrier solve never does: HiGHS clears the basis for
/// `solver = ipm`, CPLEX / Gurobi barrier ignore it (internal #1108).
[[nodiscard]] constexpr bool forward_seed_usable(
    const SolverOptions& seeded_opts) noexcept
{
  return seeded_opts.advanced_basis || seeded_opts.algorithm != LPAlgo::barrier;
}

/// Whether `basis_cross_mode` installs seed bases in the forward pass
/// (warm: the previous forward basis; backward_to_forward / full_cross:
/// the backward basis).
[[nodiscard]] constexpr bool basis_cross_mode_seeds_forward(
    BasisCrossMode mode) noexcept
{
  return mode == BasisCrossMode::warm
      || mode == BasisCrossMode::backward_to_forward
      || mode == BasisCrossMode::full_cross;
}

/// Whether an UNSET `basis_cross_mode` resolves to `full_cross` for the
/// LP backend @p solver (`build_sddp_options`).  The two backends with
/// basis save/restore, HiGHS (issue #1076) and CPLEX (2026-12-19), both
/// solve a seeded forward faster than a cold barrier + crossover one,
/// with the same bounds; every other backend keeps `off` (it would ignore
/// the seed anyway).  An explicit value, even `off`, always wins.
[[nodiscard]] constexpr bool solver_defaults_to_full_cross(
    std::string_view solver) noexcept
{
  return solver == "highs" || solver == "cplex";
}

/// True when the forward pass installs seed bases that the forward
/// method can never use (internal #1108): `basis_cross_mode` seeds the
/// forward, `forward_param_profile = main` keeps the pass method, and
/// that method is barrier (the SDDP pass default), with no
/// `algorithm_switch_iteration` moving the forward to a simplex later.
/// The seeds are then dead weight; the SDDP solve warns about it.
[[nodiscard]] constexpr bool forward_seeds_ignored(
    BasisCrossMode mode,
    const SolverOptions& fwd_pass_opts,
    ForwardParamProfile profile,
    int algorithm_switch_iteration) noexcept
{
  return basis_cross_mode_seeds_forward(mode) && algorithm_switch_iteration <= 0
      && !forward_seed_usable(seeded_forward_options(fwd_pass_opts, profile));
}

/// Whether `forward_seeds_ignored` deserves a WARN (true) or only an INFO
/// line: under `full_cross` the forward seeds are one half of the mode —
/// the backward / aperture solves still read their seeds — and full_cross
/// with a barrier forward is the default configuration (HiGHS defaults),
/// so the dead forward half is a note, not a misconfiguration.  `warm` and
/// `backward_to_forward` seed ONLY the forward pass: ignored seeds there
/// mean the whole mode does nothing, which warns.
[[nodiscard]] constexpr bool forward_seeds_ignored_warns(
    BasisCrossMode mode) noexcept
{
  return mode != BasisCrossMode::full_cross;
}

// ─── Warm forward guard (`forward_warm_fallback_ratio`) ────────────────────
//
// A warm forward solve (seed basis + dual simplex) pays off when the
// incoming state and the new cuts move the optimum a little; after a
// large state change the dual simplex can need more pivots than a cold
// barrier + crossover.  The guard compares, per (scene, phase) cell, the
// wall time of each warm forward solve with the cell's last COLD forward
// solve; after `kForwardWarmGuardPatience` consecutive warm solves slower
// than `ratio` x cold, the cell's next forward solve is cold (no seed),
// which also re-captures a fresh basis and a fresh cold reference.  One
// slow warm solve (e.g. the second iteration, where the trial states
// still move a lot) never triggers it.

/// Consecutive slow warm solves that make the next forward solve cold.
inline constexpr int kForwardWarmGuardPatience = 2;

/// Per-cell state of the warm forward guard (lives in `PhaseStateInfo`,
/// i.e. survives a low_memory backend release / reload like the bases).
struct ForwardWarmGuard
{
  /// Wall seconds of the cell's last cold forward solve (< 0: none yet).
  double cold_solve_s {-1.0};
  /// Consecutive warm solves slower than `ratio` x `cold_solve_s`.
  int slow_warm_streak {0};
  /// The next forward solve of the cell skips the seed (cold solve).
  bool force_cold_next {false};
  /// Cold solves the guard forced (reporting).
  int forced_cold_count {0};
};

/// Whether the guard lets the next forward solve install its seed.
[[nodiscard]] constexpr bool forward_warm_guard_allows_seed(
    const ForwardWarmGuard& guard) noexcept
{
  return !guard.force_cold_next;
}

/// Record one forward solve of the cell.
///
/// @param guard    the cell's guard (updated in place)
/// @param warm     the solve started from an installed seed basis with a
///                 simplex method (`forward_seed_usable`)
/// @param solve_s  its wall seconds (all fallback attempts included)
/// @param ratio    `forward_warm_fallback_ratio` (<= 0: guard off; the
///                 cold reference is still recorded)
///
/// Returns true when this solve armed a forced cold solve.
constexpr bool forward_warm_guard_note(ForwardWarmGuard& guard,
                                       bool warm,
                                       double solve_s,
                                       double ratio) noexcept
{
  if (!warm) {
    if (guard.force_cold_next) {
      ++guard.forced_cold_count;
    }
    guard.cold_solve_s = solve_s;
    guard.slow_warm_streak = 0;
    guard.force_cold_next = false;
    return false;
  }
  if (ratio <= 0.0 || guard.cold_solve_s <= 0.0) {
    guard.slow_warm_streak = 0;
    return false;
  }
  if (solve_s > ratio * guard.cold_solve_s) {
    ++guard.slow_warm_streak;
  } else {
    guard.slow_warm_streak = 0;
  }
  if (guard.slow_warm_streak >= kForwardWarmGuardPatience) {
    guard.slow_warm_streak = 0;
    guard.force_cold_next = true;
    return true;
  }
  return false;
}

}  // namespace gtopt
