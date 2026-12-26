// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_flow_right_rule_target.cpp
 * @brief     A FlowRight target follows its rule cap after the LP build
 * @date      2026-12-23
 *
 * The effective target of a right under a rule is `min(target, cap)`.
 * The cap is re-evaluated after the build: by `update_lp` (volume
 * `bound_rule`) and by the aperture / sampled hydrology (`fmax_rule`).
 * The target used to keep the build-time cap, so a cap that rose left
 * the right short of its requirement and one that fell below it made a
 * uvalue-only right infeasible.
 *
 *   * `fmax_rule`: an LP moved to another hydrology is the LP built on
 *     that hydrology, row by row and column by column, for every cost
 *     combination and flow mode, cap rising and falling.
 *   * volume `bound_rule`: two-phase SDDP, cap rising and falling,
 *     `low_memory` off and compress.
 */

#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/flow_right_lp.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/system_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

// Cap rule max(12 − Q, 0) under target 6 and own fmax 10:
//   wet Q = 11 → cap 1,  dry Q = 5 → cap 7.
constexpr double kFrtWet = 11.0;
constexpr double kFrtDry = 5.0;
constexpr double kFrtTarget = 6.0;

struct FrtCosts
{
  std::string_view label;
  std::optional<double> fcost;
  std::optional<double> uvalue;
  double dry_flow;  ///< expected served flow with cap 7
};

/// Same inflow @p q in both scenes and every block.
[[nodiscard]] Planning frt_planning(const FrtCosts& costs,
                                    std::string_view flow_mode,
                                    bool with_fmin_rule,
                                    double q)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.system.flow_array[0].discharge = q;

  const auto inflow_rule = [](double constant, double slope)
  {
    return RightBoundRule {
        .segments = {{.volume = 0.0, .slope = slope, .constant = constant}},
        .axis = BoundRuleAxis::inflow,
        .flows = {SingleId {Uid {1}}},
    };
  };
  FlowRight fr {
      .uid = Uid {1},
      .name = "ruled_right",
      .junction_a = SingleId {Uid {1}},
      .fmax = 10.0,
      .target = kFrtTarget,
  };
  fr.flow_mode = Name {flow_mode};
  if (costs.fcost.has_value()) {
    fr.fcost = *costs.fcost;
  }
  if (costs.uvalue.has_value()) {
    fr.uvalue = *costs.uvalue;
  }
  fr.fmax_rule = inflow_rule(12.0, -1.0);
  if (with_fmin_rule) {
    fr.fmin_rule = inflow_rule(0.0, 0.2);
  }
  planning.system.flow_right_array.push_back(std::move(fr));
  return planning;
}

/// The aperture write: pin Flow 1 to @p q and re-apply the inflow rules.
/// @return true when a row was rewritten (dual-shared apertures gate).
[[nodiscard]] bool frt_apply_hydrology(SystemLP& sys, double q)
{
  auto& li = sys.linear_interface();
  const auto& base = sys.scene().scenarios().front();
  const auto& flow = sys.element<FlowLP>(FlowLPSId {Uid {1}});
  for (const auto& stage : sys.phase().stages()) {
    REQUIRE(flow.update_aperture(
        li,
        base,
        [q](StageUid /*st*/, BlockUid /*bl*/) -> std::optional<double>
        { return q; },
        stage));
  }
  return apply_inflow_bound_rules(sys.collections(), li, base, sys.phase());
}

void frt_check_same(std::string_view what,
                    std::span<const double> got_view,
                    std::span<const double> want_view)
{
  // Copies: the spans may alias backend scratch.
  const std::vector<double> got(got_view.begin(), got_view.end());
  const std::vector<double> want(want_view.begin(), want_view.end());
  REQUIRE(got.size() == want.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    INFO(what, " ", i, ": got ", got[i], ", want ", want[i]);
    // `==` first: Approx fails on equal infinities.
    CHECK((got[i] == want[i] || got[i] == doctest::Approx(want[i])));
  }
}

/// Served flow of the first block (per_block) or of the stage (qeh).
[[nodiscard]] double frt_served(SystemLP& sys)
{
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto sol = sys.linear_interface().get_col_sol();
  if (fr.has_qeh(scenario, stage)) {
    return sol[fr.qeh_col_at(scenario, stage)];
  }
  return sol[fr.flow_cols_at(scenario, stage).at(stage.blocks().front().uid())];
}

