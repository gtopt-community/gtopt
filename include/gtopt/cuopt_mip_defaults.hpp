/**
 * @file      cuopt_mip_defaults.hpp
 * @brief     Built-in cuOpt MIP parameter defaults (knapsack cuts off).
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt 26.10.1 MIP: knapsack cuts combined with MIR or flow-cover cuts
 * produce an INVALID dual bound, so cuOpt reports "Optimal" at a worse
 * objective (reducer min899: 1447.05 instead of 1430.723) and can hang
 * after "Bound strengthening detected infeasibility".
 * `mip_knapsack_cuts = 0` restores a valid bound, so the plugin sets it for
 * every MIP solve (LP solves are not affected).
 *
 * The default is inserted BEFORE the user's tuning-file pairs
 * (`cuopt.cfg` / `cuopt.prm`), which the plugin applies in order through
 * `cuOptSetParameter`: an explicit `mip_knapsack_cuts` in the file is
 * applied after it and wins.
 *
 * The plugin has no shipped defaults file (its tuning file is the
 * user/case one), so this default is hard-coded here, next to the policy
 * that applies it.
 *
 * A file that leaves knapsack cuts on leaves the invalid bound too, so the
 * plugin then reports no MIP bound (cuopt_mip_bound_is_trusted()).
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host; the plugin static_asserts the key against
 * CUOPT_MIP_KNAPSACK_CUTS.
 */

#pragma once

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/solver_cfg.hpp>

namespace gtopt
{

/// cuOpt 26.10 C-API name of the knapsack-cuts switch
/// (`CUOPT_MIP_KNAPSACK_CUTS`; -1 = automatic, 0 = off).
inline constexpr std::string_view k_cuopt_mip_knapsack_cuts =
    "mip_knapsack_cuts";

/// The info line logged once per process when the default is applied.
inline constexpr std::string_view k_cuopt_knapsack_off_note =
    "cuOpt MIP: knapsack cuts disabled (cuOpt 26.10 invalid-bound bug, "
    "#1082)";

/// Fewest CPU threads a cuOpt MIP solve accepts: with 1 it ends with
/// CUOPT_RUNTIME_ERROR and no solution.
inline constexpr int k_cuopt_mip_min_cpu_threads = 2;

/// CPU threads passed to cuOpt for a request of @p threads (> 0): a MIP
/// gets at least the minimum cuOpt accepts, an LP the requested number.
[[nodiscard]] constexpr int cuopt_cpu_threads(int threads, bool is_mip) noexcept
{
  return is_mip ? std::max(threads, k_cuopt_mip_min_cpu_threads) : threads;
}

/// Prepend the built-in MIP defaults to @p pairs (the tuning-file pairs,
/// applied in order afterwards).  Returns true when the knapsack-cuts
/// default is in effect, i.e. @p is_mip and the file does not set
/// `mip_knapsack_cuts` itself (a user value is applied later and wins, so
/// the default is not inserted at all then).
inline bool apply_cuopt_mip_defaults(SolverCfgPairs& pairs, bool is_mip)
{
  if (!is_mip) {
    return false;
  }
  const bool user_set = std::ranges::any_of(
      pairs,
      [](const auto& kv) { return kv.first == k_cuopt_mip_knapsack_cuts; });
  if (user_set) {
    return false;
  }
  pairs.insert(pairs.begin(),
               {std::string {k_cuopt_mip_knapsack_cuts}, std::string {"0"}});
  return true;
}

/// Effective value of @p key after applying @p pairs in order (last
/// occurrence wins, as with sequential `cuOptSetParameter` calls).
[[nodiscard]] inline std::optional<std::string> cuopt_effective_param(
    const SolverCfgPairs& pairs, std::string_view key)
{
  std::optional<std::string> value;
  for (const auto& [name, v] : pairs) {
    if (name == key) {
      value = v;
    }
  }
  return value;
}

/// cuOpt releases whose MIP bound may be invalid with knapsack cuts on:
/// every one from 26.10.  The error was seen on 26.10.1 and no later
/// release is confirmed fixed; give this an upper limit once one is (a
/// release, or a fork with the fix).
[[nodiscard]] constexpr bool cuopt_knapsack_bound_invalid(int major,
                                                          int minor) noexcept
{
  return major > 26 || (major == 26 && minor >= 10);
}

/// Whether the plugin may report the bound of a cuOpt MIP solve on the gate
/// version @p major.@p minor.  @p knapsack_cuts is the value cuOpt holds
/// after every parameter was applied: only 0 is off (-1, automatic, turns
/// the cuts on); empty means it could not be read, which counts as on.
[[nodiscard]] constexpr bool cuopt_mip_bound_is_trusted(
    std::optional<int> knapsack_cuts, int major, int minor) noexcept
{
  return !cuopt_knapsack_bound_invalid(major, minor)
      || knapsack_cuts.value_or(-1) == 0;
}

/// The one-time warning when the MIP bound is not reported.  @p version is
/// the cuOpt version as text, e.g. "26.10.1".
[[nodiscard]] inline std::string cuopt_mip_bound_untrusted_message(
    std::string_view version)
{
  return std::format(
      "cuOpt {}: no MIP bound is reported because knapsack cuts are on "
      "(cuopt.cfg/.prm '{}'): with MIR or flow-cover cuts they give an "
      "invalid bound, and \"Optimal\" may be wrong too; set '{} 0'",
      version,
      k_cuopt_mip_knapsack_cuts,
      k_cuopt_mip_knapsack_cuts);
}

}  // namespace gtopt
