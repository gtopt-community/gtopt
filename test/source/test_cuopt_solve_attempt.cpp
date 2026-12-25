// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_solve_attempt.cpp
 * @brief     Per-attempt cuOpt policy: GTOPT_CUOPT_METHOD / tuning-file
 *            method on the first attempt only, one log per attempt,
 *            termination names; `SolverOptions::fallback_attempt` plumbing
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * PCP MIP runs: `GTOPT_CUOPT_METHOD=pdlp` replaced the method of every
 * solve attempt, so the barrier / dual-simplex fallbacks re-ran PDLP, and
 * each fallback's cuOpt log truncated the log of the failure it retried.
 * The cuOpt policy is header-only (no GPU needed); the plumbing of the
 * attempt number is checked through `LinearInterface` on HiGHS.
 */

#include <optional>
#include <string>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/cuopt_solution_read.hpp>
#include <gtopt/cuopt_solve_attempt.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] bool csa_have_highs()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("highs");
}

/// x >= 2 and x <= 1: infeasible, so every attempt of the fallback cycle
/// runs.
void csa_add_infeasible_lp(LinearInterface& li)
{
  const auto x = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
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
}

}  // namespace

TEST_CASE(
    "cuOpt GTOPT_CUOPT_METHOD applies to the first attempt only")  // NOLINT
{
  constexpr int dual = k_cuopt_method_dual_simplex;
  constexpr int barrier = k_cuopt_method_barrier;

  SUBCASE("first attempt: the override wins")
  {
    CHECK(cuopt_method_for_attempt(barrier, "pdlp", 0) == k_cuopt_method_pdlp);
    CHECK(cuopt_method_for_attempt(dual, "barrier", 0) == barrier);
    CHECK(cuopt_method_for_attempt(dual, "concurrent", 0)
          == k_cuopt_method_concurrent);
    // Empty / unknown values leave the mapped method.
    CHECK(cuopt_method_for_attempt(dual, "", 0) == dual);
    CHECK(cuopt_method_for_attempt(dual, "bogus", 0) == dual);
  }
  SUBCASE("fallback retries run their own algorithm's method")
  {
    for (const int attempt : {1, 2, 3}) {
      CAPTURE(attempt);
      CHECK(cuopt_method_for_attempt(dual, "pdlp", attempt) == dual);
      CHECK(cuopt_method_for_attempt(barrier, "pdlp", attempt) == barrier);
      CHECK(cuopt_method_for_attempt(barrier, "dual", attempt) == barrier);
    }
  }
}

TEST_CASE("cuOpt tuning-file method is dropped on a fallback retry")  // NOLINT
{
  const SolverCfgPairs file {
      {"method", "1"},
      {"presolve", "0"},
      {"method", "1"},
      {"pdlp_precision", "2"},
  };
  SUBCASE("first attempt keeps the file as is")
  {
    auto pairs = file;
    CHECK_FALSE(cuopt_drop_cfg_method_on_fallback(pairs, 0));
    CHECK(pairs == file);
    CHECK(cuopt_cfg_method(pairs).value_or(-1) == k_cuopt_method_pdlp);
  }
  SUBCASE("a retry drops every method line, keeps the rest")
  {
    auto pairs = file;
    CHECK(cuopt_drop_cfg_method_on_fallback(pairs, 1));
    REQUIRE(pairs.size() == 2);
    CHECK(pairs.front().first == "presolve");
    CHECK(pairs.back().first == "pdlp_precision");
    CHECK_FALSE(cuopt_cfg_method(pairs).has_value());
    // The retry's mapped method stands.
    CHECK(cuopt_effective_lp_method(k_cuopt_method_dual_simplex,
                                    cuopt_cfg_method(pairs))
          == k_cuopt_method_dual_simplex);
  }
  SUBCASE("a retry without a method line changes nothing")
  {
    SolverCfgPairs pairs {{"presolve", "0"}};
    CHECK_FALSE(cuopt_drop_cfg_method_on_fallback(pairs, 2));
    CHECK(pairs.size() == 1);
  }
}

