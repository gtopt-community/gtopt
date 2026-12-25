// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_options_per_pass.cpp
 * @brief Per-pass solver options reach the solve.
 * @date      2026-12-06
 *
 * `SolverOptions::merge` carries only the optional fields, so the per-pass
 * `algorithm`, `crossover`, `presolve`, `threads`, … of
 * `sddp_options.forward_solver_options` / `backward_solver_options`,
 * `monolithic_options.solver_options` and the cascade per-level blocks were
 * silently dropped.  These tests pin the fix:
 *  - `SolverOptions::merge_pass` layers the non-sentinel non-optional fields;
 *  - per-pass JSON blocks keep OMITTED fields at their sentinels (so an
 *    omitted field never overrides the global / pass default); a
 *    standalone `SolverOptions` JSON keeps its historical defaults, while
 *    the planning `options.solver_options` block uses the sentinels too
 *    (multi-file overlay, test_planning_options_solver_merge.cpp);
 *  - the PlanningOptionsLP accessors, `--set`, the option merges and the
 *    cascade per-level merge all honour the per-pass values.
 */

#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_options.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_monolithic_options.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr auto per_pass_test_json = R"(
  {
    "options": {
      "output_compression": "uncompressed"
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "per_pass",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 100}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "capacity": 50}]
    }
  })";

}  // namespace

TEST_CASE("SolverOptions::merge_pass - non-sentinel fields win")  // NOLINT
{
  SolverOptions base {
      .algorithm = LPAlgo::barrier,
      .threads = 4,
      .presolve = true,
      .log_level = 1,
      .crossover = CrossoverMode::automatic,
      .max_fallbacks = 2,
  };
  base.optimal_eps = 1e-6;

  const SolverOptions pass {
      .algorithm = LPAlgo::dual,
      .threads = 2,
      .presolve = false,
      .optimal_eps = 1e-9,
      .log_level = 3,
      .crossover = CrossoverMode::none,
      .advanced_basis = true,
      .force_barrier_crossover = true,
      .max_fallbacks = 0,
  };
  base.merge_pass(pass);

  CHECK(base.algorithm == LPAlgo::dual);
  CHECK(base.threads == 2);
  CHECK_FALSE(base.presolve);
  CHECK(base.log_level == 3);
  CHECK(base.crossover == CrossoverMode::none);
  CHECK(base.advanced_basis);
  CHECK(base.force_barrier_crossover);
  CHECK(base.max_fallbacks == 0);
  CHECK(base.optimal_eps.value_or(0.0) == doctest::Approx(1e-9));
}

TEST_CASE(
    "SolverOptions::merge_pass - sentinel fields keep the base")  // NOLINT
{
  SolverOptions base {
      .algorithm = LPAlgo::barrier,
      .threads = 4,
      .presolve = false,
      .log_level = 2,
      .crossover = CrossoverMode::primal,
      .advanced_basis = true,
      .max_fallbacks = 1,
  };
  base.feasible_eps = 1e-7;

  base.merge_pass(SolverOptions {});  // every field at its sentinel

  CHECK(base.algorithm == LPAlgo::barrier);
  CHECK(base.threads == 4);
  CHECK_FALSE(base.presolve);
  CHECK(base.log_level == 2);
  CHECK(base.crossover == CrossoverMode::primal);
  CHECK(base.advanced_basis);
  CHECK(base.max_fallbacks == 1);
  CHECK(base.feasible_eps.value_or(0.0) == doctest::Approx(1e-7));
}

TEST_CASE("SolverOptions::merge still ignores non-optional fields")  // NOLINT
{
  // `merge` carries only the optional fields; the multi-file
  // PlanningOptions::merge layers the non-optional ones with merge_pass.
  SolverOptions base {.algorithm = LPAlgo::barrier};
  base.merge(SolverOptions {
      .algorithm = LPAlgo::dual,
  });
  CHECK(base.algorithm == LPAlgo::barrier);
}

TEST_CASE("Per-pass JSON block keeps omitted fields at sentinels")  // NOLINT
{
  const auto sddp = daw::json::from_json<SddpOptions>(std::string_view {
      R"({"forward_solver_options": {"crossover": "primal"},
          "backward_solver_options": {"algorithm": "dual"}})"});
  REQUIRE(sddp.forward_solver_options.has_value());
  const auto& fwd = sddp.forward_solver_options.value_or(SolverOptions {});
  CHECK(fwd.crossover == CrossoverMode::primal);
  CHECK(fwd.algorithm == LPAlgo::default_algo);
  CHECK(fwd.threads == 0);
  CHECK(fwd.presolve);
  CHECK_FALSE(fwd.scaling.has_value());
  CHECK_FALSE(fwd.advanced_basis);

  REQUIRE(sddp.backward_solver_options.has_value());
  const auto& bwd = sddp.backward_solver_options.value_or(SolverOptions {});
  CHECK(bwd.algorithm == LPAlgo::dual);
  CHECK(bwd.threads == 0);
}

