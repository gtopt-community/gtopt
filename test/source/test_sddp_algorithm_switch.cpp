// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_algorithm_switch.cpp
 * @brief     Mixed LP algorithm schedule of SDDP / cascade
 *            (`algorithm_switch_iteration`, `algorithm_after_switch`)
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Three tiers:
 *   1. the pure schedule helpers of sddp_algorithm_switch.hpp;
 *   2. option plumbing: JSON, merge, PlanningOptionsLP accessor,
 *      cascade per-level override;
 *   3. small end-to-end runs (HiGHS when available): the switch keeps
 *      the bounds of a run without it, each iteration records the
 *      algorithm it solved with, and a cascade restarts the count at
 *      every level.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_algorithm_switch.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool algo_switch_highs_available()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("highs");
}

class AlgoSwitchTestableCascade : public CascadePlanningMethod
{
public:
  using CascadePlanningMethod::CascadePlanningMethod;

  [[nodiscard]] auto level_opts(
      const std::optional<CascadeLevelMethod>& level) const -> SDDPOptions
  {
    return build_level_sddp_opts(level, -1);
  }
};

[[nodiscard]] auto barrier_options() -> SolverOptions
{
  SolverOptions so;
  so.algorithm = LPAlgo::barrier;
  return so;
}

struct AlgoSwitchRun
{
  std::vector<SDDPIterationResult> results;
  int switch_logs {0};
};

/// The 5-phase reservoir fixture, barrier on both passes, with
/// `algorithm_switch_iteration = @p switch_iteration`.
[[nodiscard]] auto run_reservoir_sddp(int switch_iteration) -> AlgoSwitchRun
{
  auto planning = make_5phase_reservoir_planning();
  if (algo_switch_highs_available()) {
    planning.options.lp_matrix_options.solver_name = "highs";
  }
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 30;
  opts.convergence_tol = 1e-5;
  opts.forward_solver_options = barrier_options();
  opts.backward_solver_options = barrier_options();
  opts.algorithm_switch_iteration = switch_iteration;

  const gtopt::test::LogCapture logs(8192);
  SDDPMethod sddp(plp, opts);
  auto res = sddp.solve();
  REQUIRE(res.has_value());

  AlgoSwitchRun out {.results = std::move(*res)};
  for (const auto& m : logs.messages()) {
    if (m.contains("switching forward/backward algorithm")) {
      ++out.switch_logs;
    }
  }
  return out;
}

/// Training iterations only (the simulation pass records no algorithm).
[[nodiscard]] auto training_results(const std::vector<SDDPIterationResult>& v)
    -> std::vector<SDDPIterationResult>
{
  std::vector<SDDPIterationResult> out;
  std::ranges::copy_if(v,
                       std::back_inserter(out),
                       [](const SDDPIterationResult& r)
                       { return r.forward_algorithm != LPAlgo::default_algo; });
  return out;
}

}  // namespace

// ─── 1. Pure schedule helpers ──────────────────────────────────────────────

TEST_CASE("algorithm_switch_stage - before / seed / after")  // NOLINT
{
  SUBCASE("off: every iteration keeps the configured algorithm")
  {
    for (const long long it : {0LL, 1LL, 5LL, 100LL}) {
      CHECK(algorithm_switch_stage(0, it) == AlgorithmSwitchStage::before);
      CHECK(algorithm_switch_stage(-3, it) == AlgorithmSwitchStage::before);
    }
  }
  SUBCASE("N = 3: 0, 1 before; 2 seed; 3.. after")
  {
    CHECK(algorithm_switch_stage(3, 0) == AlgorithmSwitchStage::before);
    CHECK(algorithm_switch_stage(3, 1) == AlgorithmSwitchStage::before);
    CHECK(algorithm_switch_stage(3, 2) == AlgorithmSwitchStage::seed);
    CHECK(algorithm_switch_stage(3, 3) == AlgorithmSwitchStage::after);
    CHECK(algorithm_switch_stage(3, 40) == AlgorithmSwitchStage::after);
  }
  SUBCASE("N = 1: the first iteration seeds, the second switches")
  {
    CHECK(algorithm_switch_stage(1, 0) == AlgorithmSwitchStage::seed);
    CHECK(algorithm_switch_stage(1, 1) == AlgorithmSwitchStage::after);
  }
}

