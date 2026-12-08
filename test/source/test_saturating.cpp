// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_saturating.cpp
 * @brief     gtopt::add_sat on libstdc++ 15 (std::add_sat) and 16
 *            (std::saturating_add)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstddef>
#include <cstdint>
#include <limits>

#include <doctest/doctest.h>
#include <gtopt/saturating.hpp>

TEST_CASE("gtopt::add_sat saturates")  // NOLINT
{
  constexpr auto big = std::numeric_limits<std::int32_t>::max();
  CHECK(gtopt::add_sat(big, 1) == big);
  CHECK(gtopt::add_sat(std::int32_t {2}, std::int32_t {3}) == 5);
  CHECK(gtopt::add_sat(std::numeric_limits<std::int64_t>::min(),
                       std::int64_t {-1})
        == std::numeric_limits<std::int64_t>::min());
  CHECK(gtopt::add_sat(std::size_t {7}, std::numeric_limits<std::size_t>::max())
        == std::numeric_limits<std::size_t>::max());
}
