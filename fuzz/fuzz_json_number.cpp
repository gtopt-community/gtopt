// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_json_number.cpp
 * @brief     libFuzzer target: differential check of JSON real parsing
 *            against std::from_chars (correctly rounded)
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A real read off by an ulp is a silent wrong value, never a crash, so the
 * parse-only targets cannot see it (#976: daw's default policy
 * read `0.23076923076923078` as `0.2307692307692307`).  This target takes
 * the input as one JSON number token and, when it is a valid in-range
 * number, compares the bits of
 *
 *  - the typed read (`from_json<std::vector<double>>` under
 *    `StrictParsePolicy`, the planning parse), and
 *  - the lazy read of the document walkers (run policy, manifests,
 *    certificates, cut audits: `gtopt::JsonValue`)
 *
 * with `std::from_chars`.  Any difference is a `__builtin_trap()`.
 */

#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_parse_policy.hpp>

#include "fuzz_common.hpp"

namespace gtopt::fuzz
{
namespace
{

/// The walkers' lazy value type (exact reals, #976).
using WalkerValue = gtopt::JsonValue;

/// True when @p v is one RFC 8259 number token.
[[nodiscard]] constexpr bool is_json_number(std::string_view v) noexcept
{
  std::size_t i = 0;
  const auto digit = [&v](std::size_t k) noexcept
  { return k < v.size() && v[k] >= '0' && v[k] <= '9'; };
  const auto digits = [&](std::size_t k) noexcept
  {
    while (digit(k)) {
      ++k;
    }
    return k;
  };
  if (i < v.size() && v[i] == '-') {
    ++i;
  }
  if (!digit(i)) {
    return false;
  }
  i = v[i] == '0' ? i + 1 : digits(i);
  if (i < v.size() && v[i] == '.') {
    if (!digit(i + 1)) {
      return false;
    }
    i = digits(i + 1);
  }
  if (i < v.size() && (v[i] == 'e' || v[i] == 'E')) {
    ++i;
    if (i < v.size() && (v[i] == '+' || v[i] == '-')) {
      ++i;
    }
    if (!digit(i)) {
      return false;
    }
    i = digits(i);
  }
  return i == v.size();
}

/// Longest token checked: real-world numbers are far shorter, and a long
/// significand only exercises daw's strtod fallback.
constexpr std::size_t max_token = 400;

[[nodiscard]] bool same_bits(double a, double b) noexcept
{
  return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

}  // namespace
}  // namespace gtopt::fuzz

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  using namespace gtopt::fuzz;
  const auto token = as_text(data, size);
  if (token.size() > max_token || !is_json_number(token)) {
    return 0;
  }
  double expected = 0.0;
  const auto res =
      std::from_chars(token.data(), token.data() + token.size(), expected);
  if (res.ec != std::errc {} || res.ptr != token.data() + token.size()
      || !std::isfinite(expected))
  {
    return 0;  // out of range: gtopt rejects it before daw (json_strict)
  }

  // Typed read: the planning parse policy.
  std::string array = "[";
  array.append(token);
  array.append("]");
  try {
    const auto values = daw::json::from_json<std::vector<double>>(
        gtopt::json_document(array), gtopt::StrictParsePolicy);
    if (values.size() != 1 || !same_bits(values.front(), expected)) {
      __builtin_trap();
    }
  } catch (const std::exception&) {
    __builtin_trap();  // a valid number must parse
  }

  // Lazy read: the document walkers.
  std::string object = R"({"x":)";
  object.append(token);
  object.append("}\n");
  try {
    const WalkerValue doc {daw::string_view {object.data(), object.size()}};
    if (!same_bits(doc["x"].as<double>(), expected)) {
      __builtin_trap();
    }
  } catch (const std::exception&) {
    __builtin_trap();
  }
  return 0;
}
