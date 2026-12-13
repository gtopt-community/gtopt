/**
 * @file      native_option_test_helpers.hpp
 * @brief     Read-back helpers for SolverBackend::get_native_option in tests
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>

#include <gtopt/solver_backend.hpp>

namespace gtopt::solver_test
{

using NativeValue = SolverBackend::NativeOptionValue;

/// Text of a native option value: "true"/"false", `std::format("{}")` of a
/// number, the string itself; "<unset>" for nullopt.
[[nodiscard]] inline std::string native_text(
    const std::optional<NativeValue>& value)
{
  if (!value.has_value()) {
    return "<unset>";
  }
  return std::visit(
      [](const auto& v) -> std::string
      {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          return v ? "true" : "false";
        } else if constexpr (std::is_same_v<T, std::string>) {
          return v;
        } else {
          return std::format("{}", v);
        }
      },
      *value);
}

/// Numeric value of a native option (int or double alternative); NaN for
/// nullopt, a bool or a string.
[[nodiscard]] inline double native_num(const std::optional<NativeValue>& value)
{
  if (value.has_value()) {
    if (const auto* d = std::get_if<double>(&*value)) {
      return *d;
    }
    if (const auto* i = std::get_if<std::int64_t>(&*value)) {
      return static_cast<double>(*i);
    }
  }
  return std::numeric_limits<double>::quiet_NaN();
}

/// True when @p got holds @p want: a double is compared to 1e-12 relative
/// (and accepts an integer alternative of the same value), anything else
/// must match type and value exactly.
[[nodiscard]] inline bool native_equals(const std::optional<NativeValue>& got,
                                        const NativeValue& want)
{
  if (!got.has_value()) {
    return false;
  }
  if (const auto* w = std::get_if<double>(&want)) {
    const double g = native_num(got);
    // Exact match first: equal infinities (an unset time limit) would
    // otherwise give inf - inf = NaN and compare unequal.
    if (g == *w) {
      return true;
    }
    return std::abs(g - *w) <= 1e-12 * std::max(1.0, std::abs(*w));
  }
  return *got == want;
}

}  // namespace gtopt::solver_test
