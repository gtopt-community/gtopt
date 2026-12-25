// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_mip_start_relax_failure.cpp
 * @brief     The MIP-start relaxation failure message names the real outcome
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * PCP MIP run with cuOpt: the stage-A LP relaxation was solved, crossover
 * then failed with cuOpt status 6 (numerical error) and the time limit hit,
 * yet the run stopped with "MIP-start: LP relaxation is infeasible".  The
 * message now says what happened (infeasible, unbounded, solver gave up,
 * not optimal) with the solver's native status.
 */

#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;
using gtopt::detail::describe_relaxation_failure;

namespace
{

[[nodiscard]] bool mrf_contains(const std::string& text, std::string_view part)
{
  return text.contains(part);
}

}  // namespace

TEST_CASE("MIP-start relaxation failure: cuOpt numerical error")  // NOLINT
{
  // The PCP case: abandoned (status 1), nothing proven.
  const auto f = describe_relaxation_failure(1,
                                             /*prim_infeasible=*/false,
                                             /*dual_infeasible=*/false,
                                             "cuopt",
                                             {6, "numerical error"},
                                             "");
  CHECK_FALSE(f.proven_infeasible);
  CHECK_FALSE(mrf_contains(f.reason, "infeasible"));
  CHECK(mrf_contains(f.reason, "gave up"));
  CHECK(mrf_contains(f.reason, "cuopt status 6 'numerical error'"));
}

TEST_CASE("MIP-start relaxation failure: each outcome")  // NOLINT
{
  SUBCASE("time limit")
  {
    const auto f = describe_relaxation_failure(1,
                                               /*prim_infeasible=*/false,
                                               /*dual_infeasible=*/false,
                                               "cuopt",
                                               {5, "time limit"},
                                               "");
    CHECK_FALSE(f.proven_infeasible);
    CHECK(mrf_contains(f.reason, "'time limit'"));
  }
  SUBCASE("proven primal infeasible")
  {
    const auto f = describe_relaxation_failure(2,
                                               /*prim_infeasible=*/true,
                                               /*dual_infeasible=*/false,
                                               "highs",
                                               {8, "Infeasible"},
                                               "");
    CHECK(f.proven_infeasible);
    CHECK(f.reason.starts_with("is infeasible"));
    CHECK(mrf_contains(f.reason, "highs status 8 'Infeasible'"));
  }
  SUBCASE("dual infeasible is unbounded, not infeasible")
  {
    const auto f = describe_relaxation_failure(2,
                                               /*prim_infeasible=*/false,
                                               /*dual_infeasible=*/true,
                                               "cplex",
                                               {2, "unb"},
                                               "");
    CHECK_FALSE(f.proven_infeasible);
    CHECK(f.reason.starts_with("is unbounded"));
  }
  SUBCASE("other non-optimal status")
  {
    const auto f = describe_relaxation_failure(3,
                                               /*prim_infeasible=*/false,
                                               /*dual_infeasible=*/false,
                                               "x",
                                               {-1, "n/a"},
                                               "");
    CHECK(f.reason == "was not solved to optimality");
  }
  SUBCASE("no native status: left out; error text appended")
  {
    const auto f =
        describe_relaxation_failure(1,
                                    /*prim_infeasible=*/false,
                                    /*dual_infeasible=*/false,
                                    "x",
                                    {-1, "n/a"},
                                    "Unexpected error in resolve: boom");
    CHECK(f.reason
          == "was not solved: the solver gave up; Unexpected error in "
             "resolve: boom");
  }
}

TEST_CASE(  // NOLINT
    "MIP-start on an infeasible relaxation reports infeasible + status")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    return;
  }
  LinearInterface li("highs");
  // x integer in [0, 10], x >= 2, x <= 1: the relaxation is infeasible.
  const auto x = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
      .is_integer = true,
  });
  SparseRow lo;
  lo[x] = 1.0;
  lo.lowb = 2.0;
  lo.uppb = LinearProblem::DblMax;
  std::ignore = li.add_row(lo);
  SparseRow hi;
  hi[x] = 1.0;
  hi.lowb = -LinearProblem::DblMax;
  hi.uppb = 1.0;
  std::ignore = li.add_row(hi);

  MipStartOptions opts;
  opts.enabled = true;
  const SolverOptions sopts {
      .algorithm = LPAlgo::dual,
      .presolve = false,
      .max_fallbacks = 0,
  };
  const auto rep = apply_mip_start(li, sopts, opts);
  REQUIRE_FALSE(rep.has_value());
  const auto& msg = rep.error().message;
  CAPTURE(msg);
  CHECK(mrf_contains(msg, "MIP-start: LP relaxation is infeasible"));
  CHECK(mrf_contains(msg, "(highs status "));
  CHECK(mrf_contains(msg, "on_infeasible=stop"));
  // Integrality is restored for the real MIP solve.
  CHECK(li.is_integer(x));
}
