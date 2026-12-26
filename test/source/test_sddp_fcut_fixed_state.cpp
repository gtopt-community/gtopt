// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_fcut_fixed_state.cpp
 * @brief     Cuts of an elastic clone carry the states it does not relax
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A state registered with `StateVariable::elastic_relax = false` stays
 * fixed at the trial in the elastic clones.  The clone optimum depends on
 * that trial, so the cut needs the state's term (the reduced cost of the
 * fixed column); without it the cut holds only at the trial value and
 * removes feasible states.
 *
 * End-to-end case (HiGHS or any backend), 2 phases of one 1 h block:
 *   - hydro 60 MW at 1 USD/MWh fed by the user reservoir `vol1`
 *     (60 units at the start, no inflow), thermal 100 MW at 50 USD/MWh;
 *   - load 60 MW in phase 1, 0 in phase 2;
 *   - `knob`: coarse phase state in [0, 100], 5 USD per unit and phase,
 *     carried from phase 1 to phase 2;
 *   - hard rule in phase 2: vol1 + knob >= 50.
 *
 * Optimum: use all the water in phase 1 (60 MWh x 1 USD/MWh = 60 USD) and
 * meet the rule with knob = 50 in both phases (2 x 50 x 5 = 500 USD):
 * 560 USD.  Keeping one unit of water instead saves 10 USD of knob and
 * costs 50 - 1 = 49 USD of thermal, so 560 USD is optimal.  With the
 * wrong cut `vol1 >= 50` phase 1 burns 50 MWh of thermal:
 * 10 x 1 + 50 x 50 = 2510 USD, reported as converged.
 */

#include <cmath>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/decision_variable.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/user_constraint.hpp>

#include "fixture_helpers.hpp"
#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace fcut_fixed_state_test
{
namespace
{

using gtopt::test_fixtures::make_single_stage_phases;
using gtopt::test_fixtures::make_uniform_blocks;
using gtopt::test_fixtures::make_uniform_stages;

[[nodiscard]] auto make_knob_planning(double scale_objective) -> Planning
{
  auto stage_array = make_uniform_stages(2, 1);
  for (auto& st : stage_array) {
    st.chronological = OptBool {true};
  }

  PlanningOptions options;
  options.model_options.demand_fail_cost = 10'000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {scale_objective};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.method = MethodType::sddp;

  const std::vector<std::vector<double>> lmax {
      {
          60.0,
      },
      {
          0.0,
      },
  };

  Planning p {
      .options = std::move(options),
      .simulation =
          {
              .block_array = make_uniform_blocks(2, 1.0),
              .stage_array = std::move(stage_array),
              .scenario_array =
                  {
                      {
                          .uid = Uid {1},
                          .probability_factor = 1.0,
                      },
                  },
              .phase_array = make_single_stage_phases(2),
              .scene_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "scene1",
                          .active = true,
                          .first_scenario = 0,
                          .count_scenario = 1,
                      },
                  },
          },
      .system =
          {
              .name = "fcut_fixed_state",
              .bus_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "b1",
                      },
                  },
              .demand_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "d",
                          .bus = Uid {1},
                          .lmax = lmax,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "hydro",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 60.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "thermal",
                          .bus = Uid {1},
                          .gcost = 50.0,
                          .capacity = 100.0,
                      },
                  },
          },
  };

  p.system.decision_variable_array.push_back(DecisionVariable {
      .uid = Uid {101},
      .name = "vol1",
      .lower_bound = OptReal {0.0},
      .upper_bound = OptReal {1000.0},
      .scope = OptName {"block"},
      .link = OptBool {true},
      .block_state = OptBool {true},
      .initial_value = OptReal {60.0},
  });
  p.system.decision_variable_array.push_back(DecisionVariable {
      .uid = Uid {102},
      .name = "knob",
      .lower_bound = OptReal {0.0},
      .upper_bound = OptReal {100.0},
      .cost = OptReal {5.0},
      .scope = OptName {"phase"},
      .state = OptBool {true},
      .link = OptBool {true},
  });
  p.system.user_constraint_array.push_back(UserConstraint {
      .uid = Uid {201},
      .name = "bal",
      .expression = "decision_variable('vol1').value "
                    "- prev(decision_variable('vol1').value) "
                    "+ generator('hydro').generation = 0",
  });
  p.system.user_constraint_array.push_back(UserConstraint {
      .uid = Uid {202},
      .name = "tgt",
      .expression = "decision_variable('vol1').value "
                    "+ decision_variable('knob').value >= 50, "
                    "for(stage in {2})",
  });
  return p;
}

