// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_mip_start.cpp
 * @brief     A buffered cuOpt MIP start applies to MIP solves only (no GPU)
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The fixed-integer LP of a proven MIP start runs with the start still
 * buffered; the plugin must not hand that pure LP to cuOptAddMIPStart nor
 * force its presolve OFF for it (cuopt_mip_start.hpp).
 */

#include <cstddef>

#include <doctest/doctest.h>
#include <gtopt/cuopt_mip_start.hpp>

using namespace gtopt;

TEST_CASE("cuOpt MIP start - applies to a MIP with a buffered start")  // NOLINT
{
  CHECK(cuopt_mip_start_applies(/*is_mip_model=*/true, 1));
  CHECK(cuopt_mip_start_applies(/*is_mip_model=*/true, 61698));
}

TEST_CASE(  // NOLINT
    "cuOpt MIP start - never applies to an LP, buffered start or not")
{
  // the fixed-integer LP of a proven start: integers relaxed, start kept
  CHECK_FALSE(cuopt_mip_start_applies(/*is_mip_model=*/false, 61698));
  CHECK_FALSE(cuopt_mip_start_applies(/*is_mip_model=*/false, 1));
  CHECK_FALSE(cuopt_mip_start_applies(/*is_mip_model=*/false, 0));
}

TEST_CASE("cuOpt MIP start - no start buffered, nothing applies")  // NOLINT
{
  CHECK_FALSE(cuopt_mip_start_applies(/*is_mip_model=*/true, 0));
}

TEST_CASE("cuOpt MIP start - the policy is constexpr")  // NOLINT
{
  static_assert(
      cuopt_mip_start_applies(/*is_mip_model=*/true, std::size_t {2}));
  static_assert(
      !cuopt_mip_start_applies(/*is_mip_model=*/false, std::size_t {2}));
  CHECK(true);
}
