/**
 * @file      cuopt_point_check.hpp
 * @brief     Check the point cuOpt returns for a MIP against the model
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Without presolve, cuOpt can drop a row whose columns are all fixed by
 * their bounds without looking at it, and end "Optimal" at a point that
 * breaks the row (x fixed at 1, row x >= 2).  The plugin therefore checks
 * the returned point itself, at O(nnz) cost.
 *
 * The point is checked as cuOpt returns it, before gtopt rounds the
 * integers, with and without presolve (cuOpt can find a point infeasible
 * after its postsolve and still say "Optimal").  A point cuOpt accepts by
 * its own rules must pass.  Those rules are:
 *
 *  - a row: lb - t <= a x <= ub + t, with t = `mip_absolute_tolerance` +
 *    `mip_relative_tolerance` * max(|lb|, |ub|) over the finite sides.
 *    With `mip_scaling` on (the default) this holds for the scaled row,
 *    whose factor is within [2^-8, 2^8].  In the units of the model the
 *    absolute part is then up to s = 256 times larger;
 *  - an integer column: within `mip_integrality_tolerance` of an integer;
 *  - the bounds of any column: within that same tolerance, absolute.
 *
 * A row gets a round-off term besides, c * eps * n * sum |a_ij x_j| over its
 * n entries, c = 2: a plain sum of n rounded products is off by at most
 * (n + 1) u sum |a_ij x_j| with u = eps / 2, and scaling the coefficient and
 * the bound costs one rounding each, so (n + 3) u <= 2 n eps.
 *
 * LIMIT: s = 256 stands for a row factor the C API does not tell.  At the
 * default tolerance 1e-6 it lets a row be off by 2.56e-4, which is large for
 * a row with small coefficients or a small right side: a real violation
 * below that size is not caught here.  It is reported apart (`tolerated`),
 * and the plugin logs it at debug level.
 *
 * Header-only and free of cuOpt headers, so it is tested on any host.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/cuopt_vertex_check.hpp>

namespace gtopt
{

/// Largest factor 1 / (row factor) of cuOpt's MIP row scaling.
inline constexpr double k_cuopt_point_row_scale = 256.0;
/// c of the round-off term c * eps * n * sum |a_ij x_j|.
inline constexpr double k_cuopt_point_roundoff_c = 2.0;
/// A bound of this magnitude is no bound.
inline constexpr double k_cuopt_point_no_bound = 1e20;

/// cuOpt's MIP tolerances in effect for the solve (its defaults here).
struct CuOptPointTolerances
{
  double absolute {1e-6};  ///< `mip_absolute_tolerance`
  double relative {1e-12};  ///< `mip_relative_tolerance`
  double integrality {1e-5};  ///< `mip_integrality_tolerance`
  /// 1 with `mip_scaling` = 0; 256 with scaling, or when it is not known.
  double row_scale {k_cuopt_point_row_scale};
};

/// True for the cuOpt termination codes that claim an integer-feasible
/// point: OPTIMAL (1) and FEASIBLE_FOUND (8).  In particular false for
/// NUMERICAL_ERROR (6), whatever the solution object holds.
[[nodiscard]] constexpr bool cuopt_mip_claims_point(int termination) noexcept
{
  return termination == 1 || termination == 8;
}

enum class CuOptPointFault : std::uint8_t
{
  none,
  row,
  column_bound,
  integrality,
  size,  ///< the vectors do not match the model
};

/// One violation and the limit it is measured against.
struct CuOptPointViolation
{
  CuOptPointFault fault {CuOptPointFault::none};
  std::size_t index {0};  ///< row or column
  double violation {0.0};
  double limit {0.0};

  /// Keep the larger of this one and the given one, relative to the limit;
  /// nothing happens within the limit.
  void note(CuOptPointFault what,
            std::size_t where,
            double by,
            double allowed) noexcept
  {
    if (by > allowed
        && (fault == CuOptPointFault::none || by * limit > violation * allowed))
    {
      *this = {
          .fault = what,
          .index = where,
          .violation = by,
          .limit = allowed,
      };
    }
  }
};

struct CuOptPointCheck
{
  /// The worst violation that refuses the point.
  CuOptPointViolation refused {};
  /// The worst row beyond cuOpt's tolerance without scaling, within it for
  /// the largest row factor: accepted.
  CuOptPointViolation tolerated {};

  [[nodiscard]] constexpr bool ok() const noexcept
  {
    return refused.fault == CuOptPointFault::none;
  }
};

namespace detail
{

/// Distance of @p v to [lo, hi]; infinite for a value that is not finite.
[[nodiscard]] inline double cuopt_point_distance(double v,
                                                 double lo,
                                                 double hi) noexcept
{
  if (!std::isfinite(v)) {
    return std::numeric_limits<double>::infinity();
  }
  if (lo > -k_cuopt_point_no_bound && v < lo) {
    return lo - v;
  }
  if (hi < k_cuopt_point_no_bound && v > hi) {
    return v - hi;
  }
  return 0.0;
}

/// @p scale x absolute + relative x largest finite bound.
[[nodiscard]] inline double cuopt_point_row_limit(
    double lo,
    double hi,
    const CuOptPointTolerances& tol,
    double scale) noexcept
{
  double bound = 0.0;
  for (const double b : {lo, hi}) {
    if (std::abs(b) < k_cuopt_point_no_bound) {
      bound = std::max(bound, std::abs(b));
    }
  }
  return (scale * tol.absolute) + (tol.relative * bound);
}

}  // namespace detail

/// Check @p x against the rows, column bounds and integrality of the model.
/// @p row_entries[i] is a range of (column, coefficient) pairs, @p
/// is_integer(j) tells the integer columns.
template<class RowEntries, class IsInteger>
[[nodiscard]] CuOptPointCheck cuopt_check_point(std::span<const double> col_lb,
                                                std::span<const double> col_ub,
                                                std::span<const double> row_lb,
                                                std::span<const double> row_ub,
                                                const RowEntries& row_entries,
                                                IsInteger&& is_integer,
                                                std::span<const double> x,
                                                const CuOptPointTolerances& tol)
{
  constexpr double roundoff =
      k_cuopt_point_roundoff_c * std::numeric_limits<double>::epsilon();
  const std::size_t n = x.size();
  const std::size_t m = row_lb.size();
  CuOptPointCheck out;
  if (col_lb.size() != n || col_ub.size() != n || row_ub.size() != m
      || std::size(row_entries) != m)
  {
    out.refused.fault = CuOptPointFault::size;
    return out;
  }

  for (std::size_t j = 0; j < n; ++j) {
    const bool finite = std::isfinite(x[j]);
    const double limit =
        tol.integrality + (finite ? roundoff * std::abs(x[j]) : 0.0);
    out.refused.note(CuOptPointFault::column_bound,
                     j,
                     detail::cuopt_point_distance(x[j], col_lb[j], col_ub[j]),
                     limit);
    if (finite && is_integer(j)) {
      out.refused.note(CuOptPointFault::integrality,
                       j,
                       std::abs(x[j] - std::round(x[j])),
                       limit);
    }
  }

  std::size_t i = 0;
  for (const auto& row : row_entries) {
    detail::CuOptCompensatedSum activity;
    double magnitude = 0.0;
    bool finite = true;
    for (const auto& [col, coefficient] : row) {
      const auto j = static_cast<std::size_t>(col);
      if (col < 0 || j >= n) {
        continue;
      }
      finite = finite && std::isfinite(x[j]);
      const long double term = static_cast<long double>(coefficient) * x[j];
      activity.add(term);
      magnitude += std::abs(static_cast<double>(term));
    }
    // A value that is not finite is reported by its column.
    if (finite) {
      const double by =
          detail::cuopt_point_distance(activity.value(), row_lb[i], row_ub[i]);
      const double noise =
          roundoff * static_cast<double>(std::size(row)) * magnitude;
      const double limit = noise
          + detail::cuopt_point_row_limit(
                               row_lb[i], row_ub[i], tol, tol.row_scale);
      if (by > limit) {
        out.refused.note(CuOptPointFault::row, i, by, limit);
      } else {
        out.tolerated.note(CuOptPointFault::row,
                           i,
                           by,
                           noise
                               + detail::cuopt_point_row_limit(
                                   row_lb[i], row_ub[i], tol, 1.0));
      }
    }
    ++i;
  }
  return out;
}

/// "row 3 by 0.5 (limit 0.000256)", for the plugin's messages.
[[nodiscard]] inline std::string cuopt_point_violation_text(
    const CuOptPointViolation& v)
{
  constexpr auto what = [](CuOptPointFault fault) -> std::string_view
  {
    switch (fault) {
      case CuOptPointFault::row:
        return "row";
      case CuOptPointFault::column_bound:
        return "the bounds of column";
      case CuOptPointFault::integrality:
        return "the integrality of column";
      default:
        return "the size of the model, index";
    }
  };
  return std::format("{} {} by {:.3g} (limit {:.3g})",
                     what(v.fault),
                     v.index,
                     v.violation,
                     v.limit);
}

}  // namespace gtopt
