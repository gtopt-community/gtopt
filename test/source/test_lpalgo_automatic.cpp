// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lpalgo_automatic.cpp
 * @brief     `algorithm = automatic`: the solver's own automatic method as
 *            an explicit choice (parse, JSON, overlay, SDDP, CPLEX LPMethod)
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An unset algorithm (`default_algo`) is replaced by the backend's
 * `optimal_options()` (barrier for CPLEX) and by the SDDP pass default
 * (barrier), so before `automatic` no setting reached CPLEX `LPMethod 0`.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/cuopt_barrier_interior.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_algorithm_switch.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_enums.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <unistd.h>

#include "native_option_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// Fresh CPLEX backend, or nullptr when the plugin is not loaded.
[[nodiscard]] std::unique_ptr<SolverBackend> make_cplex_or_null()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("cplex")) {
    return nullptr;
  }
  return reg.create("cplex");
}

/// CPLEX `LPMethod` read back from the native env after @p opts.
[[nodiscard]] double cplex_lp_method(SolverBackend& backend,
                                     const SolverOptions& opts)
{
  backend.apply_options(opts);
  return solver_test::native_num(
      backend.get_native_option("CPXPARAM_LPMethod"));
}

}  // namespace

TEST_CASE("LPAlgo automatic - name, number and enum table")  // NOLINT
{
  static_assert(std::to_underlying(LPAlgo::automatic) == 4);
  static_assert(std::to_underlying(LPAlgo::last_algo) == 5);
  CHECK(enum_name(LPAlgo::automatic) == "automatic");
  CHECK(enum_from_name<LPAlgo>("automatic").value_or(LPAlgo::last_algo)
        == LPAlgo::automatic);
  CHECK(parse_lp_algorithm("automatic") == LPAlgo::automatic);
  CHECK(parse_lp_algorithm("4") == LPAlgo::automatic);
}

TEST_CASE("LPAlgo automatic - JSON round trip")  // NOLINT
{
  const auto parsed =
      daw::json::from_json<SolverOptions>(R"({"algorithm": "automatic"})");
  CHECK(parsed.algorithm == LPAlgo::automatic);

  const SolverOptions original {
      .algorithm = LPAlgo::automatic,
  };
  const auto json = daw::json::to_json(original);
  CHECK(json.contains(R"("automatic")"));
  CHECK(daw::json::from_json<SolverOptions>(json).algorithm
        == LPAlgo::automatic);
}

TEST_CASE("LPAlgo automatic - survives the backend-default overlay")  // NOLINT
{
  // The CPLEX optimal_options() algorithm.
  SolverOptions effective {
      .algorithm = LPAlgo::barrier,
  };
  effective.overlay(SolverOptions {
      .algorithm = LPAlgo::automatic,
  });
  CHECK(effective.algorithm == LPAlgo::automatic);

  SUBCASE("unset still takes the backend default")
  {
    SolverOptions eff {
        .algorithm = LPAlgo::barrier,
    };
    eff.overlay(SolverOptions {});
    CHECK(eff.algorithm == LPAlgo::barrier);
  }
  SUBCASE("a per-pass automatic wins over the base")
  {
    SolverOptions base {
        .algorithm = LPAlgo::dual,
    };
    base.merge_pass(SolverOptions {
        .algorithm = LPAlgo::automatic,
    });
    CHECK(base.algorithm == LPAlgo::automatic);
  }
}

TEST_CASE("LPAlgo automatic - SDDP pass defaults keep it")  // NOLINT
{
  SUBCASE("unset resolves to barrier, as before")
  {
    const PlanningOptionsLP plp {};
    CHECK(plp.sddp_forward_solver_options().algorithm == LPAlgo::barrier);
    CHECK(plp.sddp_backward_solver_options().algorithm == LPAlgo::barrier);
  }
  SUBCASE("explicit automatic stays automatic in both passes")
  {
    PlanningOptions po;
    po.solver_options.algorithm = LPAlgo::automatic;
    const PlanningOptionsLP plp(po);
    CHECK(plp.sddp_forward_solver_options().algorithm == LPAlgo::automatic);
    CHECK(plp.sddp_backward_solver_options().algorithm == LPAlgo::automatic);
    CHECK(plp.monolithic_solver_options().algorithm == LPAlgo::automatic);
  }
}

