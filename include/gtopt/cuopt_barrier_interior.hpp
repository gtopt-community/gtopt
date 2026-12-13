/**
 * @file      cuopt_barrier_interior.hpp
 * @brief     Warn that cuOpt's lone barrier returns the interior point.
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt 26.10.1's lone BARRIER method runs crossover (its log reaches the
 * vertex: "Primal push complete. Objective ...") but `cuOptSolve` returns
 * the barrier's INTERIOR iterate: primal, duals and
 * `cuOptGetObjectiveValue` all belong to the pre-crossover point, whose
 * objective is about 6e-7 relative off the vertex optimum (ieee_14b
 * 1.45 USD, ieee_9b 1.12 USD above HiGHS).  The C API has no
 * other solution field and no setting that returns the vertex, so the
 * plugin keeps the method and warns once.
 *
 * gtopt never picks lone barrier on its own: `algorithm = barrier` (and
 * `primal`) map to cuOpt's CONCURRENT, whose result is a vertex.  Only the
 * `GTOPT_CUOPT_METHOD=barrier` triage override reaches it.
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace gtopt
{

/// Environment override that forces cuOpt's method (plugin triage lever).
inline constexpr const char* k_cuopt_method_env = "GTOPT_CUOPT_METHOD";

/// True when a `GTOPT_CUOPT_METHOD` value selects cuOpt's lone barrier.
[[nodiscard]] constexpr bool cuopt_method_env_selects_barrier(
    std::string_view value) noexcept
{
  return value == "barrier";
}

/// The one-time warning for a lone-barrier cuOpt solve, or nullopt when
/// none applies: only lone barrier WITH crossover requested is affected
/// (without crossover the interior point is what the caller asked for).
[[nodiscard]] inline std::optional<std::string> cuopt_barrier_interior_warning(
    bool lone_barrier, bool crossover)
{
  if (!lone_barrier || !crossover) {
    return std::nullopt;
  }
  return std::string {
      "cuOpt: GTOPT_CUOPT_METHOD=barrier with crossover: cuOpt 26.10.1 "
      "returns the barrier INTERIOR point, not the crossover vertex "
      "(objective about 6e-7 relative off the optimum, interior duals); "
      "the default method (concurrent) returns the vertex "
      "(see the 1.4.0 CHANGELOG)",
  };
}

}  // namespace gtopt
