// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_integrality_leak.cpp
 * @brief     Big-M integrality leak: fixed pass at ROUNDED integers and the
 *            `solver_options.integrality_tolerance` option (#1167)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A LineCommitment KVL disjunction has big-M = 2·theta_max (12.57 rad).
 * CPLEX accepts a binary within `EPINT` = 1e-5 of an integer, so a closed
 * line at u = 1 − δ broke Kirchhoff by M·δ / x_τ (2.56 MW on the fqs9-nq06
 * brigande case), and `CPXPROB_FIXEDMILP` fixed u at the unrounded value,
 * while the portable fixed pass pins `std::round(u)`.
 *
 * Closed-form fixture (one binary u, one continuous x):
 *
 *   min  −x − 1000 u
 *   s.t.  x + 2e6 u ≤ 2e6          (big-M: u = 1 forces x = 0)
 *         0 ≤ x ≤ 10,  u ∈ {0, 1}
 *
 *   True MIP optimum: u = 1, x = 0, obj = −1000 (u = 0 gives −10).
 *   Leaky "optimum": u = 1 − 5e-6 (inside EPINT 1e-5), x = 10,
 *   obj = −1009.995 — the LP-relaxation vertex.  Presolve is off so the
 *   big-M is not tightened away.
 */

#include <cmath>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

void build_leak_mip(LinearInterface& lp, ColIndex& x, ColIndex& u, RowIndex& r)
{
  x = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = -1.0,
  });
  u = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = -1000.0,
  });
  lp.set_integer(u);
  SparseRow row;
  row[x] = 1.0;
  row[u] = 2.0e6;
  row.less_equal(2.0e6);
  r = lp.add_row(row);
}

}  // namespace

TEST_CASE("integrality leak - fixed pass pins rounded integers"
          * doctest::test_suite("solver_matrix"))  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  bool tested_any = false;
  for (const auto& name : gtopt::solver_test::select_sweep_solvers(
           [&](const std::string& n) { return reg.supports_mip(n); }))
  {
    if (!reg.supports_mip(name)) {
      continue;
    }
    tested_any = true;
    CAPTURE(name);

    LinearInterface lp(name);
    ColIndex x {};
    ColIndex u {};
    RowIndex row {};
    build_leak_mip(lp, x, u, row);

    // Solver-default integrality tolerance: the incumbent MAY be the leaky
    // vertex (CPLEX) or the true optimum (solvers with a tighter default).
    const SolverOptions opts {
        .presolve = false,
    };
    auto solved = lp.initial_solve(opts);
    REQUIRE(solved.has_value());
    REQUIRE(lp.is_optimal());
    {
      const auto sol = lp.get_col_sol();
      MESSAGE("incumbent u = " << sol[u] << ", x = " << sol[x]);
    }

    // The fixed pass must publish the plan at the ROUNDED integers on
    // every backend: u = 1 exactly, so the big-M row forces x = 0.
    auto fix = lp.fix_integers_and_resolve(opts);
    REQUIRE(fix.has_value());
    REQUIRE_FALSE(fix->bailed);
    CHECK(fix->fixed_columns == 1);
    REQUIRE(lp.is_optimal());
    const auto sol = lp.get_col_sol();
    CHECK(sol[u] == doctest::Approx(1.0).epsilon(1e-12));
    CHECK(sol[x] == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(lp.get_obj_value() == doctest::Approx(-1000.0).epsilon(1e-9));
    // The big-M row holds with u = 1: x + 2e6·u ≤ 2e6  ⇒  x ≤ 0.
    CHECK(sol[x] + (2.0e6 * sol[u]) <= doctest::Approx(2.0e6));
    // The big-M row holds x at 0, so it carries the price of x (cost -1 per
    // unit); a column that left the LP still has a finite reduced cost.
    const auto rc = lp.get_col_cost();
    const auto dual = lp.get_row_dual();
    CHECK(std::isfinite(rc[u]));
    CHECK(std::abs(rc[u]) < 1.0e20);
    CHECK((rc[x] + dual[row]) == doctest::Approx(-1.0).epsilon(1e-9));
  }
  if (!tested_any) {
    MESSAGE("no MIP-capable solver plugin loaded — skipping");
  }
}

TEST_CASE("integrality leak - integrality_tolerance forbids the leaky plan"
          * doctest::test_suite("solver_matrix"))  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  bool tested_any = false;
  for (const auto& name : gtopt::solver_test::select_sweep_solvers(
           [&](const std::string& n) { return reg.supports_mip(n); }))
  {
    // Mapped backends only (others ignore the option, see SolverOptions).
    if (!reg.supports_mip(name)
        || (name != "cplex" && name != "highs" && name != "gurobi"))
    {
      continue;
    }
    tested_any = true;
    CAPTURE(name);

    LinearInterface lp(name);
    ColIndex x {};
    ColIndex u {};
    RowIndex row {};
    build_leak_mip(lp, x, u, row);

    const SolverOptions opts {
        .presolve = false,
        .integrality_tolerance = 1e-9,
    };
    auto solved = lp.initial_solve(opts);
    REQUIRE(solved.has_value());
    REQUIRE(lp.is_optimal());
    // The MIP itself (before any fixed pass) is the true optimum.
    const auto sol = lp.get_col_sol();
    CHECK(sol[u] == doctest::Approx(1.0).epsilon(1e-9));
    CHECK(sol[x] == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(lp.get_obj_value() == doctest::Approx(-1000.0).epsilon(1e-6));
  }
  if (!tested_any) {
    MESSAGE("no CPLEX / HiGHS / Gurobi plugin loaded — skipping");
  }
}

TEST_CASE("SolverOptions integrality_tolerance merge and overlay")  // NOLINT
{
  SUBCASE("unset by default")
  {
    const SolverOptions so;
    CHECK_FALSE(so.integrality_tolerance.has_value());
  }
  SUBCASE("merge: a set value wins, an unset one keeps")
  {
    SolverOptions base {
        .integrality_tolerance = 1e-6,
    };
    base.merge(SolverOptions {});
    CHECK(base.integrality_tolerance.value_or(-1.0) == doctest::Approx(1e-6));
    base.merge(SolverOptions {
        .integrality_tolerance = 1e-9,
    });
    CHECK(base.integrality_tolerance.value_or(-1.0) == doctest::Approx(1e-9));
  }
  SUBCASE("overlay: the user value wins over the backend default")
  {
    SolverOptions eff;
    eff.overlay(SolverOptions {
        .integrality_tolerance = 0.0,
    });
    CHECK(eff.integrality_tolerance.value_or(-1.0) == doctest::Approx(0.0));
  }
}

TEST_CASE("integrality_tolerance JSON round-trip")  // NOLINT
{
  const auto so = daw::json::from_json<SolverOptions>(
      std::string_view {R"({"integrality_tolerance":1e-9})"});
  CHECK(so.integrality_tolerance.value_or(-1.0) == doctest::Approx(1e-9));
  const auto back = daw::json::from_json<SolverOptions>(daw::json::to_json(so));
  CHECK(back.integrality_tolerance.value_or(-1.0) == doctest::Approx(1e-9));
  const auto unset =
      daw::json::from_json<SolverOptions>(std::string_view {"{}"});
  CHECK_FALSE(unset.integrality_tolerance.has_value());

  const auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{"solver_options":)"
                        R"({"integrality_tolerance":0}}})"});
  CHECK(planning.options.solver_options.integrality_tolerance.value_or(-1.0)
        == doctest::Approx(0.0));
}
