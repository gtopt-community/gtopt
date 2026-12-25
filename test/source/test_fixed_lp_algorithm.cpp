/**
 * @file      test_fixed_lp_algorithm.cpp
 * @brief     LP method of the cold fixed-integer LP on the portable path
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: `mip_polish_algorithm` and its size rule reached only the
 * CPLEX `CPXPROB_FIXEDMILP` pass.  HiGHS solved the fixed-integer LP of a
 * large unit-commitment week with its own choice of method, 879 s instead
 * of 112 s by barrier.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "config_test_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

TEST_CASE("cold_fixed_lp_options picks the fixed LP method")  // NOLINT
{
  constexpr int large = mip_polish_barrier_min_rows;
  constexpr int small = mip_polish_barrier_min_rows - 1;

  SUBCASE("unset: barrier from the row threshold, HiGHS and CPLEX only")
  {
    for (const auto* const solver : {"highs", "cplex"}) {
      CAPTURE(solver);
      CHECK(cold_fixed_lp_options({}, solver, large).algorithm
            == LPAlgo::barrier);
      CHECK(cold_fixed_lp_options({}, solver, small).algorithm
            == LPAlgo::default_algo);
    }
    for (const auto* const solver : {"clp", "cbc", "scip", "cuopt"}) {
      CAPTURE(solver);
      CHECK(cold_fixed_lp_options({}, solver, large).algorithm
            == LPAlgo::default_algo);
    }
  }

  SUBCASE("the caller's algorithm is kept when the option is unset")
  {
    const SolverOptions dual {
        .algorithm = LPAlgo::dual,
    };
    CHECK(cold_fixed_lp_options(dual, "highs", large).algorithm
          == LPAlgo::dual);
  }

  SUBCASE("an explicit option wins at every size, on every backend")
  {
    const SolverOptions barrier {
        .algorithm = LPAlgo::dual,
        .mip_polish_algorithm = LPAlgo::barrier,
    };
    CHECK(cold_fixed_lp_options(barrier, "clp", 1).algorithm
          == LPAlgo::barrier);

    // `default` is the way back to the previous behaviour.
    const SolverOptions previous {
        .mip_polish_algorithm = LPAlgo::default_algo,
    };
    CHECK(cold_fixed_lp_options(previous, "highs", large).algorithm
          == LPAlgo::default_algo);
  }

  SUBCASE("the barrier picked here crosses over, from a cold start")
  {
    const SolverOptions interior {
        .crossover = CrossoverMode::none,
        .advanced_basis = true,
    };
    const auto opts = cold_fixed_lp_options(interior, "highs", large);
    CHECK(opts.crossover == CrossoverMode::automatic);
    CHECK_FALSE(opts.advanced_basis);

    // Below the threshold nothing changes.
    const auto kept = cold_fixed_lp_options(interior, "highs", small);
    CHECK(kept.crossover == CrossoverMode::none);
    CHECK(kept.advanced_basis);
  }
}

TEST_CASE("cold_fixed_lp_options: mip_polish_crossover")  // NOLINT
{
  constexpr int large = mip_polish_barrier_min_rows;
  constexpr int small = mip_polish_barrier_min_rows - 1;

  SUBCASE("unset: today's behaviour, a barrier crosses over")
  {
    const SolverOptions caller_barrier {
        .algorithm = LPAlgo::barrier,
    };
    for (const int rows : {small, large}) {
      CAPTURE(rows);
      const auto opts = cold_fixed_lp_options(caller_barrier, "cplex", rows);
      CHECK(opts.algorithm == LPAlgo::barrier);
      CHECK(opts.crossover == CrossoverMode::automatic);
    }
    const auto autob = cold_fixed_lp_options({}, "highs", large);
    CHECK(autob.algorithm == LPAlgo::barrier);
    CHECK(autob.crossover == CrossoverMode::automatic);
  }

  SUBCASE("none on the caller's algorithm = barrier (the daily UC)")
  {
    const SolverOptions daily {
        .algorithm = LPAlgo::barrier,
        .crossover = CrossoverMode::automatic,
        .force_barrier_crossover = true,
        .mip_polish_crossover = CrossoverMode::none,
    };
    for (const auto* const solver : {"cplex", "highs", "clp"}) {
      for (const int rows : {1, small, large}) {
        CAPTURE(solver);
        CAPTURE(rows);
        const auto opts = cold_fixed_lp_options(daily, solver, rows);
        CHECK(opts.algorithm == LPAlgo::barrier);
        CHECK(opts.crossover == CrossoverMode::none);
        CHECK_FALSE(opts.force_barrier_crossover);
      }
    }
  }

  SUBCASE("none on the automatic barrier (large, algorithm unset)")
  {
    const SolverOptions in {
        .mip_polish_crossover = CrossoverMode::none,
    };
    for (const auto* const solver : {"cplex", "highs"}) {
      CAPTURE(solver);
      const auto opts = cold_fixed_lp_options(in, solver, large);
      CHECK(opts.algorithm == LPAlgo::barrier);
      CHECK(opts.crossover == CrossoverMode::none);
      CHECK_FALSE(opts.advanced_basis);
    }
  }

  SUBCASE("none on an explicit mip_polish_algorithm = barrier")
  {
    const SolverOptions in {
        .algorithm = LPAlgo::dual,
        .advanced_basis = true,
        .mip_polish_algorithm = LPAlgo::barrier,
        .mip_polish_crossover = CrossoverMode::none,
    };
    const auto opts = cold_fixed_lp_options(in, "clp", 1);
    CHECK(opts.algorithm == LPAlgo::barrier);
    CHECK(opts.crossover == CrossoverMode::none);
    CHECK_FALSE(opts.advanced_basis);
  }

  SUBCASE("no barrier: the option does not touch a simplex fixed LP")
  {
    const SolverOptions small_unset {
        .mip_polish_crossover = CrossoverMode::none,
    };
    const auto a = cold_fixed_lp_options(small_unset, "highs", small);
    CHECK(a.algorithm == LPAlgo::default_algo);
    CHECK(a.crossover == CrossoverMode::automatic);

    const SolverOptions simplex {
        .algorithm = LPAlgo::barrier,
        .force_barrier_crossover = true,
        .mip_polish_algorithm = LPAlgo::dual,
        .mip_polish_crossover = CrossoverMode::none,
    };
    const auto b = cold_fixed_lp_options(simplex, "cplex", large);
    CHECK(b.algorithm == LPAlgo::dual);
    CHECK(b.crossover == CrossoverMode::automatic);
    CHECK(b.force_barrier_crossover);

    // `default` keeps the caller's options: a caller barrier still obeys.
    const SolverOptions previous {
        .algorithm = LPAlgo::barrier,
        .mip_polish_algorithm = LPAlgo::default_algo,
        .mip_polish_crossover = CrossoverMode::none,
    };
    CHECK(cold_fixed_lp_options(previous, "highs", large).crossover
          == CrossoverMode::none);
  }

  SUBCASE("auto / primal / dual pick the crossover, also over a pass none")
  {
    for (const auto xo :
         {CrossoverMode::automatic, CrossoverMode::primal, CrossoverMode::dual})
    {
      CAPTURE(static_cast<int>(xo));
      const SolverOptions in {
          .algorithm = LPAlgo::barrier,
          .crossover = CrossoverMode::none,
          .force_barrier_crossover = true,
          .mip_polish_crossover = xo,
      };
      const auto opts = cold_fixed_lp_options(in, "cplex", small);
      CHECK(opts.crossover == xo);
      // Only `none` clears the forced crossover.
      CHECK(opts.force_barrier_crossover);
    }
  }
}

TEST_CASE("mip_polish_crossover JSON round trip")  // NOLINT
{
  for (const auto& [name, value] :
       {
           std::pair {std::string_view {"none"}, CrossoverMode::none},
           std::pair {std::string_view {"auto"}, CrossoverMode::automatic},
           std::pair {std::string_view {"primal"}, CrossoverMode::primal},
           std::pair {std::string_view {"dual"}, CrossoverMode::dual},
       })
  {
    CAPTURE(name);
    const auto json = std::string {R"({"mip_polish_crossover":")"}
        + std::string {name} + R"("})";
    const auto so =
        daw::json::from_json<SolverOptions>(std::string_view {json});
    CHECK(so.mip_polish_crossover == value);
    CHECK(so.crossover == CrossoverMode::automatic);
    const auto back =
        daw::json::from_json<SolverOptions>(daw::json::to_json(so));
    CHECK(back.mip_polish_crossover == value);
  }
  const auto unset =
      daw::json::from_json<SolverOptions>(std::string_view {"{}"});
  CHECK_FALSE(unset.mip_polish_crossover.has_value());
  const auto unset_back =
      daw::json::from_json<SolverOptions>(daw::json::to_json(unset));
  CHECK_FALSE(unset_back.mip_polish_crossover.has_value());
  CHECK_THROWS(std::ignore = daw::json::from_json<SolverOptions>(
                   std::string_view {R"({"mip_polish_crossover":"off"})"}));
}

TEST_CASE("the portable fixed LP honours mip_polish_algorithm")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  const auto solvers = solver_test::select_sweep_solvers(
      [&](const std::string& name)
      {
        return (name == "highs" || name == "cplex") && reg.supports_mip(name);
      });
  if (solvers.empty()) {
    MESSAGE("No HiGHS or CPLEX backend available — skipping");
    return;
  }

  // Serve 60 from a committed unit (50/MWh, fixed cost 100): u = 1,
  // objective 60 * 50 + 100 = 3100, balance dual 50.
  LinearProblem lp("fixed_lp_algorithm");
  const auto gen = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 50.0,
  });
  const auto fail = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
      .cost = 1000.0,
  });
  const auto u = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 100.0,
      .is_integer = true,
  });
  auto balance = SparseRow {};
  balance[gen] = 1.0;
  balance[fail] = 1.0;
  balance.equal(60.0);
  const auto balance_row = lp.add_row(std::move(balance));
  auto commit = SparseRow {};
  commit[gen] = 1.0;
  commit[u] = -100.0;
  commit.less_equal(0.0);
  std::ignore = lp.add_row(std::move(commit));
  const auto flat = lp.flatten({
      .equilibration_method = LpEquilibrationMethod::none,
  });

  const std::vector<double> start {60.0, 0.0, 1.0};
  for (const auto& solver : solvers) {
    for (const auto algo : {LPAlgo::barrier, LPAlgo::dual}) {
      CAPTURE(solver);
      CAPTURE(static_cast<int>(algo));
      LinearInterface li(solver, flat);
      const SolverOptions opts {
          .mip_polish_algorithm = algo,
      };
      const auto fix = li.fix_integers_at_and_resolve(start, opts, nullptr);
      REQUIRE(fix.has_value());
      CHECK_FALSE(fix->bailed);
      CHECK(fix->fixed_columns == 1);
      CHECK(li.get_algorithm() == algo);
      CHECK(li.get_obj_value() == doctest::Approx(3100.0));
      CHECK(li.get_row_dual()[balance_row] == doctest::Approx(50.0));
    }
  }
}

namespace
{

/// The fixed-LP fixture of the test above: serve 60 from a committed unit
/// (50/MWh, fixed cost 100), unserved at 1000/MWh.
struct PolishFixture
{
  FlatLinearProblem flat;
  RowIndex balance_row;
  ColIndex gen;
  ColIndex fail;
};

[[nodiscard]] PolishFixture make_polish_fixture()
{
  LinearProblem lp("mip_polish_crossover");
  const auto gen = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 50.0,
  });
  const auto fail = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
      .cost = 1000.0,
  });
  const auto u = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 100.0,
      .is_integer = true,
  });
  auto balance = SparseRow {};
  balance[gen] = 1.0;
  balance[fail] = 1.0;
  balance.equal(60.0);
  const auto balance_row = lp.add_row(std::move(balance));
  auto commit = SparseRow {};
  commit[gen] = 1.0;
  commit[u] = -100.0;
  commit.less_equal(0.0);
  std::ignore = lp.add_row(std::move(commit));
  return PolishFixture {
      .flat = lp.flatten({
          .equilibration_method = LpEquilibrationMethod::none,
      }),
      .balance_row = balance_row,
      .gen = gen,
      .fail = fail,
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "mip_polish_crossover = none: optimal fixed LP with duals, no basis")
{
  auto& reg = SolverRegistry::instance();
  const auto solvers = solver_test::select_sweep_solvers(
      [&](const std::string& name)
      {
        return (name == "highs" || name == "cplex") && reg.supports_mip(name);
      });
  if (solvers.empty()) {
    MESSAGE("No HiGHS or CPLEX backend available — skipping");
    return;
  }
  const auto fx = make_polish_fixture();
  const std::vector<double> start {60.0, 0.0, 1.0};

  // Presolve off: on a model this small presolve alone would solve the
  // fixed LP and leave a basis, hiding whether the crossover ran.
  const auto make_opts = [](std::optional<CrossoverMode> xo)
  {
    return SolverOptions {
        .algorithm = LPAlgo::barrier,
        .presolve = false,
        .crossover = CrossoverMode::automatic,
        .mip_polish_crossover = xo,
    };
  };

  const std::vector<std::optional<CrossoverMode>> modes {
      std::nullopt,
      CrossoverMode::none,
  };

  for (const auto& solver : solvers) {
    for (const auto& xo : modes) {
      const bool interior = xo == CrossoverMode::none;
      CAPTURE(solver);
      CAPTURE(interior);
      const auto opts = make_opts(xo);

      // Portable cold fixed LP (a skipped, proven MIP).
      {
        LinearInterface li(solver, fx.flat);
        const auto pol = li.polish_mip_at(
            start, 3100.0, /*mip_optimal=*/true, opts, nullptr);
        REQUIRE(pol.has_value());
        CHECK(pol->polished);
        CHECK_FALSE(pol->bailed);
        CHECK(pol->no_crossover == interior);
        CHECK(li.is_optimal());
        CHECK(li.get_basis().has_value() == !interior);
        CHECK(li.get_obj_value() == doctest::Approx(3100.0).epsilon(1e-7));
        const auto duals = li.get_row_dual();
        REQUIRE(duals.size() == 2);
        CHECK(duals[fx.balance_row] == doctest::Approx(50.0).epsilon(1e-6));
        const auto rc = li.get_col_cost();
        REQUIRE(rc.size() == 3);
        CHECK(rc[fx.gen] == doctest::Approx(0.0).scale(1.0).epsilon(1e-6));
        CHECK(rc[fx.fail] == doctest::Approx(950.0).epsilon(1e-6));
      }

      // Post-MIP polish (CPLEX: the FIXEDMILP barrier pass, which ignores
      // `algorithm`, so its barrier is asked for explicitly).
      {
        LinearInterface li(solver, fx.flat);
        auto mip_opts = opts;
        mip_opts.mip_polish_algorithm = LPAlgo::barrier;
        const auto solved = li.initial_solve(mip_opts);
        REQUIRE(solved.has_value());
        REQUIRE(li.is_optimal());
        const auto pol = li.polish_mip(mip_opts);
        REQUIRE(pol.has_value());
        CHECK(pol->polished);
        CHECK_FALSE(pol->bailed);
        CHECK(pol->no_crossover == interior);
        CHECK(li.is_optimal());
        CHECK(li.get_obj_value() == doctest::Approx(3100.0).epsilon(1e-7));
        CHECK(li.get_row_dual()[fx.balance_row]
              == doctest::Approx(50.0).epsilon(1e-6));
        CHECK(li.get_col_cost()[fx.fail]
              == doctest::Approx(950.0).epsilon(1e-6));
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "mip_polish_crossover = none: a failed interior LP is retried with "
    "crossover")
{
  if (!test_hooks_enabled()) {
    MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
    return;
  }
  auto& reg = SolverRegistry::instance();
  const auto solvers = solver_test::select_sweep_solvers(
      [&](const std::string& name)
      {
        return (name == "highs" || name == "cplex") && reg.supports_mip(name);
      });
  if (solvers.empty()) {
    MESSAGE("No HiGHS or CPLEX backend available — skipping");
    return;
  }
  const auto fx = make_polish_fixture();
  const std::vector<double> start {60.0, 0.0, 1.0};
  const SolverOptions opts {
      .algorithm = LPAlgo::barrier,
      .presolve = false,
      .crossover = CrossoverMode::automatic,
      .mip_polish_crossover = CrossoverMode::none,
  };
  const gtopt::test::config::ScopedEnv env {"GTOPT_TEST_FORCE_POLISH_RETRY",
                                            "1"};

  for (const auto& solver : solvers) {
    CAPTURE(solver);
    LinearInterface li(solver, fx.flat);
    const auto pol =
        li.polish_mip_at(start, 3100.0, /*mip_optimal=*/true, opts, nullptr);
    REQUIRE(pol.has_value());
    CHECK(pol->polished);
    CHECK_FALSE(pol->bailed);
    // The retry crossed over: a basis is left and the duals are a vertex.
    CHECK_FALSE(pol->no_crossover);
    CHECK(li.get_basis().has_value());
    CHECK(li.get_obj_value() == doctest::Approx(3100.0).epsilon(1e-7));
    const auto duals = li.get_row_dual();
    REQUIRE(duals.size() == 2);
    CHECK(duals[fx.balance_row] == doctest::Approx(50.0).epsilon(1e-6));
  }
}