[[nodiscard]] auto knob_opts(ElasticFilterMode mode, int max_iterations)
    -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1.0e-6;
  opts.cut_sharing = CutSharingMode::none;
  opts.elastic_filter_mode = mode;
  opts.enable_api = false;
  return opts;
}

/// Source columns of `vol1` and `knob` in phase 1.
struct KnobCols
{
  ColIndex vol {unknown_index};
  ColIndex knob {unknown_index};
};

[[nodiscard]] auto knob_cols(const PlanningLP& plp) -> KnobCols
{
  KnobCols cols;
  for (const auto& [key, svar] :
       plp.simulation().state_variables(first_scene_index(), PhaseIndex {0}))
  {
    if (key.class_name == DecisionVariableLP::BlockStateClassName) {
      cols.vol = svar.col();
    } else if (key.class_name == DecisionVariableLP::StateClassName) {
      cols.knob = svar.col();
    }
  }
  return cols;
}

/// Checks every stored feasibility cut against three states (vol, knob) of
/// phase 1 and returns how many there are.  The rule is vol + knob >= 50:
/// (0, 50) and (50, 0) are feasible and must satisfy the cut, the first
/// trial (0, 0) must not.  Any cut is a positive multiple c of the rule,
/// so its violation at (0, 0) is 50 c.
[[nodiscard]] auto check_stored_fcuts(const SDDPMethod& sddp,
                                      const KnobCols& cols) -> int
{
  int n = 0;
  for (const auto& cut : sddp.stored_cuts()) {
    if (cut.type != CutType::Feasibility) {
      continue;
    }
    ++n;
    double c_vol = 0.0;
    double c_knob = 0.0;
    for (const auto& [col, coef] : cut.coefficients) {
      if (col == cols.vol) {
        c_vol = coef;
      } else if (col == cols.knob) {
        c_knob = coef;
      }
    }
    CAPTURE(cut.rhs);
    CHECK(c_vol > 0.0);
    CHECK(c_knob == doctest::Approx(c_vol));
    // 1e-4 relative: the cut's own inward / outward margins.
    const double tol = 1e-4 * cut.rhs;
    CHECK(c_knob * 50.0 >= cut.rhs - tol);  // feasible trial kept
    CHECK(c_vol * 50.0 >= cut.rhs - tol);  // feasible trial kept
    CHECK(cut.rhs > 0.0);  // (0, 0) cut off
  }
  return n;
}

/// The two-state elastic fixture: row 2 x0 + 3 x1 >= 50 on [0, 100]²,
/// trial (1, 2).  x0 may be relaxed, x1 may not.  x0 has col_scale 4 and
/// x1 col_scale 10, so a missing scale shows up in the coefficients.
struct FixedStateClone
{
  static constexpr double s0 = 4.0;
  static constexpr double s1 = 10.0;
  static constexpr double t0 = 1.0;
  static constexpr double t1 = 2.0;
  static constexpr ColIndex src0 {100};
  static constexpr ColIndex src1 {101};
  static constexpr ColIndex alpha {102};

  LinearInterface li;
  StateVariable relaxable;
  StateVariable fixed;
  std::vector<StateVarLink> links;

