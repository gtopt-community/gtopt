// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_sweep_selection.cpp
 * @brief     $GTOPT_TEST_SOLVERS: an explicit list never passes silently
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * With an explicit `GTOPT_TEST_SOLVERS=cuopt` and the
 * cuOpt plugin dropped (build-tag mismatch), every solver_matrix test ran
 * nothing and passed.  A named solver whose plugin is not loaded must fail
 * the sweep; `all` and the default pick keep skipping what is missing.
 */

#include <stdexcept>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/solver_registry.hpp>

#include "config_test_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

TEST_CASE("solver sweep - an explicit list naming a missing solver throws")
{
  const test::config::ScopedEnv env {
      solver_test::test_solvers_env,
      std::string {"no_such_solver_1087"},
  };
  bool threw = false;
  try {
    std::ignore = solver_test::sweep_solvers();
  } catch (const std::runtime_error& e) {
    threw = true;
    CHECK(std::string {e.what()}.contains("no_such_solver_1087"));
  }
  CHECK(threw);
}

TEST_CASE("solver sweep - a missing name fails even next to a loaded one")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const auto available = reg.available_solvers();
  REQUIRE_FALSE(available.empty());
  const test::config::ScopedEnv env {
      solver_test::test_solvers_env,
      available.front() + ",no_such_solver_1087",
  };
  CHECK_THROWS_AS(std::ignore = solver_test::sweep_solvers(),
                  std::runtime_error);
}

TEST_CASE("solver sweep - loaded names, all and the default pick never throw")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const auto available = reg.available_solvers();
  REQUIRE_FALSE(available.empty());

  SUBCASE("an explicit list of loaded solvers runs exactly those")
  {
    const test::config::ScopedEnv env {
        solver_test::test_solvers_env,
        available.front(),
    };
    const auto picked = solver_test::sweep_solvers();
    REQUIRE(picked.size() == 1);
    CHECK(picked.front() == available.front());
  }

  SUBCASE("a loaded solver the sweep excludes is skipped, not an error")
  {
    const test::config::ScopedEnv env {
        solver_test::test_solvers_env,
        available.front(),
    };
    std::vector<std::string> picked;
    CHECK_NOTHROW(picked = solver_test::sweep_solvers({available.front()}));
    CHECK(picked.empty());
  }

  SUBCASE("all")
  {
    const test::config::ScopedEnv env {
        solver_test::test_solvers_env,
        std::string {"all"},
    };
    CHECK_NOTHROW(std::ignore = solver_test::sweep_solvers());
  }

  SUBCASE("unset: the default single pick")
  {
    const test::config::ScopedEnv env {
        solver_test::test_solvers_env,
        std::nullopt,
    };
    CHECK_NOTHROW(std::ignore = solver_test::sweep_solvers());
  }
}