TEST_CASE("cuOpt keeps one log file per solve attempt")  // NOLINT
{
  CHECK(cuopt_attempt_log_path("logs/s0_p1", 0) == "logs/s0_p1.log");
  CHECK(cuopt_attempt_log_path("logs/s0_p1", 1) == "logs/s0_p1.fallback1.log");
  CHECK(cuopt_attempt_log_path("logs/s0_p1", 2) == "logs/s0_p1.fallback2.log");
  // A negative attempt (never set by gtopt) is the first attempt.
  CHECK(cuopt_attempt_log_path("x", -1) == "x.log");
  // Every attempt of one cycle gets a distinct file.
  CHECK(cuopt_attempt_log_path("x", 0) != cuopt_attempt_log_path("x", 1));
  CHECK(cuopt_attempt_log_path("x", 1) != cuopt_attempt_log_path("x", 2));
}

TEST_CASE("cuOpt termination names")  // NOLINT
{
  CHECK(cuopt_termination_name(1) == "optimal");
  CHECK(cuopt_termination_name(2) == "infeasible");
  CHECK(cuopt_termination_name(5) == "time limit");
  CHECK(cuopt_termination_name(k_cuopt_term_numerical_error)
        == "numerical error");
  CHECK(cuopt_termination_name(k_cuopt_term_no_termination)
        == "no termination");
  CHECK(cuopt_termination_name(11) == "unbounded or infeasible");
  CHECK(cuopt_termination_name(99) == "unknown");
  CHECK(cuopt_termination_name(-1) == "unknown");
}

TEST_CASE("SolverOptions fallback_attempt is not a user option")  // NOLINT
{
  SolverOptions base;
  SolverOptions user;
  user.fallback_attempt = 3;
  base.overlay(user);
  CHECK(base.fallback_attempt == 0);
  base.merge(user);
  CHECK(base.fallback_attempt == 0);
  base.merge_pass(user);
  CHECK(base.fallback_attempt == 0);
}

TEST_CASE(
    "LinearInterface tags each fallback retry with its attempt")  // NOLINT
{
  if (!csa_have_highs()) {
    return;
  }
  SUBCASE("optimal first attempt: attempt 0")
  {
    LinearInterface li("highs");
    const auto x = li.add_col(SparseCol {
        .uppb = 10.0,
        .cost = 1.0,
    });
    SparseRow r;
    r[x] = 1.0;
    r.lowb = 1.0;
    r.uppb = LinearProblem::DblMax;
    std::ignore = li.add_row(r);
    const SolverOptions opts {
        .algorithm = LPAlgo::dual,
        .max_fallbacks = 2,
    };
    REQUIRE(li.initial_solve(opts).has_value());
    CHECK(li.is_optimal());
    CHECK(li.last_fallback_attempt() == 0);
    CHECK(li.last_solver_options().fallback_attempt == 0);
  }
  SUBCASE("infeasible: the retries carry attempt 1, 2")
  {
    for (const bool use_resolve : {false, true}) {
      CAPTURE(use_resolve);
      LinearInterface li("highs");
      csa_add_infeasible_lp(li);
      const SolverOptions opts {
          .algorithm = LPAlgo::dual,
          .max_fallbacks = 2,
      };
      if (use_resolve) {
        std::ignore = li.resolve(opts);
      } else {
        std::ignore = li.initial_solve(opts);
      }
      CHECK_FALSE(li.is_optimal());
      // The last bundle applied is a retry's (the second, or the re-run
      // of the retry that proved infeasibility).
      CHECK(li.last_fallback_attempt() >= 1);
      CHECK(li.last_fallback_attempt() <= 2);
      // The first attempt's options are the ones reported as effective.
      CHECK(li.last_solver_options().fallback_attempt == 0);
    }
  }
  SUBCASE("no fallbacks: attempt 0")
  {
    LinearInterface li("highs");
    csa_add_infeasible_lp(li);
    const SolverOptions opts {
        .algorithm = LPAlgo::dual,
        .max_fallbacks = 0,
    };
    std::ignore = li.initial_solve(opts);
    CHECK_FALSE(li.is_optimal());
    CHECK(li.last_fallback_attempt() == 0);
  }
}
