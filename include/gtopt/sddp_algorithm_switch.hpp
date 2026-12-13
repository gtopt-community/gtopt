/**
 * @file      sddp_algorithm_switch.hpp
 * @brief     Mixed LP algorithm schedule of an SDDP run (barrier first,
 *            then a warm-started simplex)
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `sddp_options.algorithm_switch_iteration = N > 0`: the first `N`
 * training iterations of a run (of a cascade level: the count restarts at
 * every level) solve with the configured forward / backward algorithms;
 * from iteration `N` on both passes solve with `algorithm_after_switch`
 * (default dual simplex) and `advanced_basis` on, warm-started from the
 * bases saved per (scene, phase) cell.  Barrier wins while the cuts still
 * move the solution a lot; once the policy settles, a dual simplex started
 * from the previous iteration's basis needs few pivots.
 *
 * Bases are saved only under a non-`off` `basis_cross_mode`.  With the
 * configured mode `off`, the run uses `full_cross` from the SEED iteration
 * (`N - 1`, the last one with the configured algorithms) on, and the seed
 * iteration crosses over when its solve would stay interior, so the first
 * post-switch solves start from a vertex basis.  A basis that cannot be
 * installed only costs pivots: a seed basis never changes an optimum.
 *
 * Pure functions, unit-tested in test_sddp_algorithm_switch.cpp.
 */

#pragma once

#include <cstdint>

#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_enums.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// Where an iteration sits in the mixed algorithm schedule.
enum class AlgorithmSwitchStage : uint8_t
{
  before = 0,  ///< configured algorithms (also: schedule off)
  seed = 1,  ///< last pre-switch iteration: configured algorithms, vertex
             ///< solution and bases saved for the switch
  after = 2,  ///< `algorithm_after_switch` + advanced basis
};

/// Stage of the iteration @p relative_iteration (0-based, counted from
/// the run's / cascade level's first iteration) under
/// `algorithm_switch_iteration = @p switch_iteration` (<= 0: off).
[[nodiscard]] constexpr auto algorithm_switch_stage(
    int switch_iteration, long long relative_iteration) noexcept
    -> AlgorithmSwitchStage
{
  if (switch_iteration <= 0) {
    return AlgorithmSwitchStage::before;
  }
  if (relative_iteration >= switch_iteration) {
    return AlgorithmSwitchStage::after;
  }
  if (relative_iteration == switch_iteration - 1) {
    return AlgorithmSwitchStage::seed;
  }
  return AlgorithmSwitchStage::before;
}

/// Solver options of one pass at @p stage, from the pass's configured
/// options @p base.
///   * before: @p base unchanged.
///   * seed: @p base, crossed over (`crossover = automatic`) when it
///     would stay interior (barrier without crossover), so the saved
///     basis is a vertex basis.
///   * after: `algorithm = @p after_algo`, `advanced_basis = true`; the
///     other fields (tolerances, presolve, threads, ...) stay.
[[nodiscard]] constexpr auto switched_pass_options(SolverOptions base,
                                                   AlgorithmSwitchStage stage,
                                                   LPAlgo after_algo) noexcept
    -> SolverOptions
{
  switch (stage) {
    case AlgorithmSwitchStage::before:
      break;
    case AlgorithmSwitchStage::seed:
      if (base.crossover == CrossoverMode::none
          && (base.algorithm == LPAlgo::barrier
              || base.algorithm == LPAlgo::default_algo))
      {
        base.crossover = CrossoverMode::automatic;
      }
      break;
    case AlgorithmSwitchStage::after:
      base.algorithm = after_algo;
      base.advanced_basis = true;
      break;
  }
  return base;
}

/// Basis reuse mode at @p stage: the configured @p mode, except that a
/// configured `off` becomes `full_cross` from the seed iteration on (the
/// switched simplex needs saved per-cell bases to warm-start from).
[[nodiscard]] constexpr auto switched_basis_cross_mode(
    BasisCrossMode mode, AlgorithmSwitchStage stage) noexcept -> BasisCrossMode
{
  if (stage != AlgorithmSwitchStage::before && mode == BasisCrossMode::off) {
    return BasisCrossMode::full_cross;
  }
  return mode;
}

}  // namespace gtopt
