/**
 * @file      saturating.hpp
 * @brief     Saturating integer addition across libstdc++ 15 and 16
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * C++26 saturation arithmetic (P0543) shipped as `std::add_sat` in
 * libstdc++ 14/15 and was renamed `std::saturating_add` (feature
 * macro 202603L) in libstdc++ 16, which removed the old name.  gtopt
 * calls `gtopt::add_sat`, which picks whichever the library has.
 */

#pragma once

#include <concepts>
#include <numeric>

namespace gtopt
{

/// @p x + @p y clamped to the range of @p T (no overflow).
template<std::integral T>
[[nodiscard]] constexpr T add_sat(T x, T y) noexcept
{
#if defined(__cpp_lib_saturation_arithmetic) \
    && __cpp_lib_saturation_arithmetic >= 202603L
  return std::saturating_add(x, y);
#else
  return std::add_sat(x, y);
#endif
}

}  // namespace gtopt