TEST_CASE("Top-level solver_options JSON keeps its defaults")  // NOLINT
{
  const auto so = daw::json::from_json<SolverOptions>(std::string_view {"{}"});
  CHECK(so.algorithm == LPAlgo::barrier);
  CHECK(so.threads == 2);
  REQUIRE(so.scaling.has_value());
  // Default since 2026-12-17: the equilibration-aware auto mode
  // (solver_scaling_policy.hpp); `automatic` stays an explicit choice.
  CHECK(so.scaling.value_or(SolverScaling::none)
        == SolverScaling::auto_equilibrated);
}

TEST_CASE(
    "Monolithic and cascade per-pass JSON blocks use sentinels")  // NOLINT
{
  const auto mono = daw::json::from_json<MonolithicOptions>(
      std::string_view {R"({"solver_options": {"presolve": false}})"});
  REQUIRE(mono.solver_options.has_value());
  const auto& m = mono.solver_options.value_or(SolverOptions {});
  CHECK_FALSE(m.presolve);
  CHECK(m.algorithm == LPAlgo::default_algo);
  CHECK(m.threads == 0);

  const auto lvl = daw::json::from_json<CascadeLevelMethod>(std::string_view {
      R"({"forward_solver_options": {"algorithm": "primal"}})"});
  REQUIRE(lvl.forward_solver_options.has_value());
  const auto& lf = lvl.forward_solver_options.value_or(SolverOptions {});
  CHECK(lf.algorithm == LPAlgo::primal);
  CHECK(lf.threads == 0);
}

TEST_CASE(
    "PlanningOptionsLP - per-pass non-optional fields reach the pass")  // NOLINT
{
  PlanningOptions planning;
  planning.solver_options.optimal_eps = 1e-6;
  planning.sddp_options.forward_solver_options = SolverOptions {
      .algorithm = LPAlgo::dual,
      .presolve = false,
      .crossover = CrossoverMode::none,
      .advanced_basis = true,
  };
  planning.sddp_options.backward_solver_options = SolverOptions {
      .algorithm = LPAlgo::primal,
      .threads = 3,
  };
  planning.monolithic_options.solver_options = SolverOptions {
      .algorithm = LPAlgo::dual,
      .crossover = CrossoverMode::primal,
  };

  const PlanningOptionsLP plp(planning);

  const auto fwd = plp.sddp_forward_solver_options();
  CHECK(fwd.algorithm == LPAlgo::dual);
  CHECK_FALSE(fwd.presolve);
  CHECK(fwd.crossover == CrossoverMode::none);
  // A case-level advanced_basis is dropped: warm
  // re-solves are requested internally, per solve.
  CHECK_FALSE(fwd.advanced_basis);
  CHECK(fwd.threads == 1);  // omitted → SDDP pass default
  CHECK(fwd.optimal_eps.value_or(0.0) == doctest::Approx(1e-6));

  const auto bwd = plp.sddp_backward_solver_options();
  CHECK(bwd.algorithm == LPAlgo::primal);
  CHECK(bwd.threads == 3);
  CHECK(bwd.presolve);
  CHECK(bwd.crossover == CrossoverMode::automatic);

  const auto mono = plp.monolithic_solver_options();
  CHECK(mono.algorithm == LPAlgo::dual);
  CHECK(mono.crossover == CrossoverMode::primal);
}

TEST_CASE(
    "PlanningOptionsLP - omitted per-pass fields keep global values")  // NOLINT
{
  PlanningOptions planning;
  planning.solver_options.algorithm = LPAlgo::primal;
  planning.solver_options.threads = 6;
  planning.solver_options.crossover = CrossoverMode::dual;
  // A per-pass block that only sets an optional field.
  planning.sddp_options.forward_solver_options = SolverOptions {
      .optimal_eps = 1e-8,
  };

  const PlanningOptionsLP plp(planning);
  const auto fwd = plp.sddp_forward_solver_options();
  CHECK(fwd.algorithm == LPAlgo::primal);
  CHECK(fwd.threads == 6);
  CHECK(fwd.crossover == CrossoverMode::dual);
  CHECK(fwd.optimal_eps.value_or(0.0) == doctest::Approx(1e-8));

  // No per-pass block at all: pass defaults on the global sentinels.
  const PlanningOptionsLP plain {PlanningOptions {}};
  const auto f0 = plain.sddp_forward_solver_options();
  CHECK(f0.algorithm == LPAlgo::barrier);
  CHECK(f0.threads == 1);
  CHECK(f0.crossover == CrossoverMode::automatic);
}

