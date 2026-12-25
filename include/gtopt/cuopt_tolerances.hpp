// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      cuopt_tolerances.hpp
 * @brief     Which cuOpt tolerances `SolverOptions::optimal_eps` sets.
 * @date      2026-12-24
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `optimal_eps` is a reduced-cost tolerance, by default
 * `1e-6 / scale_objective` = 1e-9.  Sent as cuOpt's relative GAP, as gtopt
 * did, it asks the GPU barrier for a gap it does not reach on large LPs:
 * on two unit commitment relaxations (12 h and 24 h) it stalled near 2e-6
 * and ended Suboptimal or in a numerical error in 6 of 6 runs; with a gap
 * of 1e-6 all runs were Optimal.  So the gap has a floor, and the value
 * itself goes to the absolute dual tolerance: PDLP reads it, and so do the
 * simplex and the crossover clean-up of a cuOpt that passes it on (others
 * keep their own 1e-6).
 *
 * Header-only and free of cuOpt headers, so the rule is unit-tested on any
 * host.  A line of the tuning file is applied later and wins.
 */

#pragma once

#include <algorithm>
#include <optional>

namespace gtopt
{

/// Smallest relative gap asked of cuOpt.
inline constexpr double k_cuopt_min_relative_gap = 1e-6;

/// The same for the retry of a solve that failed.
inline constexpr double k_cuopt_min_relative_gap_robust = 1e-5;

/// Tolerances to set; an empty one keeps cuOpt's default.
struct CuOptTolerances
{
  std::optional<double> relative_gap {};
  std::optional<double> absolute_dual {};
};

/// @param optimal_eps  `SolverOptions::optimal_eps`
/// @param is_mip       the LPs inside a MIP keep cuOpt's dual tolerance
/// @param robust       a retry with loosened tolerances
[[nodiscard]] constexpr CuOptTolerances cuopt_tolerances(
    std::optional<double> optimal_eps, bool is_mip, bool robust) noexcept
{
  const double floor =
      robust ? k_cuopt_min_relative_gap_robust : k_cuopt_min_relative_gap;
  if (!optimal_eps || !(*optimal_eps > 0.0)) {
    // cuOpt's default gap (1e-4) leaves its crossover a point too far from
    // the vertex: the LP then ended in a numerical error.
    return {
        .relative_gap = is_mip ? std::nullopt : std::optional {floor},
    };
  }
  return {
      .relative_gap = std::max(*optimal_eps, floor),
      .absolute_dual = is_mip ? std::nullopt : optimal_eps,
  };
}

}  // namespace gtopt
