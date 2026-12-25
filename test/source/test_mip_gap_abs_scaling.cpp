// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_mip_gap_abs_scaling.cpp
 * @brief     solver_options.mip_gap_abs reaches every MIP backend scaled
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: `mip_gap_abs` is documented in physical objective
 * units, but `flatten()` divides the objective by `scale_objective`, so
 * the backend must get `mip_gap_abs / scale_objective`.  CPLEX used to
 * get the physical value unchanged (EPAGAP `scale_objective` times too
 * loose) and HiGHS / Gurobi / MindOpt / CBC ignored the option.  The
 * native parameter is read back through `SolverBackend::get_mip_gap_abs`.
 * CLP is LP-only and never used here.
 */

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_registry.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// MIP-capable backends whose native absolute gap can be read back.
/// cuOpt is left out: GPU-only and it only echoes the option.
constexpr auto kMgaMipSolvers = std::to_array<std::string_view>({
    "cbc",
    "highs",
    "cplex",
    "gurobi",
    "mindopt",
    "scip",
});

[[nodiscard]] bool mga_have_solver(std::string_view name)
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver(name);
}

struct MgaResult
{
  std::optional<double> effective;  ///< LinearInterface → backend value
  std::optional<double> native;  ///< read back from the native solver
  double obj {0.0};  ///< physical objective
};

/// max 5a + 4b + 3c  s.t.  2a + 3b + c <= 5,  4a + b + 2c <= 11,
/// 3a + 4b + 2c <= 8,  a, b, c in {0..3}  (min of the negation).
/// Integer optimum −13 (a = 2, b = 0, c = 1).
[[nodiscard]] auto mga_solve(std::string_view solver,
                             double scale_objective,
                             std::optional<double> mip_gap_abs) -> MgaResult
{
  LinearProblem lp("mga_knapsack");
  const auto a = lp.add_col({
      .lowb = 0.0,
      .uppb = 3.0,
      .cost = -5.0,
      .is_integer = true,
  });
  const auto b = lp.add_col({
      .lowb = 0.0,
      .uppb = 3.0,
      .cost = -4.0,
      .is_integer = true,
  });
  const auto c = lp.add_col({
      .lowb = 0.0,
      .uppb = 3.0,
      .cost = -3.0,
      .is_integer = true,
  });
  const auto r1 = lp.add_row({
      .lowb = -LinearProblem::DblMax,
      .uppb = 5.0,
  });
  lp.set_coeff(r1, a, 2.0);
  lp.set_coeff(r1, b, 3.0);
  lp.set_coeff(r1, c, 1.0);
  const auto r2 = lp.add_row({
      .lowb = -LinearProblem::DblMax,
      .uppb = 11.0,
  });
  lp.set_coeff(r2, a, 4.0);
  lp.set_coeff(r2, b, 1.0);
  lp.set_coeff(r2, c, 2.0);
  const auto r3 = lp.add_row({
      .lowb = -LinearProblem::DblMax,
      .uppb = 8.0,
  });
  lp.set_coeff(r3, a, 3.0);
  lp.set_coeff(r3, b, 4.0);
  lp.set_coeff(r3, c, 2.0);

  LpMatrixOptions flat_opts;
  flat_opts.scale_objective = scale_objective;
  auto flat_lp = lp.flatten(flat_opts);

  LinearInterface li(solver);
  li.load_flat(flat_lp);
  REQUIRE(li.scale_objective() == doctest::Approx(scale_objective));

  SolverOptions opts;
  opts.mip_gap_abs = mip_gap_abs;
  const auto status = li.initial_solve(opts);
  REQUIRE(status.has_value());
  REQUIRE(li.is_optimal());

  return {
      .effective = li.last_solver_options().mip_gap_abs,
      .native = li.get_mip_gap_abs(),
      .obj = li.get_obj_value(),
  };
}

}  // namespace

TEST_CASE("mip_gap_abs reaches every MIP backend in scaled units")  // NOLINT
{
  for (const auto solver : kMgaMipSolvers) {
    if (!mga_have_solver(solver)) {
      continue;
    }
    CAPTURE(solver);
    // A licensed backend can lose its license after validation passed
    // (MindOpt rc=-10 under parallel load, nightly 2026-12-18): skip it.
    if (!gtopt::solver_test::run_or_skip_license(
            [&]
            {
              {
                // scale_objective 1000 divides the physical gap.
                const auto r = mga_solve(solver, 1000.0, 5.0);
                CHECK(r.effective.value_or(-1.0) == doctest::Approx(5.0e-3));
                REQUIRE(r.native.has_value());
                CHECK(r.native.value_or(-1.0) == doctest::Approx(5.0e-3));
                // Every incumbent differs from the optimum by at least 1 $, so
                // a 5 $ physical gap may stop at any of them; a 5000 $
                // (unscaled) gap could not be told apart here.  Optimum only as
                // a sanity check of the tiny 1 $ / 0.25 $ runs below.
                CHECK(r.obj <= -9.0 + 1e-9);
              }
              {
                // scale_objective 1 passes it through unchanged.
                const auto r = mga_solve(solver, 1.0, 0.25);
                CHECK(r.effective.value_or(-1.0) == doctest::Approx(0.25));
                REQUIRE(r.native.has_value());
                CHECK(r.native.value_or(-1.0) == doctest::Approx(0.25));
                CHECK(r.obj == doctest::Approx(-13.0));
              }
              {
                // An explicit zero is applied too.
                const auto r = mga_solve(solver, 1000.0, 0.0);
                CHECK(r.effective.value_or(-1.0) == doctest::Approx(0.0));
                REQUIRE(r.native.has_value());
                CHECK(r.native.value_or(-1.0) == doctest::Approx(0.0));
                CHECK(r.obj == doctest::Approx(-13.0));
              }
              {
                // Unset stays unset (solver default).
                const auto r = mga_solve(solver, 1000.0, std::nullopt);
                CHECK_FALSE(r.effective.has_value());
                CHECK(r.obj == doctest::Approx(-13.0));
              }
            }))
    {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}

TEST_CASE("mip_gap_abs - LinearInterface scaling is per solve")  // NOLINT
{
  // The division happens on a copy of the options for every solve; the
  // caller's SolverOptions keeps the physical value, and two solves do
  // not divide twice.
  if (!mga_have_solver("highs")) {
    return;
  }
  LinearProblem lp("mga_twice");
  const auto x = lp.add_col({
      .lowb = 0.0,
      .uppb = 4.0,
      .cost = -1.0,
      .is_integer = true,
  });
  const auto r = lp.add_row({
      .lowb = -LinearProblem::DblMax,
      .uppb = 2.5,
  });
  lp.set_coeff(r, x, 1.0);
  LpMatrixOptions flat_opts;
  flat_opts.scale_objective = 100.0;
  auto flat_lp = lp.flatten(flat_opts);

  LinearInterface li("highs");
  li.load_flat(flat_lp);
  SolverOptions opts;
  opts.mip_gap_abs = 2.0;
  REQUIRE(li.initial_solve(opts).has_value());
  CHECK(li.last_solver_options().mip_gap_abs.value_or(-1.0)
        == doctest::Approx(0.02));
  REQUIRE(li.resolve(opts).has_value());
  CHECK(li.last_solver_options().mip_gap_abs.value_or(-1.0)
        == doctest::Approx(0.02));
  CHECK(opts.mip_gap_abs.value_or(-1.0) == doctest::Approx(2.0));
  CHECK(li.get_mip_gap_abs().value_or(-1.0) == doctest::Approx(0.02));
  CHECK(li.get_obj_value() == doctest::Approx(-2.0));
}