/// Two one-block phases of 200 h.  Lake at @p eini hm3; stage 1 receives
/// @p inflow m3/s and must release @p outflow m3/s; stage 2 has the right
/// (target 30, fmax 30 m3/s; closed in stage 1) under the rule `cap = V`.
[[nodiscard]] Planning frt_two_phase(double eini,
                                     double inflow,
                                     double outflow,
                                     std::string_view costs)
{
  return daw::json::from_json<Planning>(std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "scale_objective": 1,
                       "demand_fail_cost": 1000}}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 200}},
                    {{"uid": 2, "duration": 200}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}},
                    {{"uid": 2, "first_block": 1, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}],
    "phase_array": [{{"uid": 1, "first_stage": 0, "count_stage": 1}},
                    {{"uid": 2, "first_stage": 1, "count_stage": 1}}],
    "scene_array": [{{"uid": 1, "first_scenario": 0, "count_scenario": 1}}]
  }},
  "system": {{
    "name": "frt",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [{{"uid": 1, "name": "th", "bus": "b1",
                          "gcost": 50, "capacity": 300}}],
    "demand_array": [{{"uid": 1, "name": "d", "bus": "b1", "lmax": 100}}],
    "junction_array": [{{"uid": 1, "name": "j1"}}],
    "flow_array": [{{"uid": 1, "name": "in", "direction": 1,
                     "junction": "j1", "discharge": [[[{1}], [0.0]]]}}],
    "reservoir_array": [{{"uid": 1, "name": "r1", "junction": "j1",
                          "emin": 0, "emax": 200, "eini": {0},
                          "fmin": -1000, "fmax": 1000,
                          "spillway_cost": 0.01,
                          "spillway_capacity": 500}}],
    "flow_right_array": [
      {{"uid": 1, "name": "irr", "junction_a": "j1",
        "target": [[0.0], [30.0]], "fmax": [[0.0], [30.0]], {3},
        "bound_rule": {{"reservoir": "r1",
                        "segments": [{{"volume": 0, "slope": 1.0,
                                       "constant": 0}}]}}}},
      {{"uid": 2, "name": "out", "junction_a": "j1",
        "fmin": [[{2}], [0.0]], "fmax": [[{2}], [0.0]]}}
    ]
  }}
}})",
      eini,
      inflow,
      outflow,
      costs));
}

struct FrtOutcome
{
  double flow {0.0};
  double fail {0.0};
  double excess {0.0};
};