TEST_CASE("switched_pass_options - per stage")  // NOLINT
{
  SolverOptions base;
  base.algorithm = LPAlgo::barrier;
  base.crossover = CrossoverMode::none;
  base.presolve = true;
  base.threads = 3;
  base.advanced_basis = false;

  SUBCASE("before: unchanged")
  {
    const auto so =
        switched_pass_options(base, AlgorithmSwitchStage::before, LPAlgo::dual);
    CHECK(so.algorithm == LPAlgo::barrier);
    CHECK(so.crossover == CrossoverMode::none);
    CHECK_FALSE(so.advanced_basis);
  }
  SUBCASE("seed: interior barrier is crossed over, algorithm kept")
  {
    const auto so =
        switched_pass_options(base, AlgorithmSwitchStage::seed, LPAlgo::dual);
    CHECK(so.algorithm == LPAlgo::barrier);
    CHECK(so.crossover == CrossoverMode::automatic);
    CHECK_FALSE(so.advanced_basis);
  }
  SUBCASE("seed: an explicit crossover and a simplex stay untouched")
  {
    auto with_x = base;
    with_x.crossover = CrossoverMode::primal;
    CHECK(
        switched_pass_options(with_x, AlgorithmSwitchStage::seed, LPAlgo::dual)
            .crossover
        == CrossoverMode::primal);
    auto simplex = base;
    simplex.algorithm = LPAlgo::primal;
    CHECK(
        switched_pass_options(simplex, AlgorithmSwitchStage::seed, LPAlgo::dual)
            .crossover
        == CrossoverMode::none);
  }
  SUBCASE("after: algorithm_after_switch + advanced basis, rest kept")
  {
    const auto so =
        switched_pass_options(base, AlgorithmSwitchStage::after, LPAlgo::dual);
    CHECK(so.algorithm == LPAlgo::dual);
    CHECK(so.advanced_basis);
    CHECK(so.presolve);
    CHECK(so.threads == 3);
    CHECK(
        switched_pass_options(base, AlgorithmSwitchStage::after, LPAlgo::primal)
            .algorithm
        == LPAlgo::primal);
  }
}

TEST_CASE("switched_basis_cross_mode - off becomes full_cross")  // NOLINT
{
  CHECK(switched_basis_cross_mode(BasisCrossMode::off,
                                  AlgorithmSwitchStage::before)
        == BasisCrossMode::off);
  CHECK(
      switched_basis_cross_mode(BasisCrossMode::off, AlgorithmSwitchStage::seed)
      == BasisCrossMode::full_cross);
  CHECK(switched_basis_cross_mode(BasisCrossMode::off,
                                  AlgorithmSwitchStage::after)
        == BasisCrossMode::full_cross);
  // A configured reuse mode is the user's choice: kept.
  CHECK(switched_basis_cross_mode(BasisCrossMode::warm,
                                  AlgorithmSwitchStage::after)
        == BasisCrossMode::warm);
  CHECK(switched_basis_cross_mode(BasisCrossMode::forward_to_backward,
                                  AlgorithmSwitchStage::seed)
        == BasisCrossMode::forward_to_backward);
}