TEST_CASE("PlanningOptionsLP - JSON per-pass block reaches the pass")  // NOLINT
{
  // The plp2gtopt-style block: before the algorithm and
  // advanced_basis were dropped and the forward ran barrier.
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {per_pass_test_json});
  auto overlay = daw::json::from_json<SddpOptions>(std::string_view {
      R"({"forward_solver_options": {"algorithm": "dual",
                                     "advanced_basis": true}})"});
  planning.options.sddp_options.merge(std::move(overlay));

  const PlanningOptionsLP plp(planning.options);
  const auto fwd = plp.sddp_forward_solver_options();
  CHECK(fwd.algorithm == LPAlgo::dual);
  CHECK_FALSE(fwd.advanced_basis);  // case-level value dropped (#973)
  CHECK(fwd.threads == 1);  // omitted in JSON → pass default, not 2
}

TEST_CASE("--set per-pass solver fields reach the accessors")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {per_pass_test_json});
  REQUIRE(apply_set_options(
      planning,
      {
          "sddp_options.forward_solver_options.crossover=primal",
          "sddp_options.forward_solver_options.algorithm=barrier",
          "sddp_options.backward_solver_options.presolve=false",
          "monolithic_options.solver_options.algorithm=dual",
      }));

  const PlanningOptionsLP plp(planning.options);
  const auto fwd = plp.sddp_forward_solver_options();
  CHECK(fwd.crossover == CrossoverMode::primal);
  CHECK(fwd.algorithm == LPAlgo::barrier);
  CHECK(fwd.threads == 1);

  const auto bwd = plp.sddp_backward_solver_options();
  CHECK_FALSE(bwd.presolve);

  const auto mono = plp.monolithic_solver_options();
  CHECK(mono.algorithm == LPAlgo::dual);
}

TEST_CASE("SddpOptions::merge layers per-pass non-optional fields")  // NOLINT
{
  SddpOptions base;
  base.forward_solver_options = SolverOptions {
      .algorithm = LPAlgo::barrier,
      .crossover = CrossoverMode::primal,
  };
  SddpOptions overlay;
  overlay.forward_solver_options = SolverOptions {
      .algorithm = LPAlgo::dual,
  };
  base.merge(std::move(overlay));

  REQUIRE(base.forward_solver_options.has_value());
  const auto& fwd = base.forward_solver_options.value_or(SolverOptions {});
  CHECK(fwd.algorithm == LPAlgo::dual);
  CHECK(fwd.crossover == CrossoverMode::primal);  // overlay omitted it
}

TEST_CASE(
    "MonolithicOptions::merge layers per-pass non-optional fields")  // NOLINT
{
  MonolithicOptions base;
  base.solver_options = SolverOptions {
      .algorithm = LPAlgo::barrier,
  };
  MonolithicOptions overlay;
  overlay.solver_options = SolverOptions {
      .presolve = false,
  };
  base.merge(std::move(overlay));

  REQUIRE(base.solver_options.has_value());
  const auto& so = base.solver_options.value_or(SolverOptions {});
  CHECK(so.algorithm == LPAlgo::barrier);
  CHECK_FALSE(so.presolve);
}

TEST_CASE(
    "CascadeLevelMethod::merge_solver_opts honours level fields")  // NOLINT
{
  std::optional<SolverOptions> base = SolverOptions {
      .algorithm = LPAlgo::barrier,
      .threads = 1,
  };
  const std::optional<SolverOptions> level = SolverOptions {
      .algorithm = LPAlgo::dual,
      .crossover = CrossoverMode::none,
  };
  CascadeLevelMethod::merge_solver_opts(base, level);

  REQUIRE(base.has_value());
  const auto& so = base.value_or(SolverOptions {});
  CHECK(so.algorithm == LPAlgo::dual);
  CHECK(so.crossover == CrossoverMode::none);
  CHECK(so.threads == 1);  // level omitted it

  std::optional<SolverOptions> empty;
  CascadeLevelMethod::merge_solver_opts(empty, level);
  REQUIRE(empty.has_value());
  CHECK(empty.value_or(SolverOptions {}).algorithm == LPAlgo::dual);
}
