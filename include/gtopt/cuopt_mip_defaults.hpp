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
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host; the plugin static_asserts the key against
 * CUOPT_MIP_KNAPSACK_CUTS.
 */

#pragma once

#include <algorithm>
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

}  // namespace gtopt
