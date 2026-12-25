/**
 * @file      test_mip_start_relax_json.cpp
 * @brief     `mip_start.relax.solver_options` is a per-pass JSON block
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * apply_mip_start overlays `relax.solver_options` on the solve's options.
 * The block used to be parsed with the top-level `solver_options` defaults
 * (threads = 2, barrier, scaling), so setting only the relaxation's
 * algorithm (`--set monolithic_options.mip_start.relax.solver_options.
 * algorithm=barrier`) silently cut the relaxation of a run with
 * `solver_options.threads = 8` down to 2 threads (HiPO on a CEN PCP week:
 * 2 threads, 8 s per IPM iteration instead of 4.5 s).
 */

#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/json/json_monolithic_options.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/solver_options.hpp>

using namespace gtopt;

TEST_CASE(  // NOLINT
    "MipStartRelax solver_options JSON keeps omitted fields at sentinels")
{
  constexpr std::string_view json = R"({
    "solver_options": {"algorithm": "barrier", "barrier_solver": "hipo"}
  })";
  const auto relax = daw::json::from_json<MipStartRelax>(json);
  REQUIRE(relax.solver_options.has_value());
  const auto so = relax.solver_options.value_or(SolverOptions {});
  CHECK(so.algorithm == LPAlgo::barrier);
  CHECK(so.barrier_solver.value_or(BarrierSolver::ipx) == BarrierSolver::hipo);
  // Omitted: the sentinels, not the top-level defaults
  CHECK(so.threads == 0);
  CHECK_FALSE(so.scaling.has_value());

  SUBCASE("overlay keeps the solve's threads")
  {
    SolverOptions base {
        .algorithm = LPAlgo::dual,
        .threads = 8,
    };
    base.scaling = SolverScaling::none;
    base.overlay(so);
    CHECK(base.threads == 8);
    CHECK(base.algorithm == LPAlgo::barrier);
    CHECK(base.scaling.value_or(SolverScaling::automatic)
          == SolverScaling::none);
  }

  SUBCASE("an explicit threads value still wins")
  {
    constexpr std::string_view json3 = R"({
      "solver_options": {"algorithm": "barrier", "threads": 3}
    })";
    const auto relax3 = daw::json::from_json<MipStartRelax>(json3);
    SolverOptions base {
        .threads = 8,
    };
    base.overlay(relax3.solver_options.value_or(SolverOptions {}));
    CHECK(base.threads == 3);
  }
}

TEST_CASE(  // NOLINT
    "MonolithicOptions mip_start relax block does not impose threads = 2")
{
  constexpr std::string_view json = R"({
    "mip_start": {
      "enabled": true,
      "relax": {"solver_options": {"algorithm": "barrier"}}
    }
  })";
  const auto mono = daw::json::from_json<MonolithicOptions>(json);
  REQUIRE(mono.mip_start.has_value());
  const auto relax = mono.mip_start.value_or(MipStartOptions {}).relax;
  const auto so = relax.solver_options.value_or(SolverOptions {});
  CHECK(so.threads == 0);
  CHECK(so.algorithm == LPAlgo::barrier);

  // Round trip keeps the sentinels
  const auto back =
      daw::json::from_json<MipStartRelax>(daw::json::to_json(relax));
  CHECK(back.solver_options.value_or(SolverOptions {}).threads == 0);
}

TEST_CASE(  // NOLINT
    "MipStartRelax merge keeps the non-optional solver options of the overlay")
{
  // `--set ...relax.solver_options.X` over a block that already exists: the
  // merge dropped algorithm, crossover, presolve and max_fallbacks.
  MipStartRelax base;
  base.solver_options = SolverOptions {
      .crossover = CrossoverMode::none,
  };

  SUBCASE("set fields win, one overlay after the other")
  {
    MipStartRelax fallbacks;
    fallbacks.solver_options = SolverOptions {
        .max_fallbacks = 0,
    };
    base.merge(std::move(fallbacks));

    MipStartRelax rest;
    rest.solver_options = SolverOptions {
        .algorithm = LPAlgo::barrier,
        .threads = 6,
        .presolve = false,
        .barrier_eps = 1e-5,
    };
    base.merge(std::move(rest));

    const auto so = base.solver_options.value_or(SolverOptions {});
    CHECK(so.max_fallbacks == 0);
    CHECK(so.crossover == CrossoverMode::none);
    CHECK(so.algorithm == LPAlgo::barrier);
    CHECK(so.threads == 6);
    CHECK_FALSE(so.presolve);
    CHECK(so.barrier_eps.value_or(0.0) == doctest::Approx(1e-5));

    // What the relaxation solve gets on top of the solve's options.
    SolverOptions eff {
        .threads = 8,
    };
    eff.overlay(so);
    CHECK(eff.max_fallbacks == 0);
    CHECK(eff.crossover == CrossoverMode::none);
  }

  SUBCASE("omitted fields keep the base values")
  {
    base.solver_options = SolverOptions {
        .algorithm = LPAlgo::barrier,
        .crossover = CrossoverMode::none,
        .max_fallbacks = 0,
    };
    MipStartRelax over;
    over.solver_options = SolverOptions {
        .barrier_eps = 1e-4,
    };
    base.merge(std::move(over));
    const auto so = base.solver_options.value_or(SolverOptions {});
    CHECK(so.max_fallbacks == 0);
    CHECK(so.algorithm == LPAlgo::barrier);
    CHECK(so.crossover == CrossoverMode::none);
    CHECK(so.barrier_eps.value_or(0.0) == doctest::Approx(1e-4));
  }
}
