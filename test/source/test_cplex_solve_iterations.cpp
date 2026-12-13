/**
 * @file      test_cplex_solve_iterations.cpp
 * @brief     CPLEX solve-effort iterations: no CPXERR_NO_SOLN noise
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression (CEN PCP 2026-05-25, cen2-tsf1 / cen2-nolos): every CPLEX
 * MIP solve and every LP that stopped without a solution printed the pair
 *
 *     CPLEX Error  1217: No solution exists.
 *     CPLEX Error  1217: No solution exists.
 *
 * After the MIP time-limit stop it read like a failed pricing LP (the
 * polished fixed LP had in fact solved, duals written).  The source was
 * the solve-effort capture: `CPXgetitcnt` + `CPXgetbaritcnt` are LP-only
 * and fail with 1217 on a MIP (always) and on an LP without a solution.
 * The capture now reads `CPXgetmipitcnt` for a MIP and checks
 * `CPXsolninfo` before the LP counters, so a MIP also reports its real
 * branch-and-cut iteration count (it was always 0).
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool iters_cplex_available()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("cplex");
}

[[nodiscard]] std::string iters_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

struct ItersFixture
{
  FlatLinearProblem flat;
  ColIndex cheap {};
  ColIndex dear {};
  ColIndex commit {};
};

/// Single bus, demand 60: cheap unit (cost 50) gated by a binary commitment
/// (cost 100), dear unit (cost 200) ungated.  Optimum: commit, cheap = 60.
[[nodiscard]] ItersFixture iters_make_mip()
{
  LinearProblem lp("cplex_iters");
  ItersFixture fx;
  fx.cheap = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 50.0,
  });
  fx.dear = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 200.0,
  });
  fx.commit = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 100.0,
      .is_integer = true,
  });
  auto balance = SparseRow {};
  balance[fx.cheap] = 1.0;
  balance[fx.dear] = 1.0;
  balance.equal(60.0);
  std::ignore = lp.add_row(std::move(balance));
  auto gate = SparseRow {};
  gate[fx.cheap] = 1.0;
  gate[fx.commit] = -100.0;
  gate.less_equal(0.0);
  std::ignore = lp.add_row(std::move(gate));
  fx.flat = lp.flatten({
      .equilibration_method = LpEquilibrationMethod::none,
  });
  return fx;
}

/// One column x ∈ [0, 0] with the row x >= 1: presolve proves it
/// infeasible before any iterate, so CPLEX holds no solution.
[[nodiscard]] FlatLinearProblem iters_make_infeasible_lp()
{
  LinearProblem lp("cplex_infeasible");
  const auto x = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 0.0,
      .cost = 1.0,
  });
  auto row = SparseRow {};
  row[x] = 1.0;
  row.greater_equal(1.0);
  std::ignore = lp.add_row(std::move(row));
  return lp.flatten({
      .equilibration_method = LpEquilibrationMethod::none,
  });
}

[[nodiscard]] SolverOptions iters_logged(SolverOptions opts)
{
  opts.log_mode = SolverLogMode::detailed;
  opts.log_level = 1;
  return opts;
}

}  // namespace

TEST_CASE(  // NOLINT
    "CPLEX: optimal MIP reports branch-and-cut iterations, no 1217")
{
  if (!iters_cplex_available()) {
    MESSAGE("CPLEX plugin not available — skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("cplex_iters_mip");
  auto fx = iters_make_mip();
  LinearInterface li("cplex", fx.flat);
  const auto logbase = (dir / "mip").string();
  li.set_log_file(logbase);

  const auto before = SolveEffortTotals::instance().snapshot();
  const auto r = li.resolve(iters_logged(SolverOptions {
      .presolve = false,
      .max_fallbacks = 0,
  }));
  const auto delta = SolveEffortTotals::instance().snapshot() - before;
  REQUIRE(r.has_value());
  REQUIRE(li.is_optimal());
  CHECK(li.get_obj_value() == doctest::Approx(100.0 + (50.0 * 60.0)));
  // Before the fix: 0 (the LP counters do not apply to a MIP).
  CHECK(delta.count == 1);
  CHECK(delta.iterations > 0);

  const auto log = iters_slurp(logbase + ".log");
  CHECK_FALSE(log.empty());
  CHECK_FALSE(log.contains("1217"));
  CHECK_FALSE(log.contains("No solution exists"));
}

TEST_CASE(  // NOLINT
    "CPLEX: MIP limit stop with a MIP-start incumbent logs no 1217")
{
  if (!iters_cplex_available()) {
    MESSAGE("CPLEX plugin not available — skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("cplex_iters_limit");
  auto fx = iters_make_mip();
  LinearInterface li("cplex", fx.flat);
  const auto logbase = (dir / "limit").string();
  li.set_log_file(logbase);

  // The 05-25 PCP shape: the only incumbent is the injected start (no
  // node LP behind it) and the MIP stops at a limit.  The solution limit
  // makes the stop deterministic (CPXMIP_SOL_LIM, same `*_FEAS` family as
  // CPXMIP_TIME_LIM_FEAS).
  std::vector<double> start(static_cast<std::size_t>(li.get_numcols()), 0.0);
  start[static_cast<std::size_t>(fx.commit)] = 1.0;
  start[static_cast<std::size_t>(fx.dear)] = 60.0;
  REQUIRE(li.set_mip_start(start, MipStartEffort::check_feasibility));

  const auto r = li.resolve(iters_logged(SolverOptions {
      .presolve = false,
      .max_fallbacks = 0,
      .mip_solution_limit = 1,
  }));
  REQUIRE_FALSE(r.has_value());
  REQUIRE(li.has_mip_incumbent());

  // The polish (fixed-integer LP for prices) still recovers the optimum.
  auto pol = li.polish_mip(iters_logged({}));
  REQUIRE(pol.has_value());
  REQUIRE(pol->polished);
  CHECK_FALSE(pol->mip_optimal);
  CHECK(pol->polished_obj == doctest::Approx(100.0 + (50.0 * 60.0)));
  CHECK_FALSE(li.duals_unavailable());

  const auto log = iters_slurp(logbase + ".log");
  CHECK_FALSE(log.empty());
  CHECK_FALSE(log.contains("1217"));
}

TEST_CASE(  // NOLINT
    "CPLEX: presolve-infeasible LP logs no 1217")
{
  if (!iters_cplex_available()) {
    MESSAGE("CPLEX plugin not available — skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("cplex_iters_infeas");
  LinearInterface li("cplex", iters_make_infeasible_lp());
  const auto logbase = (dir / "infeas").string();
  li.set_log_file(logbase);

  const auto r = li.resolve(iters_logged(SolverOptions {
      .presolve = true,
      .max_fallbacks = 0,
  }));
  REQUIRE_FALSE(r.has_value());
  CHECK(li.solver_stats().primal_infeasible == 1);
  CHECK(li.solver_stats().other_non_optimal() == 0);

  const auto log = iters_slurp(logbase + ".log");
  CHECK_FALSE(log.empty());
  CHECK_FALSE(log.contains("1217"));
}
