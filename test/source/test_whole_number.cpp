// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_whole_number.cpp
 * @brief     parse_whole_number: the whole field or nothing
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Used by the MIP-start dump reader (column indices: `std::stoi` read
 * "12abc" as column 12) and the solver parameter-file tolerance lookup
 * (`std::stod` read "1e-6x" as 1e-6)..
 */

#include <cstdint>
#include <limits>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/whole_number.hpp>

using namespace gtopt;

TEST_CASE("parse_whole_number: integers")  // NOLINT
{
  CHECK(parse_whole_number<int>("12").value_or(-1) == 12);
  CHECK(parse_whole_number<int>("+12").value_or(-1) == 12);
  CHECK(parse_whole_number<int>("-3").value_or(0) == -3);
  CHECK(parse_whole_number<int>("2147483647").value_or(0)
        == std::numeric_limits<int>::max());
  for (const std::string_view bad :
       {
           "12abc",
           "1.5",
           "1e3",
           "",
           "+",
           "-",
           "+-1",
           " 1",
           "1 ",
           "0x10",
           "2147483648",
           "-2147483649",
       })
  {
    CAPTURE(bad);
    CHECK_FALSE(parse_whole_number<int>(bad).has_value());
  }
  CHECK(parse_whole_number<std::uint64_t>("18446744073709551615").has_value());
  CHECK_FALSE(
      parse_whole_number<std::uint64_t>("18446744073709551616").has_value());
  CHECK_FALSE(parse_whole_number<std::uint64_t>("-1").has_value());
}

TEST_CASE("parse_whole_number: reals")  // NOLINT
{
  CHECK(parse_whole_number<double>("1e-6").value_or(0.0)
        == doctest::Approx(1e-6));
  CHECK(parse_whole_number<double>("+0.5").value_or(0.0)
        == doctest::Approx(0.5));
  for (const std::string_view bad :
       {"1e-6x", "1e", "1.5.2", "", "0x1p3", "1e400"})
  {
    CAPTURE(bad);
    CHECK_FALSE(parse_whole_number<double>(bad).has_value());
  }
}
