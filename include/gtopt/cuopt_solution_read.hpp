/**
 * @file      cuopt_solution_read.hpp
 * @brief     Which cuOpt termination statuses carry readable solution vectors
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt 26.10.1 can return a solution object whose device buffers are not
 * valid: after "Crossover status: A numerical error was encountered"
 * (termination NUMERICAL_ERROR), `cuOptGetDualSolution` issues a
 * `cuMemcpyAsync` from an invalid device pointer and the process dies with
 * SIGSEGV inside libcuda (seen on a 1-day PCP LP after a
 * PDLP time limit and the re-solve with looser tolerances).  The plugin
 * therefore reads the primal / dual / reduced-cost vectors only when the
 * termination status says a solution exists.  A NUMERICAL_ERROR or
 * NO_TERMINATION result keeps empty vectors, exactly like a failed
 * `cuOptSolve`, and the status still routes the fallback chain.
 *
 * The vector getters themselves copy as many entries as cuOpt's solution
 * holds, not as many as the model has: PDLP + crossover returns x and z with
 * one extra entry per row (the crossover's slack columns), so a buffer of n
 * columns is overrun by m doubles (heap corruption on every PDLP + crossover
 * solve, the root of #1097's crashes).  cuopt_read_vector() reads
 * through an n + m buffer and keeps n.
 *
 * Header-only and free of cuOpt headers (the plugin static_asserts that the
 * codes below match cuOpt's `constants.h`), so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <cstddef>
#include <utility>
#include <vector>

namespace gtopt
{

/// cuOpt `CUOPT_TERMINATION_STATUS_NO_TERMINATION`.
inline constexpr int k_cuopt_term_no_termination = 0;
/// cuOpt `CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR`.
inline constexpr int k_cuopt_term_numerical_error = 6;

/// True when a cuOpt solution with termination status @p termination may be
/// read through the vector getters (`cuOptGetPrimalSolution`,
/// `cuOptGetDualSolution`, `cuOptGetReducedCosts`).  False for
/// NUMERICAL_ERROR (invalid device buffers) and
/// NO_TERMINATION (no solve result at all).  Every other status (optimal,
/// limits, feasible-found, infeasible / unbounded) keeps the previous
/// behaviour and is read.
[[nodiscard]] constexpr bool cuopt_termination_has_readable_solution(
    int termination) noexcept
{
  return termination != k_cuopt_term_numerical_error
      && termination != k_cuopt_term_no_termination;
}

/// Reads a cuOpt solution vector of @p n model entries through @p getter
/// (`getter(double* dst)` returning the C-API status, e.g. a lambda around
/// `cuOptGetPrimalSolution`).  The buffer handed to the getter holds
/// n + @p extra entries (pass m, the row count, for the primal and the
/// reduced costs: PDLP + crossover writes n + m of them); @p out keeps the
/// first n.  Returns the getter's status.
template<class Getter>
[[nodiscard]] auto cuopt_read_vector(std::vector<double>& out,
                                     std::size_t n,
                                     std::size_t extra,
                                     Getter&& getter)
{
  out.assign(n + extra, 0.0);
  const auto status = std::forward<Getter>(getter)(out.data());
  out.resize(n);
  return status;
}

}  // namespace gtopt
