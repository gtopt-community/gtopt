// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_presolve_infeasible_per_solver.cpp
 * @brief     An LP that presolve proves infeasible is never reported optimal.
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * internal #1082: cuOpt 26.10.1's PSLP presolver drops a row that is
 * infeasible at its implied bounds and reports OPTIMAL (objective 5520000)
 * on `cases/lng_econ_room_hard_infeasible`; HiGHS and CPLEX presolve say
 * "Infeasible".  The fixture is that case delta-debugged to 4 rows x 6
 * columns (an LNG tank chain that must burn more gas than the plant can):
 *
 *   r0:  g1 + g3                    = 0     -> g1 = g3 = 0
 *   r1:  g1 + e1/504 - eini/504     = 0     eini fixed 320000 -> e1 = 320000
 *   r2:  -e1/1680 + e2/1680         = 0     -> e2 = 320000
 *   r3:  -e2/504 + g13              = 0     -> g13 = 634.9 > 400 = ub
 *
 * Every LP backend of the sweep must not report it optimal.
 */

#include <array>

#include <doctest/doctest.h>
#include <gtopt/cuopt_presolve_default.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_registry.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int presolve_infeasible_ncols = 6;
constexpr int presolve_infeasible_nrows = 4;
constexpr double inv504 = 0.001984126984126984;
constexpr double inv1680 = 0.00059523809523809529;
constexpr double almost_one = 0.99999999999999989;

void load_presolve_infeasible_lp(SolverBackend& b)
{
  // Columns: g1, g3, eini, e1, e2, g13 (column-major).
  const std::array<int, presolve_infeasible_ncols + 1> matbeg {
      0,
      2,
      3,
      4,
      6,
      8,
      9,
  };
  const std::array<int, 9> matind {
      0,
      1,
      0,
      1,
      1,
      2,
      2,
      3,
      3,
  };
  const std::array<double, 9> matval {
      1.0,
      almost_one,
      1.0,
      -inv504,
      inv504,
      -inv1680,
      inv1680,
      -inv504,
      almost_one,
  };
  const std::array<double, presolve_infeasible_ncols> collb {
      0.0,
      0.0,
      320000.0,
      0.0,
      0.0,
      0.0,
  };
  const std::array<double, presolve_infeasible_ncols> colub {
      400.0,
      300.0,
      320000.0,
      400000.0,
      400000.0,
      400.0,
  };
  const std::array<double, presolve_infeasible_ncols> obj {
      504.0,
      0.0,
      0.0,
      0.0,
      0.0,
      504.0,
  };
  const std::array<double, presolve_infeasible_nrows> rowlb {
      0.0,
      0.0,
      0.0,
      0.0,
  };
  const std::array<double, presolve_infeasible_nrows> rowub {
      0.0,
      0.0,
      0.0,
      0.0,
  };
  b.load_problem(presolve_infeasible_ncols,
                 presolve_infeasible_nrows,
                 matbeg.data(),
                 matind.data(),
                 matval.data(),
                 collb.data(),
                 colub.data(),
                 obj.data(),
                 rowlb.data(),
                 rowub.data());
}

}  // namespace

TEST_CASE(  // NOLINT
    "LP infeasible at implied bounds is never reported optimal (per solver)"
    * doctest::test_suite("solver_matrix"))
{
  auto& reg = SolverRegistry::instance();
  bool tested_any = false;
  for (const auto& name : solver_test::sweep_solvers()) {
    CAPTURE(name);
    const bool ran = solver_test::run_or_skip_license(
        [&]
        {
          auto b = reg.create(name);
          REQUIRE(b != nullptr);
          load_presolve_infeasible_lp(*b);
          b->initial_solve();
          CHECK_FALSE(b->is_proven_optimal());
        });
    tested_any = tested_any || ran;
  }
  if (!tested_any) {
    MESSAGE("no LP solver available — skipping");
  }
}

TEST_CASE("cuOpt default presolve - by version and model kind")  // NOLINT
{
  // internal #1082: 26.10's PSLP reports infeasible LPs optimal and
  // PAPILO + PDLP + crossover crashes, so LPs run unpresolved before 26.12
  // and with PSLP (fixed upstream) from 26.12 on.
  CHECK(cuopt_default_presolve(/*is_mip=*/false, 26, 10)
        == k_cuopt_presolve_off);
  CHECK(cuopt_default_presolve(/*is_mip=*/false, 26, 11)
        == k_cuopt_presolve_off);
  CHECK(cuopt_default_presolve(/*is_mip=*/false, 25, 12)
        == k_cuopt_presolve_off);
  CHECK(cuopt_default_presolve(/*is_mip=*/false, 26, 12)
        == k_cuopt_presolve_pslp);
  CHECK(cuopt_default_presolve(/*is_mip=*/false, 27, 0)
        == k_cuopt_presolve_pslp);
  // MIPs keep cuOpt's own default (PAPILO, no crossover step).
  CHECK(cuopt_default_presolve(/*is_mip=*/true, 26, 10)
        == k_cuopt_presolve_default);
  CHECK(cuopt_default_presolve(/*is_mip=*/true, 26, 12)
        == k_cuopt_presolve_default);
  static_assert(cuopt_default_presolve(/*is_mip=*/false, 26, 10) == 0);
  static_assert(cuopt_default_presolve(/*is_mip=*/false, 26, 12) == 2);
}
