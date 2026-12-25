// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      infeasibility_verdict.hpp
 * @brief     Whether a backend's "infeasible" verdict is a proof that no
 *            algorithm fallback can change
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LinearInterface::initial_solve` / `resolve` retry a non-optimal LP with
 * other algorithms (barrier -> dual -> primal).  That helps when the
 * solve was inconclusive (status unknown, numerical error, time or
 * iteration limit), not when the solver PROVED infeasibility: a proof
 * ends the cycle at once when the caller skips the confirmation
 * (`SolverOptions::confirm_infeasibility = false`, the SDDP forward pass,
 * which goes straight to the elastic / feasibility-cut path), else after
 * one other algorithm confirmed it.  Only a conclusive proof counts; an
 * ambiguous verdict keeps the whole cycle.
 *
 * A verdict is conclusive when
 *  - the backend reports exactly one of primal infeasibility and dual
 *    infeasibility (unboundedness): Gurobi / MindOpt `INF_OR_UNBD` (a
 *    presolve reduction that does not say which) sets both and stays a
 *    fallback case, and
 *  - the backend's infeasible status is a proof: HiGHS `kInfeasible`,
 *    CPLEX `CPX_STAT_INFEASIBLE` / `CPXMIP_INFEASIBLE` (`INForUNBD` is not
 *    reported as infeasible), Gurobi / MindOpt `INFEASIBLE`, CLP / CBC
 *    `isProvenPrimalInfeasible`, SCIP `SCIP_STATUS_INFEASIBLE`.  cuOpt
 *    is excluded: its PDLP infeasibility detection works to a tolerance
 *    and `UNBOUNDED_OR_INFEASIBLE` is reported as primal infeasible, so
 *    its verdicts keep the fallback cycle.  An unknown backend keeps it
 *    too.
 *
 * A time or iteration limit is never an infeasible verdict on these
 * backends (HiGHS `kTimeLimit` / `kIterationLimit`, CPLEX `ABORT_*`,
 * Gurobi / MindOpt `*_LIMIT`, cuOpt `TIME_LIMIT`: all `is_abandoned`).
 */

#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace gtopt
{

/// Backends whose proven-primal-infeasible status is a proof.
inline constexpr std::array<std::string_view, 7>
    k_conclusive_infeasibility_solvers {
        "highs",
        "cplex",
        "gurobi",
        "mindopt",
        "clp",
        "cbc",
        "scip",
    };

/// True when backend @p solver reported a proof of primal infeasibility
/// or of unboundedness (exactly one of @p primal_infeasible and
/// @p dual_infeasible) that no algorithm fallback can change.
[[nodiscard]] constexpr bool infeasibility_verdict_conclusive(
    std::string_view solver,
    bool primal_infeasible,
    bool dual_infeasible) noexcept
{
  if (primal_infeasible == dual_infeasible) {
    return false;  // neither, or the ambiguous INF_OR_UNBD
  }
  return std::ranges::find(k_conclusive_infeasibility_solvers, solver)
      != k_conclusive_infeasibility_solvers.end();
}

}  // namespace gtopt
