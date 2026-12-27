/**
 * @file      cuopt_solution_cache.hpp
 * @brief     The cuOpt plugin's host copy of the last solution
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt's problem and solution objects are destroyed after every solve, so
 * the plugin keeps primal / dual / reduced costs / objective in host memory
 * for two readers:
 *
 *  - the pointer getters (`col_solution()`, `row_price()`,
 *    `reduced_cost()`), which must describe the CURRENT model or nothing:
 *    after rows or columns are added or deleted they return zeros
 *    (vector_readable() is false) until the next solve;
 *  - the auto warm start of the next solve (PDLP restart from the previous
 *    OPTIMAL snapshot), which wants the snapshot through model edits, but
 *    ALIGNED with the current rows: delete_rows() compacts the dual like
 *    the model (on_rows_deleted()), rows appended afterwards are padded with
 *    0 by the solve.
 *
 * Before, a delete of k rows followed by an add of k rows left a dual of
 * the right length whose entries belonged to other rows: the getter and
 * the warm start both used it.
 *
 * Header-only and free of cuOpt headers, so it is unit-tested on any host.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <gtopt/solver_bound.hpp>

namespace gtopt
{

/// Cached solution vectors snapshot after a solve, so the pointer-getters
/// (`col_solution()`, `row_price()`, `reduced_cost()`, `obj_value()`) return
/// stable host memory independent of the (already-destroyed) cuOpt solution
/// object.
struct CuOptSolutionCache
{
  std::vector<double> primal {};
  std::vector<double> dual {};  // row prices (one per row)
  std::vector<double> reduced {};  // reduced costs (one per col)
  double obj {0.0};
  std::optional<SolverBound> bound {};  ///< proven lower bound, if any
  /// LP: Optimal at tolerances looser than requested; empty: unknown, a MIP,
  /// or no optimal solution (cuopt_stopping_criterion.hpp).
  std::optional<bool> relaxed_tolerance {};
  int termination {0};  // CUOPT_TERMINATION_STATUS_*
  bool solved {false};
  /// Rows or columns were added or deleted since the solve: the vectors no
  /// longer describe the model (the getters return zeros), but stay as the
  /// warm-start snapshot.
  bool structure_edited {false};

  /// The bound of an LP that ended OPTIMAL, from the cached duals:
  /// weak duality with d = c - A'y.  cuOpt's own dual objective is not
  /// used: for its dual simplex and barrier it is a copy of the primal
  /// one, and "optimal" includes the barrier's suboptimal end.  Empty when
  /// the duals prove nothing; approximate when `relaxed_tolerance` (set it
  /// first) says the point missed the requested tolerances.  @p rows: the
  /// plugin's row-major matrix.
  template<typename Rows>
  [[nodiscard]] std::optional<SolverBound> lp_bound(
      const Rows& rows,
      std::span<const double> row_lb,
      std::span<const double> row_ub,
      std::span<const double> col_lb,
      std::span<const double> col_ub,
      std::span<const double> col_obj,
      double obj_offset) const
  {
    if (rows.size() != dual.size()) {
      return std::nullopt;
    }
    const auto value = lp_dual_objective(
        LpDualPoint {
            .row_lb = row_lb,
            .row_ub = row_ub,
            .col_lb = col_lb,
            .col_ub = col_ub,
            .cost = col_obj,
            .row_dual = dual,
            .primal = primal,
            .offset = obj_offset,
            .dual_tol = 1e-6,  // cuOpt's absolute dual tolerance
        },
        [&](auto&& visit)
        {
          std::size_t i = 0;
          for (const auto& row : rows) {
            for (const auto& [j, a] : row) {
              visit(i, static_cast<std::size_t>(j), a);
            }
            ++i;
          }
        });
    if (!value.has_value()) {
      return std::nullopt;
    }
    return SolverBound {
        .value = value->value,
        .from_mip = false,
        .approximate = relaxed_tolerance.value_or(false) || value->estimated
            || duality_gap_is_open(obj, value->value),
        .error = value->error,
    };
  }

  /// True when the getters may return @p snap for a model with @p n
  /// entries: solved, no structural edit since, and the size matches.
  [[nodiscard]] bool vector_readable(const std::vector<double>& snap,
                                     std::size_t n) const noexcept
  {
    return solved && !structure_edited && snap.size() == n;
  }

  /// Rows or columns were appended.
  void on_structure_edited() noexcept { structure_edited = true; }

  /// Rows @p drop (sorted descending, unique) were deleted from the model:
  /// erase the same entries from the dual so it stays aligned with the
  /// remaining rows.  The dual covers a prefix of the rows (rows appended
  /// since the solve are past its end), so an index beyond it changes
  /// nothing.
  void on_rows_deleted(std::span<const int> drop)
  {
    structure_edited = true;
    // One compaction pass instead of an erase per row: O(n) and free of
    // the g++-15 -O3 -Warray-bounds false positive of a repeated
    // vector::erase on a small vector.
    std::vector<bool> gone(dual.size(), false);
    for (const int r : drop) {
      if (r >= 0 && static_cast<std::size_t>(r) < dual.size()) {
        gone[static_cast<std::size_t>(r)] = true;
      }
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i < dual.size(); ++i) {
      if (!gone[i]) {
        dual[kept++] = dual[i];
      }
    }
    dual.resize(kept);
  }
};

}  // namespace gtopt