// ─── 2. Option plumbing ────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "algorithm_switch_iteration - JSON, merge, accessor, cascade")
{
  SUBCASE("JSON parse and absent")
  {
    const auto opts = daw::json::from_json<SddpOptions>(std::string_view {
        R"({"algorithm_switch_iteration": 10, "algorithm_after_switch": "primal"})"});
    CHECK(opts.algorithm_switch_iteration.value_or(-1) == 10);
    CHECK(opts.algorithm_after_switch.value_or(LPAlgo::barrier)
          == LPAlgo::primal);
    const auto none =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(none.algorithm_switch_iteration.has_value());
    CHECK_FALSE(none.algorithm_after_switch.has_value());
  }
  SUBCASE("JSON round trip")
  {
    SddpOptions src;
    src.algorithm_switch_iteration = 2;
    src.algorithm_after_switch = LPAlgo::dual;
    const auto json = daw::json::to_json(src);
    const auto back = daw::json::from_json<SddpOptions>(json);
    CHECK(back.algorithm_switch_iteration.value_or(-1) == 2);
    CHECK(back.algorithm_after_switch.value_or(LPAlgo::barrier)
          == LPAlgo::dual);
  }
  SUBCASE("unknown algorithm name is rejected")
  {
    CHECK_THROWS(
        std::ignore = daw::json::from_json<SddpOptions>(
            std::string_view {R"({"algorithm_after_switch": "simplexx"})"}));
  }
  SUBCASE("merge: overlay wins, unset keeps the base")
  {
    SddpOptions base;
    base.algorithm_switch_iteration = 5;
    SddpOptions overlay;
    overlay.algorithm_switch_iteration = 2;
    overlay.algorithm_after_switch = LPAlgo::primal;
    base.merge(std::move(overlay));
    CHECK(base.algorithm_switch_iteration.value_or(-1) == 2);
    CHECK(base.algorithm_after_switch.value_or(LPAlgo::dual) == LPAlgo::primal);
    base.merge(SddpOptions {});
    CHECK(base.algorithm_switch_iteration.value_or(-1) == 2);
  }
  SUBCASE("PlanningOptionsLP accessor: default off / dual")
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    {
      const PlanningLP plp(Planning {planning});
      CHECK(plp.options().sddp_algorithm_switch_iteration() == 0);
      CHECK(plp.options().sddp_algorithm_after_switch() == LPAlgo::dual);
    }
    planning.options.sddp_options.algorithm_switch_iteration = 7;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_algorithm_switch_iteration() == 7);
  }
  SUBCASE("resolved SDDPOptions default is off")
  {
    const SDDPOptions opts;
    CHECK(opts.algorithm_switch_iteration == 0);
    CHECK(opts.algorithm_after_switch == LPAlgo::dual);
  }
  SUBCASE("cascade per-level override and cascade-wide value")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.algorithm_switch_iteration = 4;
    {
      const AlgoSwitchTestableCascade cascade(SDDPOptions {base},
                                              CascadeOptions {});
      CascadeLevelMethod level;
      level.algorithm_switch_iteration = OptInt {10};
      level.algorithm_after_switch = OptName {"primal"};
      const auto lo = cascade.level_opts(level);
      CHECK(lo.algorithm_switch_iteration == 10);
      CHECK(lo.algorithm_after_switch == LPAlgo::primal);
      const auto inherited = cascade.level_opts(CascadeLevelMethod {});
      CHECK(inherited.algorithm_switch_iteration == 4);
      CHECK(inherited.algorithm_after_switch == LPAlgo::dual);
    }
    {
      CascadeOptions copts;
      copts.sddp_options.algorithm_switch_iteration = 2;
      const AlgoSwitchTestableCascade cascade(SDDPOptions {base},
                                              std::move(copts));
      CHECK(cascade.level_opts(std::nullopt).algorithm_switch_iteration == 2);
    }

    CascadeLevelMethod merged;
    CascadeLevelMethod overlay;
    overlay.algorithm_switch_iteration = OptInt {2};
    overlay.algorithm_after_switch = OptName {"dual"};
    merged.merge(overlay);
    CHECK(merged.algorithm_switch_iteration.value_or(-1) == 2);
    CHECK(merged.algorithm_after_switch.value_or("") == "dual");

    const auto parsed = daw::json::from_json<
        CascadeLevelMethod>(std::string_view {
        R"({"algorithm_switch_iteration": 10, "algorithm_after_switch": "dual"})"});
    CHECK(parsed.algorithm_switch_iteration.value_or(-1) == 10);
    CHECK(parsed.algorithm_after_switch.value_or("") == "dual");
  }
}

