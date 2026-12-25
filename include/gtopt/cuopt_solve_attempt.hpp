/**
 * @file      cuopt_solve_attempt.hpp
 * @brief     cuOpt per-attempt policy: method override, log file, status name
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LinearInterface` retries a non-optimal solve with other algorithms (the
 * fallback cycle) and tags each retry with
 * `SolverOptions::fallback_attempt` (0 = first attempt, k = k-th retry).
 * The cuOpt plugin uses the tag for two things:
 *
 *  - `GTOPT_CUOPT_METHOD` (triage override, e.g. `pdlp`) and a `method`
 *    line of the cuOpt tuning file replace the method of the FIRST attempt
 *    only.  Before, they replaced every attempt, so the barrier /
 *    dual-simplex fallbacks re-ran PDLP.
 *  - Each attempt writes its own log: `<stem>.log` for the first,
 *    `<stem>.fallback<k>.log` for the k-th retry.  cuOpt truncates its
 *    `log_file` on every solve, so the retry's log used to replace the
 *    log of the failure it retried.
 *
 * `cuopt_termination_name` names cuOpt's termination codes for
 * `SolverBackend::raw_status` (status lines of the fallback cycle and the
 * MIP-start failure message).
 *
 * Header-only and free of cuOpt headers (the plugin static_asserts the
 * codes against constants.h), so the policy is unit-tested on any host.
 */

#pragma once

#include <algorithm>
#include <format>
#include <string>
#include <string_view>

#include <gtopt/cuopt_pdlp_scaling.hpp>

namespace gtopt
{

/// The cuOpt method of attempt @p fallback_attempt: the `GTOPT_CUOPT_METHOD`
/// override @p env applies to the first attempt (0) only; a fallback retry
/// keeps @p method, the method mapped from the retry's own algorithm.
[[nodiscard]] constexpr int cuopt_method_for_attempt(
    int method, std::string_view env, int fallback_attempt) noexcept
{
  return fallback_attempt > 0 ? method : cuopt_method_with_env(method, env);
}

/// Drop the tuning-file `method` pairs from @p pairs on a fallback retry
/// (@p fallback_attempt > 0), so the retry runs the method of its own
/// algorithm.  @return true when a pair was dropped.
inline bool cuopt_drop_cfg_method_on_fallback(SolverCfgPairs& pairs,
                                              int fallback_attempt)
{
  if (fallback_attempt <= 0) {
    return false;
  }
  return std::erase_if(pairs,
                       [](const auto& kv)
                       { return kv.first == k_cuopt_method_key; })
      > 0;
}

/// cuOpt log file of attempt @p fallback_attempt for the log stem @p stem
/// (`set_log_filename`'s argument, without extension): `<stem>.log` for
/// the first attempt, `<stem>.fallback<k>.log` for the k-th retry.
[[nodiscard]] inline std::string cuopt_attempt_log_path(std::string_view stem,
                                                        int fallback_attempt)
{
  if (fallback_attempt <= 0) {
    return std::format("{}.log", stem);
  }
  return std::format("{}.fallback{}.log", stem, fallback_attempt);
}

/// Name of the cuOpt termination status @p code
/// (`CUOPT_TERMINATION_STATUS_*`, cuOpt 26.x constants.h).
[[nodiscard]] constexpr std::string_view cuopt_termination_name(
    int code) noexcept
{
  switch (code) {
    case 0:
      return "no termination";
    case 1:
      return "optimal";
    case 2:
      return "infeasible";
    case 3:
      return "unbounded";
    case 4:
      return "iteration limit";
    case 5:
      return "time limit";
    case 6:
      return "numerical error";
    case 7:
      return "primal feasible";
    case 8:
      return "feasible found";
    case 9:
      return "concurrent limit";
    case 10:
      return "work limit";
    case 11:
      return "unbounded or infeasible";
    case 12:
      return "interrupted";
    default:
      return "unknown";
  }
}

}  // namespace gtopt
