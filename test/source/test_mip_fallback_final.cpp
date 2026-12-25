/**
 * @file      test_mip_fallback_final.cpp
 * @brief     The algorithm fallback cycle never re-runs a final MIP verdict
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression (internal #1115): a MIP proven infeasible by the MIP solver
 * went through the algorithm fallback cycle (default -> dual -> primal),
 * which only changes the root-LP method and turns presolve off: two more
 * complete branch-and-bound runs, without presolve, to the same verdict.
 * The same held for a MIP that stopped at a limit holding an incumbent.
 * LPs keep the cycle unchanged.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <doctest/doctest.h>
#include <gtopt/error.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>

using namespace gtopt;

namespace
{

/// 0.2 <= x - y <= 0.8 with x, y in [0, 10]: feasible as an LP,
/// infeasible once x and y are integer.
void add_fractional_gap_problem(LinearInterface& li, bool integer)
{
  const auto x = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
      .is_integer = integer,
  });
  const auto y = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
      .is_integer = integer,
  });
  SparseRow row;
  row[x] = 1.0;
  row[y] = -1.0;
  row.lowb = 0.2;
  row.uppb = 0.8;
  (void)li.add_row(row);  // NOLINT
}

/// x >= 10 with x <= 5: infeasible whether x is integer or not.
void add_bound_conflict_problem(LinearInterface& li, bool integer)
{
  const auto x = li.add_col(SparseCol {
      .uppb = 5.0,
      .cost = 1.0,
      .is_integer = integer,
  });
  SparseRow row;
  row[x] = 1.0;
  row.lowb = 10.0;
  row.uppb = LinearProblem::DblMax;
  (void)li.add_row(row);  // NOLINT
}

SolverOptions fallback_options()
{
  SolverOptions opts;
  opts.algorithm = LPAlgo::dual;
  opts.log_level = 0;
  opts.max_fallbacks = 2;
  return opts;
}

/// Number of fallback solves of one initial_solve / resolve call.
int fallbacks_of(LinearInterface& li, const SolverOptions& opts, bool initial)
{
  const auto before = li.solver_stats().fallback_solves;
  auto result = initial ? li.initial_solve(opts) : li.resolve(opts);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code == ErrorCode::SolverError);
  return static_cast<int>(li.solver_stats().fallback_solves - before);
}

}  // namespace

TEST_CASE("MIP proven infeasible: no algorithm fallback")  // NOLINT
{
  const auto opts = fallback_options();

  SUBCASE("integrality makes the problem infeasible")
  {
    LinearInterface li;
    add_fractional_gap_problem(li, /*integer=*/true);
    CHECK(fallbacks_of(li, opts, /*initial=*/true) == 0);
    CHECK(li.get_status() == 2);
    CHECK(li.mip_verdict_is_final());
    CHECK(fallbacks_of(li, opts, /*initial=*/false) == 0);
    CHECK(li.get_status() == 2);
  }

  SUBCASE("row bound conflict on an integer column")
  {
    LinearInterface li;
    add_bound_conflict_problem(li, /*integer=*/true);
    CHECK(fallbacks_of(li, opts, /*initial=*/true) == 0);
    CHECK(li.get_status() == 2);
    CHECK(fallbacks_of(li, opts, /*initial=*/false) == 0);
  }

  SUBCASE("the infeasible MIP is still reported as non-optimal")
  {
    LinearInterface li;
    add_fractional_gap_problem(li, /*integer=*/true);
    auto result = li.initial_solve(opts);
    REQUIRE_FALSE(result.has_value());
    CHECK_FALSE(li.is_optimal());
    CHECK_FALSE(li.has_usable_solution());
    CHECK(li.solver_stats().infeasible_count >= 1);
  }
}

