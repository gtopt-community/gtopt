/**
 * @file      whole_number.hpp
 * @brief     Parse a whole text field as a number (no partial prefix)
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `std::stoi` / `std::stod` / `strtod` stop at the first character they
 * cannot use and return the prefix: `"12abc"` reads as 12, `"1e-6x"` as
 * 1e-6.  `parse_whole_number` takes the whole field or nothing.
 */

#pragma once

#include <charconv>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>

namespace gtopt
{

/// @p text as a number of type @p T (`std::from_chars`, one leading `+`
/// allowed), or nullopt when any character is left over, nothing is a
/// number, or the value is outside the range of @p T.
template<typename T>
[[nodiscard]] std::optional<T> parse_whole_number(
    std::string_view text) noexcept
{
  if (text.size() > 1 && text.front() == '+' && text[1] != '-') {
    text.remove_prefix(1);
  }
  T value {};
  const auto* const first = std::to_address(text.begin());
  const auto* const last = std::to_address(text.end());
  const auto [ptr, ec] = std::from_chars(first, last, value);
  if (text.empty() || ec != std::errc {} || ptr != last) {
    return std::nullopt;
  }
  return value;
}

}  // namespace gtopt
