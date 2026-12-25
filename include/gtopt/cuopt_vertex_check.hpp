/**
 * @file      cuopt_vertex_check.hpp
 * @brief     Verify that a cuOpt "Optimal" LP result with crossover is a
 *            feasible vertex consistent with its objective
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt's crossover can fail and still report Optimal: on the CEN phase-14
 * LP (barrier + crossover), cuOpt 26.12.0a93 logs "Crossover status: 4"
 * (a singular basis during the primal push; the basis repair was dead
 * code) and `cuOptSolve` returns termination OPTIMAL with the barrier's
 * interior point and its objective (1.390719155e9 vs the vertex optimum
 * 1.3907191126e9), on the A40 and, intermittently, on an RTX 5060.  The C
 * API exposes no crossover status, so the plugin checks the returned
 * solution itself, at O(nnz) cost:
 *
 *  - vertex: at a basic solution at most m (rows) of the n columns and m
 *    row activities lie strictly inside their bounds; nonbasic values sit
 *    exactly on a bound (crossover sets them there), so "on a bound" uses
 *    the roundoff floor c * eps * magnitude (c = 1e3), never a loose
 *    tolerance; a free column counts as on its "bound" at 0; an equality
 *    row or a fixed column (hi - lo within that floor) has no interior
 *    and never counts as inside: its residual is a feasibility question,
 *    and a basic solve with kappa(B) >~ 1e3 leaves one above the floor;
 *  - feasibility: bound and row violations relative to (1 + |bound|),
 *    at the solve's own primal tolerance (`feasible_eps`, which
 *    `engage_robust_solve()` loosens; see cuopt_vertex_tolerances());
 *  - objective: c^T x + offset equals the reported objective, both sums
 *    (c^T x and the row activities) compensated in long double, so a
 *    large LP's cancellation does not read as a mismatch.
 *
 * A result that fails any of them is not the vertex gtopt asked for (LMPs
 * and SDDP cuts need basic duals).  Mode `demote` (default) turns it into a
 * numerical error, so gtopt's fallback chain re-solves it (another
 * algorithm or backend); `warn` keeps it and logs; `off` skips the check.
 * Environment `GTOPT_CUOPT_VERTEX_CHECK=demote|warn|off`.  A robust
 * re-solve (`engage_robust_solve()`, the last resort of the chain) only
 * warns: demoting it would leave nothing to fall back to
 * (cuopt_vertex_check_effective_mode()).
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// Environment override of the check mode.
inline constexpr const char* k_cuopt_vertex_check_env =
    "GTOPT_CUOPT_VERTEX_CHECK";

enum class CuOptVertexCheckMode
{
  off,
  warn,
  demote,
};

/// Parses `demote` / `warn` / `off`; nullopt for anything else.
[[nodiscard]] constexpr std::optional<CuOptVertexCheckMode>
parse_cuopt_vertex_check_mode(std::string_view value) noexcept
{
  if (value == "demote") {
    return CuOptVertexCheckMode::demote;
  }
  if (value == "warn") {
    return CuOptVertexCheckMode::warn;
  }
  if (value == "off") {
    return CuOptVertexCheckMode::off;
  }
  return std::nullopt;
}

/// Primal feasibility tolerance of the check when the solve sets none
/// (cuOpt's own default absolute primal tolerance).
inline constexpr double k_cuopt_vertex_default_feasibility = 1e-6;
/// Floor of the feasibility tolerance: a tighter `feasible_eps` still
/// leaves the check this much room for the row-activity roundoff.
inline constexpr double k_cuopt_vertex_min_feasibility = 1e-7;

/// Tolerances of the check.
struct CuOptVertexTolerances
{
  /// "On a bound": |x - bound| <= roundoff_c * eps * (1 + magnitude).
  double roundoff_c {1e3};
  /// Feasibility: violation <= feasibility * (1 + |bound|).
  double feasibility {k_cuopt_vertex_default_feasibility};
  /// Objective: |c^T x + offset - reported| <= objective * (1 + |reported|).
  double objective {1e-9};
};

/// The tolerances for a solve run with primal tolerance @p feasible_eps
/// (`SolverOptions::feasible_eps`, passed to cuOpt as
/// CUOPT_ABSOLUTE_PRIMAL_TOLERANCE): the check accepts what cuOpt was
/// asked to accept, max(feasible_eps or 1e-6, 1e-7).  Unset or <= 0 (the
/// plugin then sets no tolerance) is cuOpt's default 1e-6.
[[nodiscard]] constexpr CuOptVertexTolerances cuopt_vertex_tolerances(
    std::optional<double> feasible_eps) noexcept
{
  CuOptVertexTolerances tol;
  const double feps = feasible_eps && *feasible_eps > 0.0
      ? *feasible_eps
      : k_cuopt_vertex_default_feasibility;
  tol.feasibility = std::max(feps, k_cuopt_vertex_min_feasibility);
  return tol;
}

/// The mode a solve runs the check in: a robust re-solve
/// (`engage_robust_solve()`, @p robust) never demotes, `demote` becomes
/// `warn` there; otherwise @p mode.
[[nodiscard]] constexpr CuOptVertexCheckMode cuopt_vertex_check_effective_mode(
    CuOptVertexCheckMode mode, bool robust) noexcept
{
  return robust && mode == CuOptVertexCheckMode::demote
      ? CuOptVertexCheckMode::warn
      : mode;
}

/// Outcome of the check.
struct CuOptVertexCheck
{
  std::size_t inside_columns {0};  ///< columns strictly inside their bounds
  std::size_t inside_rows {0};  ///< row activities strictly inside
  std::size_t num_rows {0};
  double max_violation {0.0};  ///< largest relative bound / row violation
  double objective_from_x {0.0};  ///< c^T x + offset
  double objective_error {0.0};  ///< relative to (1 + |reported|)
  bool vertex {true};
  bool feasible {true};
  bool objective_consistent {true};

  [[nodiscard]] constexpr bool ok() const noexcept
  {
    return vertex && feasible && objective_consistent;
  }
};

namespace detail
{

/// Neumaier-compensated sum in long double: c^T x and the row
/// activities of a large LP cancel (terms of 1e9 summing to 1e3), and a
/// naive double sum then misses the 1e-9 relative objective test.
class CuOptCompensatedSum
{
public:
  constexpr void add(long double t) noexcept
  {
    const long double s = m_sum_ + t;
    // the low-order bits the addition dropped, from the larger operand
    if ((m_sum_ < 0 ? -m_sum_ : m_sum_) >= (t < 0 ? -t : t)) {
      m_comp_ += (m_sum_ - s) + t;
    } else {
      m_comp_ += (t - s) + m_sum_;
    }
    m_sum_ = s;
  }
  [[nodiscard]] constexpr double value() const noexcept
  {
    return static_cast<double>(m_sum_ + m_comp_);
  }

private:
  long double m_sum_ {0.0L};
  long double m_comp_ {0.0L};
};

/// True when @p v lies strictly inside [lo, hi] beyond the roundoff floor
/// of @p magnitude; a free variable is "on its bound" at 0.  A degenerate
/// interval (an equality row or a fixed column: hi - lo within the floor)
/// has no interior: never inside, whatever the residual (that is the
/// feasibility test's business).
[[nodiscard]] inline bool cuopt_strictly_inside(double v,
                                                double lo,
                                                double hi,
                                                double magnitude,
                                                double roundoff_c) noexcept
{
  constexpr double eps = std::numeric_limits<double>::epsilon();
  const double floor = roundoff_c * eps * (1.0 + magnitude);
  const bool lo_finite = std::isfinite(lo);
  const bool hi_finite = std::isfinite(hi);
  if (!lo_finite && !hi_finite) {
    return std::abs(v) > floor;
  }
  if (lo_finite && hi_finite && hi - lo <= floor) {
    return false;
  }
  const bool at_lo = lo_finite && std::abs(v - lo) <= floor;
  const bool at_hi = hi_finite && std::abs(v - hi) <= floor;
  return !at_lo && !at_hi;
}

/// Violation of v in [lo, hi] relative to (1 + |bound|), 0 when inside.
[[nodiscard]] inline double cuopt_relative_violation(double v,
                                                     double lo,
                                                     double hi) noexcept
{
  if (std::isfinite(lo) && v < lo) {
    return (lo - v) / (1.0 + std::abs(lo));
  }
  if (std::isfinite(hi) && v > hi) {
    return (v - hi) / (1.0 + std::abs(hi));
  }
  return 0.0;
}

}  // namespace detail

/**
 * Checks an LP solution.  @p row_activity[i] = a_i x and
 * @p row_abs_activity[i] = sum_j |a_ij x_j| (the roundoff magnitude of the
 * row), both computed by the caller from its own copy of the matrix.
 * Spans of mismatched length give a failed (non-ok) result.
 */
