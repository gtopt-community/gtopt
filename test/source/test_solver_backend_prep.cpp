// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_backend_prep.cpp
 * @brief     SolverBackendPrep: the state the solver plugins replay
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <doctest/doctest.h>
#include <gtopt/solver_backend_prep.hpp>

using namespace gtopt;

TEST_CASE("SolverBackendPrep kappa_mode")  // NOLINT
{
  SUBCASE("no options applied yet: estimate")
  {
    const SolverBackendPrep prep {};
    CHECK(prep.kappa_mode() == KappaMode::estimate);
    CHECK(prep.log_filename.empty());
    CHECK(prep.log_level == 0);
    CHECK(prep.prob_name.empty());
  }

  SUBCASE("options without kappa_mode: estimate")
  {
    const SolverBackendPrep prep {.options = SolverOptions {}};
    CHECK(prep.kappa_mode() == KappaMode::estimate);
  }

  SUBCASE("options name the mode")
  {
    for (const auto mode :
         {KappaMode::off, KappaMode::estimate, KappaMode::exact})
    {
      SolverOptions opts;
      opts.kappa_mode = mode;
      const SolverBackendPrep prep {.options = opts};
      CHECK(prep.kappa_mode() == mode);
    }
  }
}
