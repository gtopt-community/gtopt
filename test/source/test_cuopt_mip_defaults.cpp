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
#include <gtopt/cuopt_version.hpp>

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

TEST_CASE("cuOpt CPU threads - a MIP gets at least two")  // NOLINT
{
  CHECK(cuopt_cpu_threads(1, true) == 2);
  CHECK(cuopt_cpu_threads(2, true) == 2);
  CHECK(cuopt_cpu_threads(8, true) == 8);
  CHECK(cuopt_cpu_threads(1, false) == 1);
  CHECK(cuopt_cpu_threads(8, false) == 8);
}

TEST_CASE("cuOpt MIP bound - not trusted with knapsack cuts on")  // NOLINT
{
  // From 26.10 on, 26.12 included: only 0 is off.
  for (const int minor : {10, 11, 12}) {
    CAPTURE(minor);
    CHECK(cuopt_mip_bound_is_trusted(0, 26, minor));
    CHECK_FALSE(cuopt_mip_bound_is_trusted(1, 26, minor));
    CHECK_FALSE(cuopt_mip_bound_is_trusted(-1, 26, minor));  // automatic
    CHECK_FALSE(cuopt_mip_bound_is_trusted({}, 26, minor));  // not readable
  }
  CHECK_FALSE(cuopt_mip_bound_is_trusted(1, 27, 2));
  CHECK(cuopt_mip_bound_is_trusted(0, 27, 2));
  // Before the release with the error.
  CHECK(cuopt_mip_bound_is_trusted(-1, 26, 8));

  const auto text = cuopt_mip_bound_untrusted_message("26.10.1");
  CHECK(text.contains("26.10.1"));
  CHECK(text.contains("mip_knapsack_cuts 0"));
}

TEST_CASE("cuOpt MIP bound - releases without a confirmed fix")  // NOLINT
{
  const auto trusted = [](std::string_view version)
  {
    const auto gate = cuopt_gate_version(
        parse_cuopt_version(version).value_or(CuOptVersion {}));
    return cuopt_mip_bound_is_trusted(-1, gate.major, gate.minor);
  };
  CHECK_FALSE(trusted("26.10.1"));
  CHECK_FALSE(trusted("26.12.0a93"));
  CHECK_FALSE(trusted("26.12.0"));
}
