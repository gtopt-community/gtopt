/**
 * @file      bound_fold.hpp
 * @brief     A single-variable row `x <= b` written as a column bound
 * @date      Sat Dec 26 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Under `lp_reduction` an element does not add the row `x <= b`; it asks
 * for the column upper bound `min(x_max, b)` with
 * `LinearProblem::defer_col_uppb` and keeps one `BoundFold` per row.  The
 * record gives back, after the solve, the dual the row would have had.
 *
 * With `r` the reduced cost of the reduced LP, the un-reduced LP has
 * `r = r_x + y`, where `y <= 0` is the dual of the row (minimisation) and
 * `r_x` the reduced cost of the column.  When the row is the tight limit,
 * `x` is below its own bound and `r_x >= 0`: `y = min(r, 0)` and
 * `r_x = max(r, 0)`.  When the column's own bound is the tight one, the
 * row has slack: `y = 0` and `r_x = r`.
 */

#pragma once

#include <algorithm>
#include <cmath>

#include <gtopt/sparse_col.hpp>

namespace gtopt
{

struct BoundFold
{
  ColIndex col {unknown_index};  ///< Column `x` of the row
  double value {0.0};  ///< Right-hand side `b`
  /// `b` is below the upper bound the column had without the row.
  bool tightens {false};

  /// Dual of the row `x <= b`, from the primal and the reduced cost of the
  /// column in the reduced LP.  Same scale as the reduced cost given.
  [[nodiscard]] double row_dual(double primal,
                                double reduced_cost) const noexcept
  {
    const double tol = 1e-6 * std::max(1.0, std::abs(value));
    return tightens && primal >= value - tol ? std::min(reduced_cost, 0.0)
                                             : 0.0;
  }
};

}  // namespace gtopt
