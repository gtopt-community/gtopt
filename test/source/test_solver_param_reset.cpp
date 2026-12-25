// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_param_reset.cpp
 * @brief     A later option bundle never inherits the native parameters an
 *            earlier bundle set on the same backend (reset_native_params)
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One backend runs many solves with different `SolverOptions` (a MIP then
 * its fixed-LP duals, SDDP forward / backward passes, robust retries).
 * `apply_options` writes only what a bundle sets, so without a reset a MIP
 * gap, time limit, scaling, barrier tolerance or MIP root algorithm of an
 * earlier bundle stays in force for every later LP solve.
 *
 * The check is read back from the solver: the LP bundle applied after the
 * MIP bundle must leave every listed native parameter at the value the LP
 * bundle alone leaves on a fresh backend.  `reset_native_params = false`
 * keeps the old behaviour reachable (the MIP gap survives).
 */

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "native_option_test_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

using solver_test::native_equals;
using solver_test::native_text;

/// Native names of the parameters the MIP bundle sets and the LP bundle
/// leaves unset, plus the native name of the relative MIP gap.
struct ResetNames
{
  std::vector<std::string_view> leaked;
  std::string_view mip_gap;
};

[[nodiscard]] std::optional<ResetNames> reset_names(std::string_view solver)
{
  if (solver == "cplex") {
    return ResetNames {
        .leaked =
            {
                "CPXPARAM_MIP_Tolerances_MIPGap",
                "CPXPARAM_MIP_Tolerances_AbsMIPGap",
                "CPXPARAM_TimeLimit",
                "CPXPARAM_Read_Scale",
                "CPXPARAM_Barrier_ConvergeTol",
                "CPXPARAM_MIP_Strategy_StartAlgorithm",
                "CPXPARAM_Emphasis_Memory",
                "CPXPARAM_Simplex_Tolerances_Optimality",
                "CPXPARAM_Simplex_Tolerances_Feasibility",
            },
        .mip_gap = "CPXPARAM_MIP_Tolerances_MIPGap",
    };
  }
  if (solver == "highs") {
    return ResetNames {
        .leaked =
            {
                "mip_rel_gap",
                "mip_abs_gap",
                "time_limit",
                "simplex_scale_strategy",
                "ipm_optimality_tolerance",
                "dual_feasibility_tolerance",
                "primal_feasibility_tolerance",
            },
        .mip_gap = "mip_rel_gap",
    };
  }
  return std::nullopt;
}

/// The plain LP bundle of the later solves: sets none of the MIP fields.
[[nodiscard]] SolverOptions lp_options(std::optional<bool> reset = {})
{
  SolverOptions so;
  so.algorithm = LPAlgo::dual;
  so.threads = 1;
  so.reset_native_params = reset;
  return so;
}

/// An earlier MIP / robust-style bundle on the same backend.
[[nodiscard]] SolverOptions mip_options()
{
  SolverOptions so;
  so.algorithm = LPAlgo::barrier;
  so.threads = 1;
  so.mip_gap = 0.2;
  so.mip_gap_abs = 7.0;
  so.time_limit = 77.0;
  so.scaling = SolverScaling::aggressive;
  so.barrier_eps = 3e-5;
  so.mip_lp_algorithm = LPAlgo::barrier;
  so.mip_heuristic_effort = 0.5;
  so.memory_emphasis = true;
  so.optimal_eps = 4e-7;
  so.feasible_eps = 5e-7;
  return so;
}

using Snapshot = std::vector<std::optional<SolverBackend::NativeOptionValue>>;

[[nodiscard]] Snapshot snapshot(const SolverBackend& backend,
                                const ResetNames& names)
{
  Snapshot out;
  out.reserve(names.leaked.size());
  for (const auto name : names.leaked) {
    out.push_back(backend.get_native_option(name));
  }
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Solver params: an LP bundle after a MIP bundle runs at its own values"
    * doctest::test_suite("solver_matrix"))
{
  for (const auto& solver : solver_test::sweep_solvers({"cuopt", "scip"})) {
    const auto names = reset_names(solver);
    if (!names.has_value()) {
      continue;  // a plugin this test has no native names for
    }
    CAPTURE(solver);
    const bool ran = solver_test::run_or_skip_license(
        [&]
        {
          // Reference: the LP bundle alone on a fresh backend.
          auto fresh = SolverRegistry::instance().create(solver);
          REQUIRE(fresh != nullptr);
          fresh->apply_options(lp_options());
          const auto want = snapshot(*fresh, *names);

          auto backend = SolverRegistry::instance().create(solver);
          REQUIRE(backend != nullptr);
          backend->apply_options(mip_options());
          {
            const auto gap = backend->get_native_option(names->mip_gap);
            INFO("MIP bundle " << names->mip_gap << " = " << native_text(gap));
            REQUIRE(native_equals(gap, 0.2));
          }

          SUBCASE("default: reset to the LP bundle's own values")
          {
            backend->apply_options(lp_options());
            const auto got = snapshot(*backend, *names);
            for (std::size_t i = 0; i < got.size(); ++i) {
              INFO(solver << " " << names->leaked[i] << " = "
                          << native_text(got[i]) << ", want "
                          << native_text(want[i]));
              REQUIRE(want[i].has_value());
              CHECK(native_equals(got[i], *want[i]));
            }
          }

          SUBCASE("reset_native_params = true, explicit")
          {
            backend->apply_options(lp_options(true));
            const auto gap = backend->get_native_option(names->mip_gap);
            REQUIRE(want.front().has_value());
            CHECK(native_equals(gap, *want.front()));
          }

          SUBCASE("an explicit zero gap is applied, not ignored")
          {
            // `mip_gap = 0` with `mip_gap_abs` set: only the absolute
            // test may stop the MIP.
            auto zero = mip_options();
            zero.mip_gap = 0.0;
            backend->apply_options(zero);
            CHECK(
                native_equals(backend->get_native_option(names->mip_gap), 0.0));
          }

          SUBCASE("reset_native_params = false keeps the old behaviour")
          {
            backend->apply_options(lp_options(false));
            CHECK(
                native_equals(backend->get_native_option(names->mip_gap), 0.2));
          }
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}

TEST_CASE(  // NOLINT
    "Solver params: the reset keeps an engaged robust solve"
    * doctest::test_suite("solver_matrix"))
{
  for (const auto& solver : solver_test::sweep_solvers({"cuopt", "scip"})) {
    const auto names = reset_names(solver);
    if (!names.has_value()) {
      continue;
    }
    CAPTURE(solver);
    const bool ran = solver_test::run_or_skip_license(
        [&]
        {
          auto backend = SolverRegistry::instance().create(solver);
          REQUIRE(backend != nullptr);
          auto so = lp_options();
          so.feasible_eps = 3e-8;
          backend->apply_options(so);
          backend->engage_robust_solve();
          // A different bundle while engaged: the reset must not drop the
          // robust tolerances (x 10 of the bundle's 3e-8).
          so.time_limit = 55.0;
          backend->apply_options(so);
          const auto* feas_name = solver == "cplex"
              ? "CPXPARAM_Simplex_Tolerances_Feasibility"
              : "primal_feasibility_tolerance";
          const auto got = backend->get_native_option(feas_name);
          INFO(feas_name << " = " << native_text(got));
          CHECK(native_equals(got, 3e-7));
          backend->disengage_robust_solve();
          CHECK(native_equals(backend->get_native_option(feas_name), 3e-8));
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}