[[nodiscard]] inline CuOptVertexCheck cuopt_check_vertex(
    std::span<const double> col_lb,
    std::span<const double> col_ub,
    std::span<const double> col_obj,
    std::span<const double> row_lb,
    std::span<const double> row_ub,
    std::span<const double> row_activity,
    std::span<const double> row_abs_activity,
    std::span<const double> x,
    double obj_offset,
    double reported_objective,
    const CuOptVertexTolerances& tol = {})
{
  CuOptVertexCheck r;
  const std::size_t n = x.size();
  const std::size_t m = row_lb.size();
  r.num_rows = m;
  if (col_lb.size() != n || col_ub.size() != n || col_obj.size() != n
      || row_ub.size() != m || row_activity.size() != m
      || row_abs_activity.size() != m)
  {
    r.vertex = false;
    r.feasible = false;
    r.objective_consistent = false;
    return r;
  }
  detail::CuOptCompensatedSum cx_sum;
  cx_sum.add(obj_offset);
  for (std::size_t j = 0; j < n; ++j) {
    const double v = x[j];
    cx_sum.add(static_cast<long double>(col_obj[j]) * v);
    if (!std::isfinite(v)) {
      r.feasible = false;
      r.max_violation = std::numeric_limits<double>::infinity();
      continue;
    }
    if (detail::cuopt_strictly_inside(
            v, col_lb[j], col_ub[j], std::abs(v), tol.roundoff_c))
    {
      ++r.inside_columns;
    }
    r.max_violation =
        std::max(r.max_violation,
                 detail::cuopt_relative_violation(v, col_lb[j], col_ub[j]));
  }
  for (std::size_t i = 0; i < m; ++i) {
    const double a = row_activity[i];
    if (detail::cuopt_strictly_inside(
            a, row_lb[i], row_ub[i], row_abs_activity[i], tol.roundoff_c))
    {
      ++r.inside_rows;
    }
    r.max_violation =
        std::max(r.max_violation,
                 detail::cuopt_relative_violation(a, row_lb[i], row_ub[i]));
  }
  r.vertex = r.inside_columns + r.inside_rows <= m;
  r.feasible = r.feasible && r.max_violation <= tol.feasibility;
  const double cx = cx_sum.value();
  r.objective_from_x = cx;
  r.objective_error =
      std::abs(cx - reported_objective) / (1.0 + std::abs(reported_objective));
  r.objective_consistent =
      std::isfinite(cx) && r.objective_error <= tol.objective;
  return r;
}

