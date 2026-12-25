// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_elastic_second_pass_barrier.cpp
 * @brief     No elastic second pass after a barrier + crossover pass 1
 * @date      2026-12-20
 *
 * Owner decision 2026-12-20: the elastic clone's `elastic_second_pass`
 * re-solve kept `force_barrier_crossover` from the pass-1 options, so
 * after a barrier + crossover pass 1 the "dual" pass 2 was another full
 * cold barrier + crossover of the same clone.  Such a pass 1 now gets no
 * pass 2 (`elastic_first_pass_is_barrier_crossover`); every other pass 1
 * keeps it.
 */

#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "require_value.hpp"

using namespace gtopt;

namespace
{

/// Three states in [0, 100] parked at 0 and an installed cut
/// x1 + x2 + x3 >= 5: the elastic clone must repair 5 units, and every
/// state carries the same (unique) price.
[[nodiscard]] FlatLinearProblem make_second_pass_lp()
{
  LinearProblem lp("elastic_second_pass_barrier");
  std::vector<ColIndex> deps;
  deps.reserve(3);
  for (int i = 0; i < 3; ++i) {
    deps.push_back(lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
        .class_name = "Reservoir",
        .variable_name = "eini",
        .variable_uid = i + 1,
    }));
  }
  SparseRow row {
      .lowb = 5.0,
      .uppb = LinearProblem::DblMax,
      .class_name = "Reservoir",
      .constraint_name = "installed_fcut",
      .variable_uid = 1,
  };
  for (const auto dep : deps) {
    row[dep] = 1.0;
  }
  std::ignore = lp.add_row(std::move(row));
  LpMatrixOptions mopts;
  mopts.scale_objective = 1000.0;
  mopts.equilibration_method = LpEquilibrationMethod::none;
  return lp.flatten(mopts);
}

struct ElasticRun
{
  std::size_t clone_solves {0};
  double v_first_pass {0.0};
  double second_pass_seconds {0.0};
  double v_gap {0.0};
  std::map<ColIndex, double> cut_coefs;
  double cut_lowb {0.0};
};

/// Elastic filter solve of the fixture with pass-1 options @p opts and
/// configured pass 2 @p second_pass; the clone's solve count and the
/// elastic_recursive cut built from it.
[[nodiscard]] ElasticRun run_elastic(const SolverOptions& opts,
                                     std::optional<LPAlgo> second_pass)
{
  LinearInterface li("", make_second_pass_lp());
  std::ignore = li.initial_solve();
  REQUIRE(li.is_optimal());
  std::vector<StateVariable> svars;
  svars.reserve(3);
  std::vector<StateVarLink> links;
  for (int i = 0; i < 3; ++i) {
    const auto dep = ColIndex {i};
    li.set_col(dep, 0.0);
    svars.emplace_back(
        StateVariable::LPKey {}, ColIndex {300 + i}, 1.0, LpContext {});
    svars.back().set_col_sol(0.0);
    links.push_back(StateVarLink {
        .source_col = ColIndex {300 + i},
        .dependent_col = dep,
        .target_phase_index = PhaseIndex {1},
        .trial_value = 0.0,
        .source_low = 0.0,
        .source_upp = 100.0,
        .state_var = &svars.back(),
        .uid = Uid {i + 1},
    });
  }
  ElasticCostPolicy policy {
      .model = ElasticCostPolicy::Model::unit,
  };
  policy.uncapped_slacks = true;
  policy.fcut_z_factor = 2.0;
  policy.second_pass = second_pass;
  const std::vector<RowIndex> fcut_rows {RowIndex {0}};
  auto elastic_opt =
      elastic_filter_solve(li, links, 1.0, opts, policy, fcut_rows);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  ElasticRun run {
      .clone_solves = elastic.clone.solver_stats().total_solve_calls(),
      .v_first_pass = elastic.v_first_pass,
      .second_pass_seconds = elastic.second_pass_seconds,
      .v_gap = elastic.clone.get_obj_value(),
      .cut_coefs = {},
      .cut_lowb = 0.0,
  };
  auto res = build_elastic_recursive_cut(elastic, links, LpContext {}, 1e-8);
  REQUIRE(res.status == PlpCutStatus::cuts_added);
  const auto& cut = res.cuts.front();
  for (const auto& [col, coef] : cut.cmap) {
    run.cut_coefs.emplace(col, coef);
  }
  run.cut_lowb = cut.lowb;
  return run;
}

[[nodiscard]] SolverOptions barrier_crossover(CrossoverMode crossover)
{
  return SolverOptions {
      .algorithm = LPAlgo::barrier,
      .crossover = crossover,
  };
}

/// Pass-1 options of the aperture time-out elastic retry
/// (`aperture_timeout_elastic_options`): forced barrier + primal crossover.
[[nodiscard]] SolverOptions forced_barrier_crossover()
{
  SolverOptions opts {
      .algorithm = LPAlgo::dual,
  };
  opts.force_barrier_crossover = true;
  return opts;
}

}  // namespace