TEST_CASE("LP proven infeasible: one confirming fallback")  // NOLINT
{
  // The first proof is always checked by a second, different algorithm
  // (presolve off), to rule out a numerical verdict; when that one proves
  // it too, the cycle ends (it used to run every allowed fallback).
  for (const auto algo : {LPAlgo::dual, LPAlgo::primal, LPAlgo::barrier}) {
    CAPTURE(algo);
    for (const bool presolve : {true, false}) {
      CAPTURE(presolve);
      auto opts = fallback_options();
      opts.algorithm = algo;
      opts.presolve = presolve;
      LinearInterface li;
      add_bound_conflict_problem(li, /*integer=*/false);
      // A simplex run without presolve proves it, so its fallback is the
      // confirmation.  Barrier, or presolve on, may end on a weaker status
      // (CPLEX: "infeasible or unbounded"), which the next two attempts
      // settle; never more than the allowed two.
      const bool exact = !presolve && algo != LPAlgo::barrier;
      const auto initial = fallbacks_of(li, opts, /*initial=*/true);
      CHECK(initial >= 1);
      CHECK(initial <= 2);
      if (exact) {
        CHECK(initial == 1);
      }
      CHECK(li.get_status() == 2);
      CHECK_FALSE(li.mip_verdict_is_final());
      const auto again = fallbacks_of(li, opts, /*initial=*/false);
      CHECK(again >= 1);
      CHECK(again <= 2);
      if (exact) {
        CHECK(again == 1);
      }
      CHECK(li.get_status() == 2);
    }
  }
}

TEST_CASE(
    "LP proven infeasible: no confirmation when the caller judges it")  // NOLINT
{
  // confirm_infeasibility = false (the SDDP forward pass, whose elastic
  // filter judges the verdict): a proof ends the solve at once.
  for (const auto algo : {LPAlgo::dual, LPAlgo::primal}) {
    CAPTURE(algo);
    auto opts = fallback_options();
    opts.algorithm = algo;
    opts.presolve = false;
    opts.confirm_infeasibility = false;
    LinearInterface li;
    add_bound_conflict_problem(li, /*integer=*/false);
    CHECK(fallbacks_of(li, opts, /*initial=*/true) == 0);
    CHECK(li.get_status() == 2);
    CHECK(fallbacks_of(li, opts, /*initial=*/false) == 0);
    CHECK(li.get_status() == 2);
  }
  SUBCASE("a verdict other than a proof keeps the cycle")
  {
    // Barrier may end on "infeasible or unbounded" (not a proof): then
    // the fallbacks still run; a proof stops at once.
    auto opts = fallback_options();
    opts.algorithm = LPAlgo::barrier;
    opts.confirm_infeasibility = false;
    LinearInterface li;
    add_bound_conflict_problem(li, /*integer=*/false);
    const auto n = fallbacks_of(li, opts, /*initial=*/true);
    CHECK(n <= 2);
    CHECK(li.get_status() == 2);
  }
  SUBCASE("not carried by overlay: the default confirms")
  {
    SolverOptions base;
    SolverOptions pass;
    pass.confirm_infeasibility = false;
    base.overlay(pass);
    CHECK(base.confirm_infeasibility);
  }
}

TEST_CASE("mip_verdict_is_final classification")  // NOLINT
{
  auto opts = fallback_options();
  opts.max_fallbacks = 0;

  SUBCASE("optimal MIP: not a non-optimal verdict, no incumbent rule")
  {
    LinearInterface li;
    add_fractional_gap_problem(li, /*integer=*/false);
    // x - y in [0.2, 0.8] with x integer, y continuous: feasible
    li.set_integer(ColIndex {0});
    REQUIRE(li.initial_solve(opts).has_value());
    CHECK(li.is_optimal());
    CHECK(li.has_integer_cols());
    // An optimal MIP holds an incumbent, so the predicate is true; the
    // fallback cycle is never entered for it anyway (is_optimal()).
    CHECK(li.mip_verdict_is_final() == li.has_mip_incumbent());
  }

  SUBCASE("feasible LP relaxation of the integer problem")
  {
    LinearInterface li;
    add_fractional_gap_problem(li, /*integer=*/false);
    REQUIRE(li.initial_solve(opts).has_value());
    CHECK(li.is_optimal());
    CHECK_FALSE(li.has_integer_cols());
    CHECK_FALSE(li.mip_verdict_is_final());
  }

  SUBCASE("infeasible LP")
  {
    LinearInterface li;
    add_bound_conflict_problem(li, /*integer=*/false);
    REQUIRE_FALSE(li.initial_solve(opts).has_value());
    CHECK(li.get_status() == 2);
    CHECK_FALSE(li.mip_verdict_is_final());
  }

  SUBCASE("infeasible MIP")
  {
    LinearInterface li;
    add_fractional_gap_problem(li, /*integer=*/true);
    REQUIRE_FALSE(li.initial_solve(opts).has_value());
    CHECK(li.get_status() == 2);
    CHECK(li.mip_verdict_is_final());
  }
}
