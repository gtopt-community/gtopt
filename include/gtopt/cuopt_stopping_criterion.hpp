/**
 * @file      cuopt_stopping_criterion.hpp
 * @brief     Whether an "Optimal" cuOpt LP met the requested tolerances
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt's barrier also returns Optimal for a point that only meets its
 * default precision or its relaxed tolerances.  The gtopt cuOpt fork
 * (26.10.1-plx.2 on) says which in the integer solution attribute 311, and
 * gives the measured relative objective gap in the float attribute 312.
 *
 * The two getters (`cuOptGetSolutionIntAttribute`, `...FloatAttribute`) are
 * in the original 26.10.1 too, but it does not know these numbers and
 * returns CUOPT_INVALID_ARGUMENT: the answer is then unknown, never "met".
 * Attribute 302 (LP_GAP) is no substitute: it is 0 for every barrier
 * solution.
 *
 * Header-only and free of cuOpt headers, so the mapping is unit-tested on
 * any host; the plugin static_asserts the numbers when its header has them.
 */

#pragma once

#include <format>
#include <optional>
#include <string>

namespace gtopt
{

/// `CUOPT_SOLUTION_ATTR_LP_STOPPING_CRITERION` (int).
inline constexpr int k_cuopt_attr_lp_stopping_criterion = 311;
/// `CUOPT_SOLUTION_ATTR_LP_RELATIVE_OBJECTIVE_GAP` (float); an error for a
/// vertex, whose gap is not measured.
inline constexpr int k_cuopt_attr_lp_relative_objective_gap = 312;

/// `CUOPT_LP_STOPPING_CRITERION_*`: what the returned LP point meets.
inline constexpr int k_cuopt_criterion_not_reported = 0;
inline constexpr int k_cuopt_criterion_requested = 1;
/// Barrier: its default precision, not the tighter one requested.
inline constexpr int k_cuopt_criterion_default = 2;
/// Barrier: its relaxed tolerances only.
inline constexpr int k_cuopt_criterion_relaxed = 3;
/// Optimal basis, of a simplex method or a crossover.
inline constexpr int k_cuopt_criterion_vertex = 4;

/// Default of the barrier's relative primal, dual and complementarity
/// tolerances.
inline constexpr double k_cuopt_barrier_default_tolerance = 1e-8;

/// The settings of a solve that decide the precision its barrier is asked
/// for, read back from cuOpt; empty: cuOpt does not know the parameter.
struct CuOptBarrierTolerances
{
  std::optional<double> feasibility {};  ///< barrier_feasibility_tolerance
  std::optional<double> complementarity {};
  /// barrier_objective_gap_tolerance: > 0 the gap asked for, 0 the
  /// `relative_gap_tolerance` of the solve, < 0 no gap is checked.
  std::optional<double> objective_gap {};
};

/// Whether the barrier was asked for more than its default precision on an
/// LP: a tolerance below the default, or an objective gap, which the
/// default precision of an LP does not include.  Empty when a setting is
/// unknown and the others do not decide.
[[nodiscard]] constexpr std::optional<bool> cuopt_asked_beyond_default(
    const CuOptBarrierTolerances& asked) noexcept
{
  constexpr double standard = k_cuopt_barrier_default_tolerance;
  if (asked.feasibility.value_or(standard) < standard
      || asked.complementarity.value_or(standard) < standard
      || asked.objective_gap.value_or(-1.0) >= 0.0)
  {
    return true;
  }
  if (!asked.feasibility || !asked.complementarity || !asked.objective_gap) {
    return std::nullopt;
  }
  return false;
}

/// `SolverBackend::accepted_relaxed_tolerance` of an Optimal LP.
/// @param criterion      attribute 311; empty when it could not be read
/// @param beyond_default `cuopt_asked_beyond_default` of the solve
[[nodiscard]] constexpr std::optional<bool> cuopt_accepted_relaxed_tolerance(
    std::optional<int> criterion, std::optional<bool> beyond_default) noexcept
{
  switch (criterion.value_or(k_cuopt_criterion_not_reported)) {
    case k_cuopt_criterion_requested:
    case k_cuopt_criterion_vertex:
      return false;
    case k_cuopt_criterion_relaxed:
      return true;
    case k_cuopt_criterion_default:
      // Without a tighter request cuOpt reports `requested`, so anything
      // but true contradicts the settings: unknown.
      return beyond_default.value_or(false) ? std::optional {true}
                                            : std::nullopt;
    default:
      return std::nullopt;
  }
}

/// The warning logged once per process for `k_cuopt_criterion_relaxed`.
/// @param relative_gap  attribute 312; empty when not measured
[[nodiscard]] inline std::string cuopt_relaxed_end_warning(
    std::optional<double> relative_gap)
{
  return std::format(
      "cuOpt: the barrier reported Optimal for an LP that only met its "
      "relaxed tolerances (relative objective gap {}): the duals, and SDDP "
      "cuts built from them, are less precise.  Logged once per process",
      relative_gap.has_value() ? std::format("{:.1e}", *relative_gap)
                               : std::string {"not reported"});
}

}  // namespace gtopt