TEST_CASE(  // NOLINT
    "elastic_first_pass_is_barrier_crossover - the rule")
{
  using enum CrossoverMode;
  SUBCASE("barrier with crossover on")
  {
    for (const auto mode : {automatic, primal, dual}) {
      CAPTURE(enum_name(mode));
      CHECK(elastic_first_pass_is_barrier_crossover(barrier_crossover(mode)));
    }
  }
  SUBCASE("barrier without crossover keeps its pass 2")
  {
    CHECK_FALSE(
        elastic_first_pass_is_barrier_crossover(barrier_crossover(none)));
  }
  SUBCASE("force_barrier_crossover, whatever algorithm / crossover")
  {
    for (const auto algo :
         {LPAlgo::default_algo, LPAlgo::primal, LPAlgo::dual, LPAlgo::barrier})
    {
      for (const auto mode : {automatic, none}) {
        auto opts = forced_barrier_crossover();
        opts.algorithm = algo;
        opts.crossover = mode;
        CHECK(elastic_first_pass_is_barrier_crossover(opts));
      }
    }
  }
  SUBCASE("simplex and automatic first passes are not barrier + crossover")
  {
    for (const auto algo : {LPAlgo::default_algo, LPAlgo::primal, LPAlgo::dual})
    {
      CHECK_FALSE(elastic_first_pass_is_barrier_crossover(
          SolverOptions {.algorithm = algo}));
    }
  }
  SUBCASE("advanced_basis wins: a warm start is a simplex solve")
  {
    auto forced = forced_barrier_crossover();
    forced.advanced_basis = true;
    CHECK_FALSE(elastic_first_pass_is_barrier_crossover(forced));
    auto barrier = barrier_crossover(primal);
    barrier.advanced_basis = true;
    CHECK_FALSE(elastic_first_pass_is_barrier_crossover(barrier));
  }
  SUBCASE("effective_elastic_second_pass")
  {
    CHECK_FALSE(
        effective_elastic_second_pass(LPAlgo::dual, barrier_crossover(primal))
            .has_value());
    CHECK_FALSE(
        effective_elastic_second_pass(LPAlgo::dual, forced_barrier_crossover())
            .has_value());
    CHECK(effective_elastic_second_pass(LPAlgo::dual, barrier_crossover(none))
          == std::optional {LPAlgo::dual});
    CHECK(effective_elastic_second_pass(
              LPAlgo::primal, SolverOptions {.algorithm = LPAlgo::dual})
          == std::optional {LPAlgo::primal});
    CHECK_FALSE(effective_elastic_second_pass(std::nullopt, SolverOptions {})
                    .has_value());
  }
}

TEST_CASE(  // NOLINT
    "elastic second pass - barrier + crossover pass 1 is a single solve")
{
  for (const auto& opts : {barrier_crossover(CrossoverMode::automatic),
                           barrier_crossover(CrossoverMode::primal),
                           forced_barrier_crossover()})
  {
    CAPTURE(enum_name(opts.algorithm));
    CAPTURE(enum_name(opts.crossover));
    CAPTURE(opts.force_barrier_crossover);
    const auto r = run_elastic(opts, LPAlgo::dual);
    CHECK(r.clone_solves == 1);
    // Pass 2 did not run: no pass-1 V recorded, no pass-2 time.
    CHECK(std::isnan(r.v_first_pass));
    CHECK(r.second_pass_seconds == doctest::Approx(0.0));
    CHECK(r.v_gap > 0.0);
  }
}

TEST_CASE(  // NOLINT
    "elastic second pass - other pass-1 algorithms keep their pass 2")
{
  for (const auto& opts : {SolverOptions {.algorithm = LPAlgo::dual},
                           SolverOptions {.algorithm = LPAlgo::primal},
                           barrier_crossover(CrossoverMode::none)})
  {
    for (const auto pass2 : {LPAlgo::dual, LPAlgo::primal}) {
      CAPTURE(enum_name(opts.algorithm));
      CAPTURE(enum_name(opts.crossover));
      CAPTURE(enum_name(pass2));
      const auto r = run_elastic(opts, pass2);
      CHECK(r.clone_solves == 2);
      CHECK(std::isfinite(r.v_first_pass));
      CHECK(r.v_gap > 0.0);
    }
  }
  SUBCASE("no configured pass 2: one solve")
  {
    const auto r =
        run_elastic(SolverOptions {.algorithm = LPAlgo::dual}, std::nullopt);
    CHECK(r.clone_solves == 1);
    CHECK(std::isnan(r.v_first_pass));
  }
}

TEST_CASE(  // NOLINT
    "elastic second pass - dropping it after barrier + crossover keeps the "
    "cut")
{
  // Reference: the dual simplex pass 1 + dual pass 2 (two solves).
  const auto ref =
      run_elastic(SolverOptions {.algorithm = LPAlgo::dual}, LPAlgo::dual);
  REQUIRE(ref.cut_coefs.size() == 3);
  for (const auto& opts :
       {barrier_crossover(CrossoverMode::primal), forced_barrier_crossover()})
  {
    for (const auto pass2 :
         {std::optional<LPAlgo> {LPAlgo::dual}, std::optional<LPAlgo> {}})
    {
      CAPTURE(opts.force_barrier_crossover);
      CAPTURE(pass2.has_value());
      const auto r = run_elastic(opts, pass2);
      CHECK(r.clone_solves == 1);
      CHECK(r.v_gap == doctest::Approx(ref.v_gap).epsilon(1e-6));
      CHECK(r.cut_lowb == doctest::Approx(ref.cut_lowb).epsilon(1e-6));
      REQUIRE(r.cut_coefs.size() == ref.cut_coefs.size());
      for (const auto& [col, coef] : ref.cut_coefs) {
        CAPTURE(col);
        const auto it = r.cut_coefs.find(col);
        REQUIRE(it != r.cut_coefs.end());
        CHECK(it->second == doctest::Approx(coef).epsilon(1e-6));
      }
    }
  }
}