TEST_CASE("LPAlgo automatic - fallback cycle and barrier predicate")  // NOLINT
{
  static_assert(next_fallback_algo(LPAlgo::automatic) == LPAlgo::dual);
  CHECK(next_fallback_algo(LPAlgo::automatic) == LPAlgo::dual);
  const auto identity = [](LPAlgo a) { return a; };
  CHECK(next_distinct_fallback_algo(LPAlgo::automatic, identity)
        == LPAlgo::dual);

  static_assert(may_run_barrier(LPAlgo::automatic));
  static_assert(may_run_barrier(LPAlgo::barrier));
  static_assert(may_run_barrier(LPAlgo::default_algo));
  static_assert(!may_run_barrier(LPAlgo::dual));
  static_assert(!may_run_barrier(LPAlgo::primal));

  SUBCASE("SDDP forward crossover treats automatic like barrier")
  {
    const SolverOptions interior {
        .algorithm = LPAlgo::automatic,
        .crossover = CrossoverMode::none,
    };
    CHECK(is_interior_solve(interior));
    const auto fwd = resolve_forward_solver_options(
        SolverOptions {
            .algorithm = LPAlgo::automatic,
        },
        /*explicit_options=*/false,
        /*duals_feed_cuts=*/true,
        BasisCrossMode::off,
        /*simulation_pass=*/false);
    CHECK(fwd.crossover == CrossoverMode::automatic);
    const auto seed = switched_pass_options(
        interior, AlgorithmSwitchStage::seed, LPAlgo::dual);
    CHECK(seed.crossover == CrossoverMode::automatic);
  }
  SUBCASE("cuOpt runs CONCURRENT and falls back to barrier")
  {
    CHECK(cuopt_lp_method_for(LPAlgo::automatic) == k_cuopt_method_concurrent);
    CHECK(cuopt_native_lp_algo(LPAlgo::automatic) == LPAlgo::dual);
    const auto cuopt = [](LPAlgo a) { return cuopt_native_lp_algo(a); };
    CHECK(next_distinct_fallback_algo(LPAlgo::automatic, cuopt)
          == LPAlgo::barrier);
  }
}

TEST_CASE("LPAlgo automatic - unmapped-backend note")  // NOLINT
{
  const auto note = automatic_algo_unmapped_note("clp", LPAlgo::automatic);
  REQUIRE(note.has_value());
  CHECK(note.value_or("").contains("clp"));
  CHECK(note.value_or("").contains("automatic"));
  CHECK_FALSE(automatic_algo_unmapped_note("clp", LPAlgo::barrier).has_value());
  CHECK_FALSE(
      automatic_algo_unmapped_note("scip", LPAlgo::default_algo).has_value());
  // Logging twice is harmless (once per solver).
  note_automatic_algo_unmapped_once("scip", LPAlgo::automatic);
  note_automatic_algo_unmapped_once("scip", LPAlgo::automatic);
}

TEST_CASE("LPAlgo automatic - CPLEX .prm LPMethod is overridden")  // NOLINT
{
  using P = SolverCfgPairs;
  const auto ovs =
      cplex_param_file_overrides(P {{"CPXPARAM_LPMethod", "4"}},
                                 CplexTypedParams {
                                     .algorithm = LPAlgo::automatic,
                                 });
  REQUIRE(ovs.size() == 1);
  CHECK(ovs[0].typed == "algorithm = automatic");
  CHECK(cplex_param_file_overrides(P {{"CPXPARAM_LPMethod", "0"}},
                                   CplexTypedParams {
                                       .algorithm = LPAlgo::automatic,
                                   })
            .empty());
}

TEST_CASE(  // NOLINT
    "LPAlgo automatic - CPLEX LPMethod read back from the native env")
{
  auto backend = make_cplex_or_null();
  if (!backend) {
    return;
  }
  CHECK(cplex_lp_method(*backend, SolverOptions {.algorithm = LPAlgo::barrier})
        == doctest::Approx(4.0));
  CHECK(
      cplex_lp_method(*backend, SolverOptions {.algorithm = LPAlgo::automatic})
      == doctest::Approx(0.0));
  CHECK(cplex_lp_method(*backend, SolverOptions {.algorithm = LPAlgo::dual})
        == doctest::Approx(2.0));

  // A .prm pinning barrier: `default` keeps it, `automatic` overrides it.
  namespace fs = std::filesystem;
  const auto dir = fs::temp_directory_path()
      / std::format("gtopt_lpalgo_automatic_{}", ::getpid());
  fs::remove_all(dir);
  fs::create_directories(dir);
  {
    std::ofstream f {dir / "cplex.prm"};
    f << "CPLEX Parameter File Version 22.1.1.0\n";
    f << "CPXPARAM_LPMethod                               4\n";
  }
  const auto prm = (dir / "cplex.prm").string();
  CHECK(cplex_lp_method(*backend,
                        SolverOptions {
                            .algorithm = LPAlgo::default_algo,
                            .param_file = prm,
                        })
        == doctest::Approx(4.0));
  CHECK(cplex_lp_method(*backend,
                        SolverOptions {
                            .algorithm = LPAlgo::automatic,
                            .param_file = prm,
                        })
        == doctest::Approx(0.0));
  fs::remove_all(dir);
}