// ─── 3. End-to-end ─────────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "SDDP algorithm switch - barrier then dual keeps the bounds")
{
  const auto plain = run_reservoir_sddp(0);
  const auto mixed = run_reservoir_sddp(2);

  const auto plain_train = training_results(plain.results);
  const auto mixed_train = training_results(mixed.results);
  REQUIRE_FALSE(plain_train.empty());
  REQUIRE(mixed_train.size() >= 3);

  // No switch: every iteration solves with the configured barrier.
  CHECK(plain.switch_logs == 0);
  for (const auto& r : plain_train) {
    CHECK(r.forward_algorithm == LPAlgo::barrier);
    CHECK(r.backward_algorithm == LPAlgo::barrier);
  }

  // Switch at 2: iterations 0, 1 barrier, 2.. dual; one INFO line.
  CHECK(mixed.switch_logs == 1);
  for (std::size_t i = 0; i < mixed_train.size(); ++i) {
    const auto expected = i < 2 ? LPAlgo::barrier : LPAlgo::dual;
    CAPTURE(i);
    CHECK(mixed_train[i].forward_algorithm == expected);
    CHECK(mixed_train[i].backward_algorithm == expected);
  }

  // Same converged bounds: the algorithm (and the warm basis) only
  // changes how each LP optimum is reached.
  const auto& a = plain.results.back();
  const auto& b = mixed.results.back();
  CHECK(plain_train.back().converged);
  CHECK(mixed_train.back().converged);
  const auto rel = [](double x, double y)
  { return std::abs(x - y) / std::max(1.0, std::abs(x)); };
  CHECK(rel(a.upper_bound, b.upper_bound) < 1e-4);
  CHECK(rel(plain_train.back().lower_bound, mixed_train.back().lower_bound)
        < 1e-4);
}

TEST_CASE(  // NOLINT
    "Cascade algorithm switch - the count restarts at every level")
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  if (algo_switch_highs_available()) {
    planning.options.lp_matrix_options.solver_name = "highs";
  }
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 20;
  base.min_iterations = 1;
  base.convergence_tol = 1e-5;
  base.apertures = std::vector<Uid> {};
  base.forward_solver_options = barrier_options();
  base.backward_solver_options = barrier_options();

  constexpr int level_iters = 3;
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"warmup"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {level_iters},
                  .min_iterations = OptInt {level_iters},
                  .apertures = Array<Uid> {},
                  .algorithm_switch_iteration = OptInt {1},
              },
      },
      CascadeLevel {
          .name = OptName {"final"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {false},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {level_iters},
                  .min_iterations = OptInt {level_iters},
                  .apertures = Array<Uid> {},
                  .algorithm_switch_iteration = OptInt {1},
                  .algorithm_after_switch = OptName {"dual"},
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };

  const gtopt::test::LogCapture logs(8192);
  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  const auto result = solver.solve(planning_lp, SolverOptions {});
  REQUIRE(result.has_value());
  REQUIRE(solver.level_stats().size() == 2);

  const auto train = training_results(solver.all_results());
  std::size_t pos = 0;
  for (const auto& stats : solver.level_stats()) {
    REQUIRE(stats.iterations >= 2);
    REQUIRE(pos + static_cast<std::size_t>(stats.iterations) <= train.size());
    for (int k = 0; k < stats.iterations; ++k, ++pos) {
      // Each level: its first iteration barrier, then dual.
      const auto expected = k < 1 ? LPAlgo::barrier : LPAlgo::dual;
      CAPTURE(pos);
      CHECK(train[pos].forward_algorithm == expected);
      CHECK(train[pos].backward_algorithm == expected);
    }
  }

  int switch_logs = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains("switching forward/backward algorithm")) {
      ++switch_logs;
    }
  }
  CHECK(switch_logs == 2);
}
