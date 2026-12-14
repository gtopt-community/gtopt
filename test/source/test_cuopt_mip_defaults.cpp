// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_mip_defaults.cpp
 * @brief     Built-in cuOpt MIP defaults: knapsack cuts off (#1082).
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure policy (no GPU): the cuOpt plugin prepends `mip_knapsack_cuts 0`
 * to the tuning-file pairs for MIP solves only, and an explicit value in
 * cuopt.cfg / cuopt.prm wins.
 */

#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/cuopt_mip_defaults.hpp>

using namespace gtopt;

TEST_CASE("cuOpt MIP defaults - knapsack key and note")  // NOLINT
{
  CHECK(k_cuopt_mip_knapsack_cuts == "mip_knapsack_cuts");
  CHECK(k_cuopt_knapsack_off_note
        == "cuOpt MIP: knapsack cuts disabled (cuOpt 26.10 invalid-bound bug, "
           "#1082)");
}

TEST_CASE("cuOpt MIP defaults - MIP sets knapsack cuts to 0")  // NOLINT
{
  SUBCASE("empty tuning file")
  {
    SolverCfgPairs pairs;
    CHECK(apply_cuopt_mip_defaults(pairs, /*is_mip=*/true));
    REQUIRE(pairs.size() == 1);
    CHECK(pairs.front().first == "mip_knapsack_cuts");
    CHECK(cuopt_effective_param(pairs, k_cuopt_mip_knapsack_cuts).value_or("")
          == "0");
  }

  SUBCASE("other file keys are kept, default goes first")
  {
    SolverCfgPairs pairs {
        {"mip_mir_cuts", "1"},
        {"time_limit", "60"},
    };
    CHECK(apply_cuopt_mip_defaults(pairs, /*is_mip=*/true));
    REQUIRE(pairs.size() == 3);
    CHECK(pairs.front().first == "mip_knapsack_cuts");
    CHECK(pairs[1].first == "mip_mir_cuts");
    CHECK(pairs[2].first == "time_limit");
    CHECK(cuopt_effective_param(pairs, k_cuopt_mip_knapsack_cuts).value_or("")
          == "0");
    CHECK(cuopt_effective_param(pairs, "time_limit").value_or("") == "60");
  }
}

TEST_CASE("cuOpt MIP defaults - LP solves are untouched")  // NOLINT
{
  SolverCfgPairs pairs {
      {"presolve", "2"},
  };
  CHECK_FALSE(apply_cuopt_mip_defaults(pairs, /*is_mip=*/false));
  REQUIRE(pairs.size() == 1);
  CHECK_FALSE(
      cuopt_effective_param(pairs, k_cuopt_mip_knapsack_cuts).has_value());
}

TEST_CASE("cuOpt MIP defaults - explicit native override wins")  // NOLINT
{
  SUBCASE("file re-enables knapsack cuts (auto)")
  {
    SolverCfgPairs pairs {
        {"mip_knapsack_cuts", "-1"},
    };
    CHECK_FALSE(apply_cuopt_mip_defaults(pairs, /*is_mip=*/true));
    REQUIRE(pairs.size() == 1);
    CHECK(cuopt_effective_param(pairs, k_cuopt_mip_knapsack_cuts).value_or("")
          == "-1");
  }

  SUBCASE("file sets it among other keys")
  {
    SolverCfgPairs pairs {
        {"mip_flow_cover_cuts", "0"},
        {"mip_knapsack_cuts", "1"},
    };
    CHECK_FALSE(apply_cuopt_mip_defaults(pairs, /*is_mip=*/true));
    CHECK(pairs.size() == 2);
    CHECK(cuopt_effective_param(pairs, k_cuopt_mip_knapsack_cuts).value_or("")
          == "1");
  }

  SUBCASE("last occurrence wins, as with sequential cuOptSetParameter")
  {
    const SolverCfgPairs pairs {
        {"mip_knapsack_cuts", "0"},
        {"mip_knapsack_cuts", "-1"},
    };
    CHECK(cuopt_effective_param(pairs, k_cuopt_mip_knapsack_cuts).value_or("")
          == "-1");
  }
}