  explicit FixedStateClone(double scale_objective)
      : relaxable {key(),
                   src0,
                   s0,
                   LpContext {},
                   1.0,
                   /*elastic_relax=*/true}
      , fixed {key(), src1, s1, LpContext {}, 0.0, /*elastic_relax=*/false}
  {
    LinearProblem lp;
    const auto c0 = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
        .scale = s0,
    });
    const auto c1 = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
        .scale = s1,
    });
    SparseRow row;
    row[c0] = 2.0;
    row[c1] = 3.0;
    row.lowb = 50.0;
    row.uppb = LinearProblem::DblMax;
    std::ignore = lp.add_row(std::move(row));
    LpMatrixOptions mopts;
    mopts.scale_objective = scale_objective;
    mopts.equilibration_method = LpEquilibrationMethod::none;
    li.load_flat(lp.flatten(mopts));
    li.save_base_numrows();
    REQUIRE(li.initial_solve().has_value());
    li.set_col_low(c0, t0);
    li.set_col_upp(c0, t0);
    li.set_col_low(c1, t1);
    li.set_col_upp(c1, t1);

    relaxable.set_col_sol(t0 / s0);
    fixed.set_col_sol(t1 / s1);
    links = {
        StateVarLink {
            .source_col = src0,
            .dependent_col = c0,
            .target_phase_index = PhaseIndex {1},
            .trial_value = t0 / s0,
            .source_low = 0.0,
            .source_upp = 100.0,
            .var_scale = s0,
            .value_cost = 1000.0,
            .value_cost_ref = 1000.0,
            .state_var = &relaxable,
        },
        StateVarLink {
            .source_col = src1,
            .dependent_col = c1,
            .target_phase_index = PhaseIndex {1},
            .trial_value = t1 / s1,
            .source_low = 0.0,
            .source_upp = 100.0,
            .var_scale = s1,
            .value_cost = 0.0,
            .value_cost_ref = 1000.0,
            .state_var = &fixed,
        },
    };
  }

  // `links` point into this object.
  FixedStateClone(const FixedStateClone&) = delete;
  FixedStateClone(FixedStateClone&&) = delete;
  FixedStateClone& operator=(const FixedStateClone&) = delete;
  FixedStateClone& operator=(FixedStateClone&&) = delete;
  ~FixedStateClone() = default;

private:
  [[nodiscard]] static StateVariable::LPKey key()
  {
    return {
        .scene_index = first_scene_index(),
        .phase_index = PhaseIndex {0},
    };
  }
};

/// The only valid direction: the row must be c · (2 x0 + 3 x1 >= 50),
/// c > 0.  At the trial the activity is 2 + 6 = 8, the gap 42.
void check_is_rule(const SparseRow& cut)
{
  const double c0 = cut.get_coeff(FixedStateClone::src0);
  const double c1 = cut.get_coeff(FixedStateClone::src1);
  CHECK(c0 > 0.0);
  CHECK(c1 / c0 == doctest::Approx(3.0 / 2.0));
  CHECK(cut.lowb / c0 == doctest::Approx(50.0 / 2.0));
}

}  // namespace
}  // namespace fcut_fixed_state_test

