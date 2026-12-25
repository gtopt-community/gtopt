// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      number_text.hpp
 * @brief     Shortest round-trip text of a floating-point number
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `std::to_chars` gives the shortest digits; its plain overload picks the
 * shorter of the fixed and scientific layouts (`1e+05`, `1.5e-05`).
 * Arrow's CSV writer and ECMAScript (RFC 8785) write the same digits in
 * another layout: plain decimal for the usual magnitudes, else an
 * exponent without zero padding.  `write_shortest_number` renders that
 * layout into the caller's buffer (no allocation, no locale):
 *
 *  - decimal exponent in [-6, max_int_digits): plain (`100000`,
 *    `0.000015`);
 *  - otherwise `d.ddde+x` / `d.ddde-x` (`1e+20`, `1.5e-7`);
 *  - `0` / `-0`, `inf` / `-inf`, `nan`.
 */

#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <string_view>

namespace gtopt
{

/// Bytes `write_shortest_number` may write: sign, 17 digits, point,
/// 5 leading zeros or a 5-character exponent, or 21 integer digits.
inline constexpr std::size_t number_text_capacity = 32;

/// `max_int_digits` of Arrow's CSV writer (float32 and float64).
inline constexpr int csv_max_int_digits = 10;

/// `max_int_digits` of ECMAScript's Number-to-string (RFC 8785).
inline constexpr int ecmascript_max_int_digits = 21;

/// Write @p v at @p out (`number_text_capacity` bytes available, no
/// terminator); returns the end.  @p max_int_digits in [1, 21].
template<std::floating_point T>
[[nodiscard]] char* write_shortest_number(char* out,
                                          T v,
                                          int max_int_digits) noexcept
{
  const auto put = [&out](std::string_view s)
  { out = std::ranges::copy(s, out).out; };
  if (std::isnan(v)) {
    put("nan");
    return out;
  }
  if (std::signbit(v)) {
    *out++ = '-';
    v = -v;
  }
  if (std::isinf(v)) {
    put("inf");
    return out;
  }
  if (v == T {0}) {
    *out++ = '0';
    return out;
  }
  // d[.ddd]e[+-]xx[x]: never fails with this buffer
  std::array<char, number_text_capacity> buf {};
  const auto* const last =
      std::to_chars(
          buf.data(), buf.data() + buf.size(), v, std::chars_format::scientific)
          .ptr;
  const std::string_view sci {buf.data(), last};
  const auto epos = sci.rfind('e');
  int exponent = 0;
  std::from_chars(sci.data() + epos + 2, last, exponent);
  if (sci[epos + 1] == '-') {
    exponent = -exponent;
  }
  if (exponent < -6 || exponent >= max_int_digits) {
    put(sci.substr(0, epos));
    *out++ = 'e';
    *out++ = exponent < 0 ? '-' : '+';
    return std::to_chars(out, out + 4, exponent < 0 ? -exponent : exponent).ptr;
  }
  // the digits after the first one
  const auto rest = epos > 1 ? sci.substr(2, epos - 2) : std::string_view {};
  if (exponent < 0) {
    put(std::string_view {"0.00000"}.substr(
        0, static_cast<std::size_t>(1 - exponent)));
    *out++ = sci.front();
    put(rest);
    return out;
  }
  *out++ = sci.front();
  const auto whole = static_cast<std::size_t>(exponent);
  if (rest.size() <= whole) {
    put(rest);
    return std::ranges::fill_n(
        out, static_cast<std::ptrdiff_t>(whole - rest.size()), '0');
  }
  put(rest.substr(0, whole));
  *out++ = '.';
  put(rest.substr(whole));
  return out;
}

}  // namespace gtopt