/**
 * cuopt_check_vertex() on a row-major sparse matrix: @p row_entries[i] is a
 * range of (column, coefficient) pairs (the plugin's `std::map<int,
 * double>` rows).  Computes a_i x and sum_j |a_ij x_j| itself; an entry
 * whose column is outside @p x is ignored (the size check of
 * cuopt_check_vertex() still fails a short @p x).
 */
template<class RowEntries>
[[nodiscard]] CuOptVertexCheck cuopt_check_vertex_rows(
    std::span<const double> col_lb,
    std::span<const double> col_ub,
    std::span<const double> col_obj,
    std::span<const double> row_lb,
    std::span<const double> row_ub,
    const RowEntries& row_entries,
    std::span<const double> x,
    double obj_offset,
    double reported_objective,
    const CuOptVertexTolerances& tol = {})
{
  const std::size_t m = row_lb.size();
  std::vector<double> activity(m, 0.0);
  std::vector<double> abs_activity(m, 0.0);
  std::size_t i = 0;
  for (const auto& row : row_entries) {
    if (i >= m) {
      break;
    }
    detail::CuOptCompensatedSum a;
    long double s = 0.0L;
    for (const auto& [j, v] : row) {
      if (j >= 0 && static_cast<std::size_t>(j) < x.size()) {
        const long double t =
            static_cast<long double>(v) * x[static_cast<std::size_t>(j)];
        a.add(t);
        s += t < 0 ? -t : t;
      }
    }
    activity[i] = a.value();
    abs_activity[i] = static_cast<double>(s);
    ++i;
  }
  return cuopt_check_vertex(col_lb,
                            col_ub,
                            col_obj,
                            row_lb,
                            row_ub,
                            activity,
                            abs_activity,
                            x,
                            obj_offset,
                            reported_objective,
                            tol);
}

/// True when an LP result must go through the vertex check: crossover was
/// requested, every getter succeeded and cuOpt says OPTIMAL (only an
/// OPTIMAL claim can be a failed crossover passed off as a vertex).
[[nodiscard]] constexpr bool cuopt_vertex_check_applies(bool crossover,
                                                        bool reads_ok,
                                                        bool optimal) noexcept
{
  return crossover && reads_ok && optimal;
}

/// True when the result is kept: the check passed, or it failed under mode
/// `warn`; `off` keeps everything.  False = demote to a numerical error.
[[nodiscard]] constexpr bool cuopt_vertex_check_keeps(
    CuOptVertexCheckMode mode, const CuOptVertexCheck& r) noexcept
{
  return mode != CuOptVertexCheckMode::demote || r.ok();
}

/// One-line description of a failed check, for the plugin's warning.
[[nodiscard]] inline std::string cuopt_vertex_check_message(
    const CuOptVertexCheck& r, bool demoted)
{
  return std::format(
      "cuopt: OPTIMAL LP result with crossover is not a verified vertex "
      "({} columns + {} rows strictly inside their bounds, at most {} at a "
      "vertex; max relative violation {:.3g}; objective c^T x {:.12g}, "
      "relative error {:.3g} to the reported one): the crossover did not "
      "finish (cuOpt reports no crossover status); {}",
      r.inside_columns,
      r.inside_rows,
      r.num_rows,
      r.max_violation,
      r.objective_from_x,
      r.objective_error,
      demoted ? "treated as a numerical error, so the fallback chain "
                "re-solves it (GTOPT_CUOPT_VERTEX_CHECK=warn keeps it)"
              : "kept (GTOPT_CUOPT_VERTEX_CHECK=warn)");
}

}  // namespace gtopt
