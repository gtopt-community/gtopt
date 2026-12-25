// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_number_text.cpp
 * @brief     Shortest number text: layout, special values, round trip
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <system_error>

#include <doctest/doctest.h>
#include <gtopt/number_text.hpp>

using namespace gtopt;

namespace
{

template<typename T>
[[nodiscard]] std::string number_of(T v, int digits = csv_max_int_digits)
{
  std::array<char, number_text_capacity> buf {};
  return {buf.data(), write_shortest_number(buf.data(), v, digits)};
}

}  // namespace

TEST_CASE("write_shortest_number layout")  // NOLINT
{
  CHECK(number_of(0.0) == "0");
  CHECK(number_of(-0.0) == "-0");
  CHECK(number_of(1.0) == "1");
  CHECK(number_of(-1.25) == "-1.25");
  CHECK(number_of(0.1) == "0.1");
  CHECK(number_of(100000.0) == "100000");
  CHECK(number_of(1234567890.0) == "1234567890");
  CHECK(number_of(9999999999.5) == "9999999999.5");
  CHECK(number_of(1e10) == "1e+10");
  CHECK(number_of(1.5e10) == "1.5e+10");
  CHECK(number_of(1e-6) == "0.000001");
  CHECK(number_of(1.5e-5) == "0.000015");
  CHECK(number_of(1e-7) == "1e-7");
  CHECK(number_of(-1.5e-300) == "-1.5e-300");
  CHECK(number_of(0.1F) == "0.1");
  CHECK(number_of(16777216.0F) == "16777216");

  CHECK(number_of(1e20, ecmascript_max_int_digits) == "100000000000000000000");
  CHECK(number_of(1e21, ecmascript_max_int_digits) == "1e+21");
}

TEST_CASE("write_shortest_number special values")  // NOLINT
{
  using D = std::numeric_limits<double>;
  CHECK(number_of(D::quiet_NaN()) == "nan");
  CHECK(number_of(-D::quiet_NaN()) == "nan");
  CHECK(number_of(D::infinity()) == "inf");
  CHECK(number_of(-D::infinity()) == "-inf");
  CHECK(number_of(D::denorm_min()) == "5e-324");
  CHECK(number_of(D::max()) == "1.7976931348623157e+308");
  CHECK(number_of(-D::max(), 21).size() <= number_text_capacity);
}

TEST_CASE("write_shortest_number round trip of random bits")  // NOLINT
{
  // NOLINTNEXTLINE(bugprone-random-generator-seed)
  std::mt19937_64 rng(20261223);
  int bad = 0;
  for (int k = 0; k < 200'000; ++k) {
    // half over all magnitudes, half in the plain range
    auto v = std::bit_cast<double>(static_cast<std::uint64_t>(rng()));
    if (k % 2 == 0) {
      v = std::ldexp(static_cast<double>(rng() >> 11U), -(k % 90));
    }
    if (!std::isfinite(v)) {
      continue;
    }
    for (const int digits : {csv_max_int_digits, ecmascript_max_int_digits}) {
      const auto s = number_of(v, digits);
      double back = 0.0;
      const auto r = std::from_chars(s.data(), s.data() + s.size(), back);
      bad += r.ec != std::errc {} || r.ptr != s.data() + s.size()
              || std::bit_cast<std::uint64_t>(back)
                  != std::bit_cast<std::uint64_t>(v)
              || s.size() > number_text_capacity
          ? 1
          : 0;
    }
  }
  CHECK(bad == 0);
}