TEST_CASE(  // NOLINT
    "SDDP fcut carries a state the elastic filter keeps fixed: optimum 560")
{
  using namespace fcut_fixed_state_test;

  for (const auto mode : {ElasticFilterMode::elastic_recursive,
                          ElasticFilterMode::multi_cut,
                          ElasticFilterMode::single_cut,
                          ElasticFilterMode::state_repair,
                          ElasticFilterMode::chinneck})
  {
    for (const double scale_objective : {1.0, 1000.0}) {
      CAPTURE(static_cast<int>(mode));
      CAPTURE(scale_objective);
      PlanningLP plp(make_knob_planning(scale_objective));
      SDDPMethod sddp(plp, knob_opts(mode, 12));
      const auto res = sddp.solve();
      REQUIRE(res.has_value());
      REQUIRE_FALSE(res->empty());
      CHECK(res->back().upper_bound == doctest::Approx(560.0).epsilon(1e-4));
      CHECK(res->back().lower_bound == doctest::Approx(560.0).epsilon(1e-4));

      const auto cols = knob_cols(plp);
      REQUIRE(cols.vol != ColIndex {unknown_index});
      REQUIRE(cols.knob != ColIndex {unknown_index});
      CHECK(check_stored_fcuts(sddp, cols) > 0);
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP fcut with a fixed state survives save and load")
{
  using namespace fcut_fixed_state_test;

#if GTOPT_USE_ARROW
  constexpr auto cut_ext = ".parquet";
#else
  constexpr auto cut_ext = ".csv";  // cuts are CSV without Arrow
#endif
  const auto cuts_file =
      (std::filesystem::temp_directory_path()
       / (std::string {"gtopt_test_fcut_fixed_state"} + cut_ext))
          .string();
  int n_saved = 0;
  {
    PlanningLP plp(make_knob_planning(1.0));
    auto opts = knob_opts(ElasticFilterMode::elastic_recursive, 12);
    opts.cuts_output_file = cuts_file;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    n_saved = check_stored_fcuts(sddp, knob_cols(plp));
  }
  REQUIRE(n_saved > 0);
  REQUIRE(std::filesystem::exists(cuts_file));

  PlanningLP plp(make_knob_planning(1.0));
  auto opts = knob_opts(ElasticFilterMode::elastic_recursive, 1);
  opts.cuts_input_file = cuts_file;
  opts.cut_recovery_mode = HotStartMode::replace;
  opts.recovery_mode = RecoveryMode::cuts;
  SDDPMethod sddp(plp, opts);
  const auto res = sddp.solve();
  REQUIRE(res.has_value());
  REQUIRE_FALSE(res->empty());
  // The loaded cut alone steers phase 1 to knob = 50: one iteration.
  CHECK(res->back().upper_bound == doctest::Approx(560.0).epsilon(1e-4));
  CHECK(check_stored_fcuts(sddp, knob_cols(plp)) > 0);
  std::filesystem::remove(cuts_file);
}

TEST_CASE(  // NOLINT
    "elastic cut builders give a fixed state its reduced cost")
{
  using namespace fcut_fixed_state_test;

  for (const double scale_objective : {1.0, 1000.0}) {
    CAPTURE(scale_objective);
    FixedStateClone fx(scale_objective);
    auto elastic_opt =
        elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {});
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    REQUIRE(elastic.link_infos.size() == 2);
    CHECK(elastic.link_infos[0].relaxed);
    CHECK_FALSE(elastic.link_infos[0].pinned);
    CHECK_FALSE(elastic.link_infos[1].relaxed);
    CHECK(elastic.link_infos[1].pinned);

    // Aggregated cut, both link rules.
    for (const auto rule : {FeasibilityCutLinks::all, FeasibilityCutLinks::plp})
    {
      check_is_rule(build_feasibility_cut_physical(
          fx.links, elastic.link_infos, elastic.clone, 1e-8, 0, rule));
    }
    // Per-state bounds are not valid here: none.
    CHECK(build_multi_cuts(elastic, fx.links, LpContext {}, 1e-8, 0).empty());

    const auto rec =
        build_elastic_recursive_cut(elastic, fx.links, LpContext {}, 1e-8);
    REQUIRE(rec.cuts.size() == 1);
    check_is_rule(rec.cuts.front());
    const auto repair =
        build_plp_feasibility_cuts(elastic, fx.links, LpContext {}, 1e-8);
    REQUIRE(repair.cuts.size() == 1);
    check_is_rule(repair.cuts.front());

    // Deepening lets the fixed state range over its box.
    {
      // min x0 + x1 over 2 x0 + 3 x1 >= 50 on the box is 50/3 at
      // (0, 50/3).  With x1 held at its trial 2 it would be 22 + 2 = 24,
      // which cuts off (0, 50/3).
      SparseRow cut;
      cut[FixedStateClone::src0] = 1.0;
      cut[FixedStateClone::src1] = 1.0;
      cut.lowb = 10.0;
      cut.uppb = LinearProblem::DblMax;
      CHECK(deepen_feasibility_cut(elastic, fx.links, cut, SolverOptions {})
            == DeepenStatus::deepened);
      CHECK(cut.lowb == doctest::Approx(50.0 / 3.0).epsilon(1e-6));
    }
  }
}

TEST_CASE(  // NOLINT
    "aperture cuts give a fixed state its reduced cost")
{
  using namespace fcut_fixed_state_test;

  for (const double scale_objective : {1.0, 1000.0}) {
    CAPTURE(scale_objective);
    const FixedStateClone fx(scale_objective);

    auto fcut = build_aperture_feasibility_cut(
        fx.li, fx.links, 1.0, SolverOptions {}, 1e-8);
    check_is_rule(test_support::require_value(fcut));

    // Value cut: no operating cost, so V(x) is the priced repair
    // p · max(0, (50 − 2 x0 − 3 x1) / 2) with p the slack price of x0, and
    // the cut α + p x0 + (3/2) p x1 >= 25 p.
    auto vcut = build_aperture_elastic_value_cut(fx.li,
                                                 fx.links,
                                                 FixedStateClone::alpha,
                                                 1.0,
                                                 SolverOptions {},
                                                 1e-8,
                                                 0.0,
                                                 std::nullopt,
                                                 std::nullopt);
    const auto& row = test_support::require_value(vcut);
    CHECK(row.get_coeff(FixedStateClone::alpha) == doctest::Approx(1.0));
    check_is_rule(row);
  }
}
