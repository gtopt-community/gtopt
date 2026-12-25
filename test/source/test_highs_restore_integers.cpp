// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_highs_restore_integers.cpp
 * @brief     HiGHS backend: bulk integrality restore
 * @date      2026-12-20
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `HighsSolverBackend::restore_integers` restores integrality with one
 * `changeColsIntegrality` call (the per-column default made HiGHS rescan
 * its integrality vector on every column: quadratic on a weekly UC).  The
 * input may be unsorted and hold duplicates.
 */

#include <cmath>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

TEST_CASE(  // NOLINT
    "HiGHS restore_integers: one bulk call, unsorted / duplicate input")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("Skipping: no HiGHS plugin");
    return;
  }
  auto backend = reg.create("highs");
  REQUIRE(backend != nullptr);
  const double inf = backend->infinity();
  // min x0 + x1 + x2 + x3   s.t.   x0 + x1 + x2 + x3 >= 2.5,  0 <= x <= 1
  const std::vector<int> matbeg {
      0,
      1,
      2,
      3,
      4,
  };
  const std::vector<int> matind {
      0,
      0,
      0,
      0,
  };
  const std::vector<double> matval {
      1.0,
      1.0,
      1.0,
      1.0,
  };
  const std::vector<double> collb {
      0.0,
      0.0,
      0.0,
      0.0,
  };
  const std::vector<double> colub {
      1.0,
      1.0,
      1.0,
      1.0,
  };
  const std::vector<double> obj {
      1.0,
      1.0,
      1.0,
      1.0,
  };
  const std::vector<double> rowlb {
      2.5,
  };
  const std::vector<double> rowub {
      inf,
  };
  backend->load_problem(4,
                        1,
                        matbeg.data(),
                        matind.data(),
                        matval.data(),
                        collb.data(),
                        colub.data(),
                        obj.data(),
                        rowlb.data(),
                        rowub.data());
  for (int j = 0; j < 4; ++j) {
    backend->set_integer(j);
  }
  CHECK(backend->relax_all_integers() == 4);
  for (int j = 0; j < 4; ++j) {
    CHECK_FALSE(backend->is_integer(j));
  }
  // Unsorted, with a duplicate: columns 3 and 0 only.
  const std::vector<int> cols {
      3,
      0,
      3,
  };
  CHECK(backend->restore_integers(cols) == 3);
  CHECK(backend->is_integer(0));
  CHECK_FALSE(backend->is_integer(1));
  CHECK_FALSE(backend->is_integer(2));
  CHECK(backend->is_integer(3));
  CHECK(backend->restore_integers({}) == 0);

  // The MIP sees them: with x0, x3 integer the optimum is still 2.5 (x1,
  // x2 continuous), and x0, x3 are integral.
  SolverOptions so;
  so.log_level = 0;
  backend->apply_options(so);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.5));
  const double* x = backend->col_solution();
  REQUIRE(x != nullptr);
  CHECK(std::abs(x[0] - std::round(x[0])) <= 1e-6);
  CHECK(std::abs(x[3] - std::round(x[3])) <= 1e-6);
}
