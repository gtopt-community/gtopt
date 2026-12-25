// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_infeasibility_verdict.cpp
 * @brief     Only a conclusive infeasibility proof shortens the algorithm
 *            fallback cycle
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `infeasibility_verdict_conclusive` (infeasibility_verdict.hpp) and
 * `LinearInterface::infeasibility_is_proven`: a proof of primal
 * infeasibility (or unboundedness) from a backend whose status is a
 * proof ends the fallback cycle (at once under
 * `confirm_infeasibility = false`, the SDDP forward pass; after one
 * confirming algorithm otherwise).  `INF_OR_UNBD` (both flags), cuOpt
 * (tolerance-based PDLP detection, `UNBOUNDED_OR_INFEASIBLE` reported as
 * infeasible) and unknown backends keep the whole cycle.
 */

#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/error.hpp>
#include <gtopt/infeasibility_verdict.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>

using namespace gtopt;

TEST_CASE("infeasibility_verdict_conclusive: backends and flags")  // NOLINT
{
  for (const std::string_view solver : k_conclusive_infeasibility_solvers) {
    CAPTURE(solver);
    // A primal infeasibility proof, or an unboundedness proof.
    CHECK(infeasibility_verdict_conclusive(
        solver, /*primal_infeasible=*/true, /*dual_infeasible=*/false));
    CHECK(infeasibility_verdict_conclusive(
        solver, /*primal_infeasible=*/false, /*dual_infeasible=*/true));
    // INF_OR_UNBD (Gurobi / MindOpt set both): ambiguous.
    CHECK_FALSE(infeasibility_verdict_conclusive(
        solver, /*primal_infeasible=*/true, /*dual_infeasible=*/true));
    // No proof at all (optimal, unknown, numerical error, a limit).
    CHECK_FALSE(infeasibility_verdict_conclusive(
        solver, /*primal_infeasible=*/false, /*dual_infeasible=*/false));
  }

  SUBCASE("cuOpt keeps the fallback cycle")
  {
    CHECK_FALSE(infeasibility_verdict_conclusive(
        "cuopt", /*primal_infeasible=*/true, /*dual_infeasible=*/false));
    CHECK_FALSE(infeasibility_verdict_conclusive(
        "cuopt", /*primal_infeasible=*/false, /*dual_infeasible=*/true));
  }

  SUBCASE("an unknown backend keeps the fallback cycle")
  {
    CHECK_FALSE(infeasibility_verdict_conclusive(
        "", /*primal_infeasible=*/true, /*dual_infeasible=*/false));
    CHECK_FALSE(infeasibility_verdict_conclusive(
        "my_solver", /*primal_infeasible=*/true, /*dual_infeasible=*/false));
    // Names are exact (lower case, as the plugins report them).
    CHECK_FALSE(infeasibility_verdict_conclusive(
        "HiGHS", /*primal_infeasible=*/true, /*dual_infeasible=*/false));
  }

  static_assert(infeasibility_verdict_conclusive(
      "highs", /*primal_infeasible=*/true, /*dual_infeasible=*/false));
  static_assert(!infeasibility_verdict_conclusive(
      "cuopt", /*primal_infeasible=*/true, /*dual_infeasible=*/false));
}

namespace
{

/// x >= 10 with x <= 5: infeasible.
void add_infeasible_lp(LinearInterface& li)
{
  const auto x = li.add_col(SparseCol {
      .uppb = 5.0,
      .cost = 1.0,
  });
  SparseRow row;
  row[x] = 1.0;
  row.lowb = 10.0;
  row.uppb = LinearProblem::DblMax;
  (void)li.add_row(row);  // NOLINT
}

/// min x with 1 <= x <= 5: optimal.
void add_feasible_lp(LinearInterface& li)
{
  std::ignore = li.add_col(SparseCol {
      .lowb = 1.0,
      .uppb = 5.0,
      .cost = 1.0,
  });
}

[[nodiscard]] SolverOptions simplex_options(bool confirm)
{
  SolverOptions opts;
  opts.algorithm = LPAlgo::dual;
  opts.presolve = false;
  opts.log_level = 0;
  opts.max_fallbacks = 2;
  opts.confirm_infeasibility = confirm;
  return opts;
}

/// The verdict the backend of @p li reports, judged by the pure rule.
[[nodiscard]] bool expected_proven(const LinearInterface& li)
{
  return infeasibility_verdict_conclusive(
      li.solver_name(), li.is_prim_infeasible(), li.is_dual_infeasible());
}

}  // namespace

TEST_CASE("infeasibility_is_proven on a live LP")  // NOLINT
{
  SUBCASE("optimal LP: no proof")
  {
    LinearInterface li;
    add_feasible_lp(li);
    REQUIRE(li.initial_solve(simplex_options(/*confirm=*/true)).has_value());
    CHECK_FALSE(li.infeasibility_is_proven());
  }

  SUBCASE("infeasible LP: the backend's rule decides")
  {
    LinearInterface li;
    add_infeasible_lp(li);
    REQUIRE_FALSE(
        li.initial_solve(simplex_options(/*confirm=*/true)).has_value());
    CHECK(li.get_status() == 2);
    CHECK(li.infeasibility_is_proven() == expected_proven(li));
    // Every bundled default backend (CPLEX on dev hosts, HiGHS in CI,
    // CLP) gives a conclusive proof here.
    if (li.solver_name() != "cuopt") {
      CHECK(li.infeasibility_is_proven());
    }
  }
}

TEST_CASE(  // NOLINT
    "proven infeasible LP: no fallback when the caller judges it, one "
    "confirmation otherwise")
{
  SUBCASE("confirm_infeasibility = false: the first proof ends the solve")
  {
    LinearInterface li;
    add_infeasible_lp(li);
    const auto before = li.solver_stats().fallback_solves;
    REQUIRE_FALSE(li.resolve(simplex_options(/*confirm=*/false)).has_value());
    const auto n = li.solver_stats().fallback_solves - before;
    if (li.infeasibility_is_proven()) {
      CHECK(n == 0);
    } else {
      // An inconclusive backend keeps the cycle.
      CHECK(n >= 1);
    }
    CHECK(li.get_status() == 2);
  }

  SUBCASE("confirm_infeasibility = false: a fallback's proof ends it too")
  {
    // Barrier (presolve on) may end on a weaker verdict (CPLEX "infeasible
    // or unbounded"); the first fallback that proves infeasibility ends
    // the cycle, the second one is never run.
    auto opts = simplex_options(/*confirm=*/false);
    opts.algorithm = LPAlgo::barrier;
    opts.presolve = true;
    LinearInterface li;
    add_infeasible_lp(li);
    const auto before = li.solver_stats().fallback_solves;
    REQUIRE_FALSE(li.initial_solve(opts).has_value());
    const auto n = li.solver_stats().fallback_solves - before;
    CHECK(li.get_status() == 2);
    if (li.infeasibility_is_proven()) {
      CHECK(n <= 1);
    }
  }

  SUBCASE("default: one confirming algorithm, never the whole cycle")
  {
    LinearInterface li;
    add_infeasible_lp(li);
    const auto before = li.solver_stats().fallback_solves;
    REQUIRE_FALSE(
        li.initial_solve(simplex_options(/*confirm=*/true)).has_value());
    const auto n = li.solver_stats().fallback_solves - before;
    if (li.infeasibility_is_proven()) {
      CHECK(n == 1);
    }
    CHECK(li.get_status() == 2);
  }
}
