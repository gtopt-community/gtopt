// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      lp_ranges.hpp
 * @brief     Smallest and largest magnitudes of an LP, with their owners
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <limits>
#include <string>

namespace gtopt
{

/// Values whose magnitude reaches this are treated as infinite bounds
/// (solver conventions range from 1e20 to DBL_MAX).
inline constexpr double lp_infinite_magnitude = 1e20;

/// Smallest and largest magnitude of a set of values, with the position of
/// each one.  Zeros, infinite bounds and NaN do not count.  Of two equal
/// extremes the first one stays.
class MagnitudeScan
{
public:
  void add(double value, std::size_t position = 0) noexcept
  {
    const double a = std::abs(value);
    if (!(a > 0.0 && a < lp_infinite_magnitude)) {
      return;
    }
    if (a < m_min_) {
      m_min_ = a;
      m_min_position_ = position;
    }
    if (a > m_max_) {
      m_max_ = a;
      m_max_position_ = position;
    }
  }

  [[nodiscard]] bool empty() const noexcept { return m_max_ == 0.0; }
  [[nodiscard]] double min() const noexcept { return m_min_; }
  [[nodiscard]] double max() const noexcept { return m_max_; }
  [[nodiscard]] std::size_t min_position() const noexcept
  {
    return m_min_position_;
  }
  [[nodiscard]] std::size_t max_position() const noexcept
  {
    return m_max_position_;
  }

private:
  double m_min_ {std::numeric_limits<double>::infinity()};
  double m_max_ {0.0};
  std::size_t m_min_position_ {0};
  std::size_t m_max_position_ {0};
};

/// One end of a range: the magnitude and the LP entry that has it, e.g.
/// `Line[323].flowp in Bus[12].balance`.
struct LpRangeEnd
{
  double value {0.0};
  std::string where {};
};

/// Range of the magnitudes of one part of the LP; empty when `max.value`
/// is 0.
struct LpRange
{
  LpRangeEnd min {};
  LpRangeEnd max {};

  [[nodiscard]] bool empty() const noexcept { return max.value == 0.0; }

  /// Widen with the range of another LP; the first of two equal ends stays.
  void merge(const LpRange& other)
  {
    if (other.empty()) {
      return;
    }
    if (empty() || other.min.value < min.value) {
      min = other.min;
    }
    if (other.max.value > max.value) {
      max = other.max;
    }
  }
};

/// Ranges of an LP as the solver receives it (scaled, without the cut rows
/// added after the build).
struct LpRanges
{
  LpRange matrix {};  ///< Constraint coefficients
  LpRange cost {};  ///< Objective coefficients of the columns that can move
  LpRange rhs {};  ///< Row bounds
  LpRange bounds {};  ///< Column bounds

  [[nodiscard]] bool empty() const noexcept
  {
    return matrix.empty() && cost.empty() && rhs.empty() && bounds.empty();
  }

  void merge(const LpRanges& other)
  {
    matrix.merge(other.matrix);
    cost.merge(other.cost);
    rhs.merge(other.rhs);
    bounds.merge(other.bounds);
  }
};

}  // namespace gtopt