/// Stage-2 delivery of the right after an SDDP solve.
[[nodiscard]] FrtOutcome frt_solve_two_phase(Planning planning,
                                             LowMemoryMode mode)
{
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 4;
  opts.enable_api = false;
  opts.low_memory_mode = mode;
  opts.apertures = std::vector<Uid> {};
  SDDPMethod sddp(planning_lp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());

  auto& sys = planning_lp.system(first_scene_index(), PhaseIndex {1});
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& block = stage.blocks().front();
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto sol = sys.linear_interface().get_col_sol();
  return {
      .flow = sol[fr.flow_cols_at(scenario, stage).at(block.uid())],
      .fail = fr.fail_sol_at(scenario, stage, block, sol),
      .excess = fr.excess_sol_at(scenario, stage, block, sol),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "FlowRight rule target - an LP moved to another hydrology is the LP "
    "built on it")
{
  // Served flow with cap 7 (dry): the target 6 without a reward above it,
  // the cap 7 with one.  With cap 1 (wet) everything collapses to 1.
  // 1000 $/(m3/s h) is far above the water's worth (45 $).
  const std::vector<FrtCosts> cost_cases {
      {
          .label = "fcost",
          .fcost = 1000.0,
          .uvalue = std::nullopt,
          .dry_flow = 6.0,
      },
      {
          .label = "uvalue",
          .fcost = std::nullopt,
          .uvalue = 1000.0,
          .dry_flow = 7.0,
      },
      {
          .label = "fcost + uvalue",
          .fcost = 2000.0,
          .uvalue = 1000.0,
          .dry_flow = 7.0,
      },
      {
          .label = "no cost (hard target)",
          .fcost = std::nullopt,
          .uvalue = std::nullopt,
          .dry_flow = 6.0,
      },
  };
  for (const auto& costs : cost_cases) {
    for (const std::string_view flow_mode :
         {"per_block", "stage_average", "stage_uniform"})
    {
      for (const bool with_fmin_rule : {false, true}) {
        for (const bool rising : {true, false}) {
          CAPTURE(costs.label);
          CAPTURE(flow_mode);
          CAPTURE(with_fmin_rule);
          CAPTURE(rising);
          const double q_build = rising ? kFrtWet : kFrtDry;
          const double q_new = rising ? kFrtDry : kFrtWet;

          PlanningLP moved_plp(
              frt_planning(costs, flow_mode, with_fmin_rule, q_build));
          auto& moved = moved_plp.system(first_scene_index(), PhaseIndex {0});
          moved.ensure_lp_built();
          const bool rows = frt_apply_hydrology(moved, q_new);
          // The kink row exists exactly when a cost is set.
          CHECK(rows == (costs.fcost || costs.uvalue));

          PlanningLP direct_plp(
              frt_planning(costs, flow_mode, with_fmin_rule, q_new));
          auto& direct = direct_plp.system(first_scene_index(), PhaseIndex {0});
          direct.ensure_lp_built();

          auto& got = moved.linear_interface();
          auto& want = direct.linear_interface();
          frt_check_same(
              "col low", got.get_col_low_raw(), want.get_col_low_raw());
          frt_check_same(
              "col upp", got.get_col_upp_raw(), want.get_col_upp_raw());
          frt_check_same(
              "row low", got.get_row_low_raw(), want.get_row_low_raw());
          frt_check_same(
              "row upp", got.get_row_upp_raw(), want.get_row_upp_raw());
          CHECK(got.get_obj_constant()
                == doctest::Approx(want.get_obj_constant()));

          REQUIRE(got.resolve().has_value());
          REQUIRE(want.resolve().has_value());
          REQUIRE(got.is_optimal());
          REQUIRE(want.is_optimal());
          CHECK(got.get_obj_value() == doctest::Approx(want.get_obj_value()));
          // Without a cost the target only fixes the flow when no floor is
          // given (`resolve_bounds`).  The fmin rule is that floor:
          // 0.2 x 5 = 1 m3/s, and nothing pays for more than it.
          const bool floor_only =
              with_fmin_rule && !costs.fcost && !costs.uvalue;
          const double dry_flow = floor_only ? 1.0 : costs.dry_flow;
          CHECK(frt_served(moved) == doctest::Approx(rising ? dry_flow : 1.0));
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "FlowRight rule target - successive hydrologies leave no residue")
{
  // per_scene apertures reuse one clone: dry, wet, dry on the same LP.
  const FrtCosts costs {
      .label = "fcost",
      .fcost = 1000.0,
      .uvalue = std::nullopt,
      .dry_flow = 6.0,
  };
  PlanningLP plp(
      frt_planning(costs, "per_block", /*with_fmin_rule=*/false, kFrtWet));
  auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  for (const auto& [q, expected] : {std::pair {kFrtDry, 6.0},
                                    std::pair {kFrtWet, 1.0},
                                    std::pair {20.0, 0.0},  // cap 0
                                    std::pair {kFrtDry, 6.0}})
  {
    CAPTURE(q);
    CHECK(frt_apply_hydrology(sys, q));
    REQUIRE(li.resolve().has_value());
    REQUIRE(li.is_optimal());
    CHECK(frt_served(sys) == doctest::Approx(expected));
  }
}

TEST_CASE(  // NOLINT
    "FlowRight rule target - a volume cap that rises releases the target")
{
  // Build cap = 5 (case volume).  Stage 1 stores 60 m3/s x 200 h x
  // 0.0036 = 43.2 hm3, so stage 2 starts at 48.2 hm3: cap 48.2 > 30 and
  // the whole target is owed and served (30 m3/s = 21.6 hm3 of 48.2).
  // The stale target served 5 m3/s and reported no shortfall.
  for (const auto mode : {LowMemoryMode::off, LowMemoryMode::compress}) {
    CAPTURE(static_cast<int>(mode));
    for (const std::string_view costs : {R"("fcost": 1000)",
                                         R"("uvalue": 5)",
                                         R"("fcost": 1000, "uvalue": 1)"})
    {
      CAPTURE(costs);
      const auto res =
          frt_solve_two_phase(frt_two_phase(5.0, 60.0, 0.0, costs), mode);
      CHECK(res.flow == doctest::Approx(30.0));
      CHECK(res.fail == doctest::Approx(0.0));
      CHECK(res.excess == doctest::Approx(0.0));
    }
  }
}

TEST_CASE(  // NOLINT
    "FlowRight rule target - a volume cap that falls stays feasible")
{
  // Build cap = 60.  Stage 1 must release 70 m3/s = 50.4 hm3, so stage 2
  // starts at 9.6 hm3: cap 9.6 < 30.  The effective target is 9.6 m3/s
  // (6.912 hm3, available).  The stale target 30 above the new cap made
  // the uvalue-only right infeasible.
  for (const auto mode : {LowMemoryMode::off, LowMemoryMode::compress}) {
    CAPTURE(static_cast<int>(mode));
    for (const std::string_view costs : {R"("fcost": 1000)",
                                         R"("uvalue": 5)",
                                         R"("fcost": 1000, "uvalue": 1)"})
    {
      CAPTURE(costs);
      const auto res =
          frt_solve_two_phase(frt_two_phase(60.0, 0.0, 70.0, costs), mode);
      CHECK(res.flow == doctest::Approx(9.6));
      CHECK(res.fail == doctest::Approx(0.0));
      CHECK(res.excess == doctest::Approx(0.0));
    }
  }
}
