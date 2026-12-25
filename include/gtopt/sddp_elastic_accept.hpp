// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      sddp_elastic_accept.hpp
 * @brief     Real-cost elastic solve shared by the SDDP forward numerical
 *            accept and the aperture elastic value cut
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A phase LP (forward) or an aperture LP (backward) the solver declares
 * infeasible goes through the same machinery as a real infeasibility:
 * the elastic filter measures its state repair V.  When V is within the
 * tolerance floor (`elastic_tolerance_gap`, the factors
 * `forward_roundoff_factor` c and `forward_tolerance_factor` k), the LP
 * is feasible up to roundoff / the solver tolerance (NUMERICAL_ACCEPT):
 * the real-cost elastic clone (`elastic_value_solve`: the original
 * objective plus the state slacks priced at the elastic energy value)
 * is then the LP's solution.  The forward pass installs it as the
 * phase's solution (`install_elastic_accept_solution`); the aperture
 * pass turns it into the aperture's value cut.  No second algorithm, no
 * cold re-solve.
 */

#pragma once

#include <optional>
#include <span>

#include <gtopt/basis.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// A solved real-cost elastic clone (`elastic_accept_solve`).
struct ElasticAcceptSolution
{
  /// The solved clone: the LP + one fixing row and two slacks per
  /// relaxed state link (appended after the LP's own rows / columns).
  ElasticSolveResult elastic;
  /// Clone optimum, physical objective units: the LP's operating cost at
  /// the repaired state plus the priced repair.
  double value {0.0};
  /// The priced repair Σ slack price × slack, physical objective units
  /// (the part of `value` that is not the LP's own cost).
  double repair_cost {0.0};
  /// Largest |repaired − trial| over the links, physical state units.
  double max_move {0.0};
};

/// Solve the real-cost elastic clone of @p li (`elastic_value_solve`,
/// crossover on for vertex duals, no advanced basis).  nullopt when no
/// link is relaxable or the clone is not optimal.  Shared by the
/// forward numerical accept and `build_aperture_elastic_value_cut`.
[[nodiscard]] auto elastic_accept_solve(const LinearInterface& li,
                                        std::span<const StateVarLink> links,
                                        double penalty,
                                        const SolverOptions& opts,
                                        ElasticCostPolicy cost_policy = {})
    -> std::optional<ElasticAcceptSolution>;

/// Install the solution of the real-cost clone @p sol as the solution
/// of @p li (`LinearInterface::install_solution`), restricted to the
/// LP's own rows and columns:
///   - primal: the clone's values (each dependent state column at its
///     trial ± the repair, within the tolerance floor);
///   - row duals: the clone's duals of the LP's rows;
///   - reduced costs: c − Aᵀy of the LP with those duals, i.e. the
///     clone's, plus, on each relaxed dependent column, the dual of its
///     fixing row times its coefficient there (the fixed bound of the
///     LP plays the fixing row's part, so its reduced cost is the
///     state's price ∂cost/∂trial);
///   - objective: the clone's minus the priced repair.
/// @p links are the links @p sol was solved with (same order).  False
/// when the clone does not extend @p li or a value is not finite.
[[nodiscard]] bool install_elastic_accept_solution(
    LinearInterface& li,
    std::span<const StateVarLink> links,
    ElasticAcceptSolution& sol);

/// The simplex basis of @p li at the installed solution of @p sol: the
/// vertex basis of the real-cost clone (solved with crossover) projected
/// onto the LP's own rows and columns.  The clone is the LP plus, per
/// relaxed link, a fixing row `dep + sup − sdn = trial` (appended) whose
/// only LP column is the dependent state column `dep`, fixed in the LP;
/// `sup`, `sdn` and the row's logical appear in no other row.  Each
/// fixing row is dropped with one basic variable, so the LP keeps one
/// basic variable per row and, by expanding the clone's basis matrix
/// along that variable's column (or along the row when `dep` is the only
/// one), a nonsingular basis: the row's own basic variable (a slack or
/// the logical, at most one) when there is one — `dep` keeps its status,
/// basic at its fixed bound when the repair moved it — else `dep`.  A
/// nonbasic `dep` is put at the LP's fixed bound.  nullopt when the clone has
/// no basis, does not extend @p li by exactly the fixing rows and slack
/// columns, or a fixing row has no basic variable or two of its own: the
/// caller then has no basis to capture.
///
/// Used by the forward NUMERICAL_ACCEPT to capture the phase's forward
/// basis (the backend's own basis is the one of the solve declared
/// infeasible), so the backward pass seeds this cell like any other.
[[nodiscard]] auto elastic_accept_basis(const LinearInterface& li,
                                        std::span<const StateVarLink> links,
                                        const ElasticAcceptSolution& sol)
    -> std::optional<Basis>;

}  // namespace gtopt
