/**
 * @file      solution_check.hpp
 * @brief     Refusal of a solution that holds values no solver may return
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A solver can report "optimal" for a point with a NaN, an infinity or its
 * own representation of infinity in it (a column that appears in no row and
 * has no finite bound, for example).  Such a point is not a solution.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <gtopt/solver_bound.hpp>

namespace gtopt
{

/// The part of a solution a value belongs to.
enum class SolutionPart : std::uint8_t
{
  objective,
  primal,
  reduced_cost,
  row_dual,
};

[[nodiscard]] constexpr std::string_view solution_part_name(
    SolutionPart part) noexcept
{
  switch (part) {
    case SolutionPart::objective:
      return "objective";
    case SolutionPart::primal:
      return "primal value";
    case SolutionPart::reduced_cost:
      return "reduced cost";
    case SolutionPart::row_dual:
      return "row dual";
  }
  return "value";
}

/// Magnitude from which a solution value (LP units) is refused: the
/// solver's infinity, and never more than `k_no_bound_magnitude` (1e20).
/// The cap is needed because the infinity of HiGHS is +inf and that of CLP
/// the largest double.  A legitimate optimum holds no such value: solvers
/// read a bound of that size as "no bound", and next to it a double keeps
/// no digit of any other term of a row.
[[nodiscard]] inline double solution_value_limit(
    double solver_infinity) noexcept
{
  return solver_infinity > 0.0 ? std::min(solver_infinity, k_no_bound_magnitude)
                               : k_no_bound_magnitude;
}

/// True for a finite value below @p limit in magnitude (false for NaN).
[[nodiscard]] inline bool solution_value_ok(double value, double limit) noexcept
{
  return std::abs(value) < limit;
}

/// Position of the first value of @p values that `solution_value_ok`
/// refuses; empty when all are good.  The first pass has no early exit, so
/// it vectorises: the good case is the one that must be cheap.
[[nodiscard]] inline std::optional<std::size_t> first_bad_solution_value(
    std::span<const double> values, double limit) noexcept
{
  bool all_ok = true;
  for (const double v : values) {
    all_ok &= solution_value_ok(v, limit);
  }
  if (all_ok) {
    return std::nullopt;
  }
  const auto it = std::ranges::find_if(
      values, [limit](double v) { return !solution_value_ok(v, limit); });
  return static_cast<std::size_t>(it - values.begin());
}

}  // namespace gtopt
