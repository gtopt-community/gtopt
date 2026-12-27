/**
 * @file      solver_bound.hpp
 * @brief     Lower bound proven by a solver, its checks and the gap to it
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt minimises, so a "bound" is always a LOWER bound of the optimum:
 * the best bound of a branch and bound, or the dual objective of an LP.
 * The primal objective of a relaxation is not a bound: a relaxation ended
 * at a loose tolerance can lie on either side of its optimum.
 *
 * A missing bound is an empty optional everywhere, never 0.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace gtopt
{

/// Lower bound of the optimum of the problem a backend solved last.
struct SolverBound
{
  /// The bound.  `SolverBackend::best_bound` reports it in the units of
  /// `obj_value()` (objective constant included); `LinearInterface` in
  /// physical cost units, like `get_obj_value()`.
  double value {0.0};
  /// Best bound of a MIP solve (false: dual objective of an LP).
  bool from_mip {false};
  /// The bound holds only within the solver's tolerances, it is not
  /// proven: the dual objective of an interior point or a first-order
  /// method (no vertex), one that rests on an estimate
  /// (`LpDualBound::estimated`), or the tree bound of a MIP that ended with
  /// unscaled infeasibilities.
  bool approximate {false};
  /// Estimated error of an approximate bound, >= 0, in the units of `value`:
  /// the optimum may lie this much below `value`.  A backend sets only what
  /// it knows (`LpDualBound::error`); `check_solver_bound` adds the rest.
  /// 0 for a bound that is not approximate.
  double error {0.0};

  bool operator==(const SolverBound&) const = default;
};

/// A bound of this magnitude or more is a solver's "no bound" (SCIP 1e20,
/// HiGHS inf, CPLEX 1e75, CBC 1e50, Gurobi 1e100).
inline constexpr double k_no_bound_magnitude = 1e20;

/// Relative excess over the objective a bound may show from tolerances.
inline constexpr double k_bound_excess_tolerance = 1e-6;

/// Relative duality gap that separates a vertex from an interior point.
inline constexpr double k_vertex_duality_gap = 1e-9;

/// Smallest relative error assumed of an approximate bound: the usual
/// feasibility tolerance of an interior point.
inline constexpr double k_approximate_bound_error = 1e-6;

/// Outcome of `check_solver_bound`.
struct SolverBoundCheck
{
  std::optional<SolverBound> bound {};
  /// The bound was refused because it is above the objective.
  bool above_objective {false};
};

/// Check a backend's bound against the objective of the point it returned
/// (@p objective empty: no point).  Refused: not finite, a solver
/// infinity, or above the objective by more than
/// `k_bound_excess_tolerance` relative.  A smaller excess is clamped to
/// the objective.  So is ANY excess of an approximate LP bound: the
/// primal of a loose interior point can lie below its own dual objective,
/// and the smaller of the two is the safe one.
///
/// An approximate bound gets its `error` here, the same way for every
/// solver.  For an LP it is the distance between the two objectives before
/// the clamp (how far from optimal the point still is, on either side), and
/// for any bound at least `k_approximate_bound_error` relative; the error
/// the backend reported is added.  It is an estimate, not a proof.
[[nodiscard]] inline SolverBoundCheck check_solver_bound(
    std::optional<SolverBound> bound, std::optional<double> objective) noexcept
{
  if (!bound.has_value() || !std::isfinite(bound->value)
      || std::abs(bound->value) >= k_no_bound_magnitude)
  {
    return {};
  }
  const bool has_objective = objective.has_value() && std::isfinite(*objective);
  if (bound->approximate) {
    const double size = std::max({1.0,
                                  std::abs(bound->value),
                                  has_objective ? std::abs(*objective) : 0.0});
    const double distance = has_objective && !bound->from_mip
        ? std::abs(*objective - bound->value)
        : 0.0;
    bound->error = std::max(bound->error, 0.0)
        + std::max(distance, k_approximate_bound_error * size);
  } else {
    bound->error = 0.0;
  }
  if (has_objective && bound->value > *objective) {
    const double tol =
        k_bound_excess_tolerance * std::max(1.0, std::abs(*objective));
    const bool interior_lp = bound->approximate && !bound->from_mip;
    if (bound->value - *objective > tol && !interior_lp) {
      return {.bound = std::nullopt, .above_objective = true};
    }
    bound->value = *objective;
  }
  return {.bound = bound, .above_objective = false};
}

/// Distance of an objective to its lower bound.
struct BoundGap
{
  double abs {0.0};  ///< objective - bound, in the objective's units, >= 0
  /// abs / |objective|; 0 when both are 0, empty when only the objective is.
  std::optional<double> rel {};
};

/// The gap of @p objective to @p bound; empty when either is missing or
/// not finite.
[[nodiscard]] inline std::optional<BoundGap> bound_gap(
    std::optional<double> objective, std::optional<double> bound) noexcept
{
  if (!objective.has_value() || !bound.has_value() || !std::isfinite(*objective)
      || !std::isfinite(*bound))
  {
    return std::nullopt;
  }
  BoundGap gap {.abs = std::max(0.0, *objective - *bound), .rel = {}};
  if (*objective != 0.0) {
    gap.rel = gap.abs / std::abs(*objective);
  } else if (gap.abs == 0.0) {
    gap.rel = 0.0;
  }
  return gap;
}

/// True when the dual objective @p dual_obj and the primal objective
/// @p primal_obj of an LP differ by more than round-off: the solution is
/// not a vertex, so the bound holds only within the tolerances.
[[nodiscard]] inline bool duality_gap_is_open(double primal_obj,
                                              double dual_obj) noexcept
{
  return std::abs(primal_obj - dual_obj)
      > k_vertex_duality_gap * std::max(1.0, std::abs(primal_obj));
}

/// Largest dual tolerance `lp_dual_objective` trusts, relative to the scale
/// of the column: a looser solve must still be this close on the columns
/// with an infinite side, or it gives no bound.
inline constexpr double k_bound_dual_tolerance_cap = 1e-6;

/// Round-off of a reduced cost that is 0 in exact arithmetic, in units of
/// epsilon times the scale of its column.  The sum c_j - sum_i a_ij y_i
/// itself is exact to about one unit (extended precision, y and a rounded
/// once); the rest is the error of y, from triangular solves whose length
/// is not that of the column, so the number of its nonzeros is no measure.
/// Measured on optimal vertices: at most 437 units (HiGHS) and 69 (CLP) on
/// random LPs of 30 rows, 522 on a week of unit commitment with 1.2 million
/// rows.  This is about four times the largest: measured, not a worst case.
inline constexpr double k_bound_roundoff_units = 2048.0;

/// The LP (minimisation) and the point `lp_dual_objective` bounds it from.
struct LpDualPoint
{
  std::span<const double> row_lb {};
  std::span<const double> row_ub {};
  std::span<const double> col_lb {};
  std::span<const double> col_ub {};
  std::span<const double> cost {};
  std::span<const double> row_dual {};
  /// Primal values, or empty (then no wrong-sign column is accepted).
  std::span<const double> primal {};
  double offset {0.0};
  /// The solver's dual feasibility tolerance.
  double dual_tol {1e-7};
};

/// What `lp_dual_objective` returns.
struct LpDualBound
{
  double value {0.0};
  /// A reduced cost beyond round-off was accepted on a column with no finite
  /// side: the value rests on an estimate of that column, so the bound is
  /// `SolverBound::approximate`, at a vertex too.
  bool estimated {false};
  /// What was subtracted for those columns, >= 0: the estimate the value
  /// rests on, so the scale of its possible error.  0 unless `estimated`.
  double error {0.0};

  bool operator==(const LpDualBound&) const = default;
};

/// Lower bound of an LP from its row duals @p lp.row_dual alone, by weak
/// duality.  With d = c - A'y,
///
///   offset + sum_i y_i b_i + sum_j d_j l_j|u_j
///
/// bounds the optimum from below for ANY y, every multiplier priced at the
/// side its sign selects (positive: lower, negative: upper).  So d is
/// computed here, in extended precision, and never taken from the solver:
/// its reduced costs may differ from c - A'y (a first-order method, a loose
/// interior point), and then the sum is not a bound.  O(nonzeros), two work
/// vectors.
///
///  - A row dual whose side is infinite is replaced by 0, which is still
///    "any y": the bound stays strict.
///  - A column whose side is infinite would make the bound -infinity.  Its
///    d_j is accepted only up to min(dual_tol, k_bound_dual_tolerance_cap)
///    times the scale of THAT column, 1 + |c_j| + sum_i |a_ij y_i|, so a
///    large cost elsewhere in the model changes nothing; and
///    2 |d_j| max(|x_j|, 1) is subtracted.  The floor of 1 is for a column
///    that is 0 at this point but not at the optimum.
///
/// The limits of that charge: the bound holds if the optimum has |x_j| up
/// to twice max(|x_j|, 1), in the units of the LP column.  That is an
/// estimate, NOT a proof (a bound of x_j implied by the rows would be one,
/// but needs the activity of every row first, and a free column often has
/// none).  `estimated` reports it, unless every such d_j is within
/// `k_bound_roundoff_units`: those are 0 in exact arithmetic, so they are
/// charged but not reported.
///
/// Empty too when the sizes do not match or a value is not finite.
/// @p for_each_entry calls its argument with (row, column, value) for every
/// matrix nonzero, in any order.
template<typename ForEachEntry>
[[nodiscard]] std::optional<LpDualBound> lp_dual_objective(
    const LpDualPoint& lp, ForEachEntry&& for_each_entry)
{
  const auto nrows = lp.row_dual.size();
  const auto ncols = lp.cost.size();
  if (lp.row_lb.size() != nrows || lp.row_ub.size() != nrows
      || lp.col_lb.size() != ncols || lp.col_ub.size() != ncols
      || (!lp.primal.empty() && lp.primal.size() != ncols))
  {
    return std::nullopt;
  }
  const auto infinite = [](double side)
  { return !std::isfinite(side) || std::abs(side) >= k_no_bound_magnitude; };
  const auto row_side = [&](std::size_t i)
  { return lp.row_dual[i] > 0.0 ? lp.row_lb[i] : lp.row_ub[i]; };

  long double sum = lp.offset;
  for (std::size_t i = 0; i < nrows; ++i) {
    const double y = lp.row_dual[i];
    if (!std::isfinite(y)) {
      return std::nullopt;
    }
    if (const double side = row_side(i); y != 0.0 && !infinite(side)) {
      sum += static_cast<long double>(y) * side;
    }
  }

  std::vector<long double> reduced(lp.cost.begin(), lp.cost.end());
  std::vector<double> scale(ncols);
  for (std::size_t j = 0; j < ncols; ++j) {
    scale[j] = 1.0 + std::abs(lp.cost[j]);
  }
  std::forward<ForEachEntry>(for_each_entry)(
      [&](std::size_t row, std::size_t col, double value)
      {
        if (row < nrows && col < ncols && !infinite(row_side(row))) {
          const auto term = static_cast<long double>(value) * lp.row_dual[row];
          reduced[col] -= term;
          scale[col] += static_cast<double>(std::abs(term));
        }
      });

  const double tol = std::min(lp.dual_tol, k_bound_dual_tolerance_cap);
  constexpr double roundoff =
      k_bound_roundoff_units * std::numeric_limits<double>::epsilon();
  bool estimated = false;
  double error = 0.0;
  for (std::size_t j = 0; j < ncols; ++j) {
    const long double d = reduced[j];
    if (d == 0.0L) {
      continue;
    }
    const double side = d > 0.0L ? lp.col_lb[j] : lp.col_ub[j];
    if (!infinite(side)) {
      sum += d * side;
      continue;
    }
    const auto size = static_cast<double>(std::abs(d));
    const bool tiny = size <= roundoff * scale[j];
    if (lp.primal.empty() || !(tiny || size <= tol * scale[j])) {
      return std::nullopt;
    }
    const double charge = 2.0 * size * std::max(std::abs(lp.primal[j]), 1.0);
    sum -= charge;
    if (!tiny) {
      estimated = true;
      error += charge;
    }
  }
  const auto out = static_cast<double>(sum);
  if (!std::isfinite(out)) {
    return std::nullopt;
  }
  return LpDualBound {.value = out, .estimated = estimated, .error = error};
}

}  // namespace gtopt
