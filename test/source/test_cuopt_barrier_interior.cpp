// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_barrier_interior.cpp
 * @brief     Lone-barrier interior-point warning of the cuOpt plugin.
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure policy (no GPU): which `GTOPT_CUOPT_METHOD` value selects cuOpt's
 * lone barrier, and when the plugin warns that cuOpt 26.10.1 returns the
 * barrier interior point instead of the crossover vertex.
 */

#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/cuopt_barrier_interior.hpp>

using namespace gtopt;

TEST_CASE("cuOpt barrier interior - env value selects lone barrier")  // NOLINT
{
  CHECK(std::string_view {k_cuopt_method_env} == "GTOPT_CUOPT_METHOD");
  CHECK(cuopt_method_env_selects_barrier("barrier"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("concurrent"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("pdlp"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("primal"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("dual"));
  CHECK_FALSE(cuopt_method_env_selects_barrier(""));
  CHECK_FALSE(cuopt_method_env_selects_barrier("Barrier"));
}

TEST_CASE(
    "cuOpt barrier interior - warning only for barrier + crossover")  // NOLINT
{
  SUBCASE("lone barrier with crossover warns")
  {
    const auto msg = cuopt_barrier_interior_warning(/*lone_barrier=*/true,
                                                    /*crossover=*/true);
    REQUIRE(msg.has_value());
    const std::string text = msg.value_or("");
    CHECK(text.find("GTOPT_CUOPT_METHOD=barrier") != std::string::npos);
    CHECK(text.find("26.10.1") != std::string::npos);
    CHECK(text.find("interior") != std::string::npos);
    CHECK(text.find("concurrent") != std::string::npos);
    CHECK(text.find("1.4.0 CHANGELOG") != std::string::npos);
  }
  SUBCASE("barrier without crossover: interior is what was asked")
  {
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/true,
                                               /*crossover=*/false)
                    .has_value());
  }
  SUBCASE("any other method never warns")
  {
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/false,
                                               /*crossover=*/true)
                    .has_value());
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/false,
                                               /*crossover=*/false)
                    .has_value());
  }
}
