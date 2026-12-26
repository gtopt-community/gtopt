// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_inflow_bound_rule.cpp
 * @brief     Inflow-driven (hydrology-dependent) fmin rules
 * @date      2026-12-06
 *
 * `Waterway.fmin_rule` / `FlowRight.fmin_rule` (and the cap twin
 * `FlowRight.fmax_rule`) with `axis = "inflow"`:
 * the floor follows the SAME-STAGE inflow of named Flows,
 * `fmin = clamp(a + k·Q, floor, cap)`, evaluated as data per scenario,
 * per SDDP aperture and per sampled forward realization.
 *
 *   * JSON round-trip (legacy rules unchanged).
 *   * Monolithic build: the floor follows each scenario's inflow.
 *   * Aperture update: after `FlowLP::update_aperture` +
 *     `apply_inflow_bound_rules` the floor follows the aperture inflow,
 *     and successive apertures overwrite each other (per_scene reuse).
 *   * Refusal: a Flow with `inflow_model`, a priced Flow (`fcost`), an
 *     unknown Flow, a non-inflow axis.
 *   * A dry aperture that a full-value floor makes infeasible is
 *     feasible under the rule.
 *   * SDDP: the run equals the explicit per-scenario optimum (exact
 *     oracle), and with apertures LB ≤ UB, per_scene = per_aperture.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/inflow_bound_rule.hpp>
#include <gtopt/json/json_flow_right.hpp>
#include <gtopt/json/json_waterway.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int kIrNumStages = 3;
constexpr int kIrBlocksPerStage = 4;
constexpr double kIrWet = 11.0;
constexpr double kIrDry = 5.0;

/// Per-scenario constant inflows of the 2-scene fixture's Flow 1.
void ir_set_inflows(Planning& planning, double q0, double q1)
{
  std::vector<std::vector<std::vector<double>>> sched;
  sched.reserve(2);
  for (const double q : {q0, q1}) {
    std::vector<std::vector<double>> per_stage;
    per_stage.reserve(static_cast<std::size_t>(kIrNumStages));
    for (int st = 0; st < kIrNumStages; ++st) {
      per_stage.emplace_back(static_cast<std::size_t>(kIrBlocksPerStage), q);
    }
    sched.push_back(std::move(per_stage));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
}

/// `fmin = clamp(a + k·Q, lo, hi)` driven by Flow 1.
[[nodiscard]] RightBoundRule ir_ramp(
    double a,
    double k,
    double lo,
    double hi,
    InflowAggregate agg = InflowAggregate::block)
{
  return RightBoundRule {
      .segments =
          {
              {
                  .volume = 0.0,
                  .slope = k,
                  .constant = a,
              },
          },
      .cap = hi,
      .floor = lo,
      .axis = BoundRuleAxis::inflow,
      .flows = {SingleId {Uid {1}}},
      .aggregate = agg,
  };
}

[[nodiscard]] double ir_clamp(
    double a, double k, double lo, double hi, double q)
{
  return std::clamp(a + (k * q), lo, hi);
}

/// Consumptive FlowRight at the upstream junction (withdrawn water is
/// lost to generation, so its floor is binding and costly).
void ir_add_right(Planning& planning,
                  std::optional<RightBoundRule> rule,
                  std::optional<double> static_fmin = std::nullopt)
{
  FlowRight fr {
      .uid = Uid {1},
      .name = "env_right",
      .junction_a = SingleId {Uid {1}},
      .fmax = 100.0,
  };
  if (static_fmin.has_value()) {
    fr.fmin = *static_fmin;
  }
  fr.fmin_rule = std::move(rule);
  planning.system.flow_right_array.push_back(std::move(fr));
}

[[nodiscard]] double ww_low(SystemLP& sys,
                            std::size_t stage_pos,
                            std::size_t block_pos)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages()[stage_pos];
  const auto& ww = sys.element<WaterwayLP>(WaterwayLPSId {Uid {1}});
  const auto col =
      ww.lookup_flow_col(scenario, stage, stage.blocks()[block_pos].uid());
  REQUIRE(col.has_value());
  return sys.linear_interface().get_col_low()[col.value_or(ColIndex {0})];
}

[[nodiscard]] double fr_low(SystemLP& sys, std::size_t block_pos)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto& cols = fr.flow_cols_at(scenario, stage);
  return sys.linear_interface()
      .get_col_low()[cols.at(stage.blocks()[block_pos].uid())];
}

/// Pin Flow 1 of @p sys to @p q in every block (the aperture write) and
/// re-evaluate the inflow rules, exactly as the aperture pass does.
void ir_apply_aperture(SystemLP& sys, double q)
{
  sys.ensure_lp_built();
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
  std::ignore =
      apply_inflow_bound_rules(sys.collections(), li, base, sys.phase());
}

[[nodiscard]] SDDPOptions ir_sddp_opts(int max_iterations,
                                       bool synthetic_apertures)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = CutSharingMode::none;
  opts.apertures = synthetic_apertures ? std::vector<Uid> {Uid {1}, Uid {2}}
                                       : std::vector<Uid> {};
  opts.enable_api = false;
  return opts;
}

/// Single-scenario, single-phase (3-stage) extensive form of one scene
/// with a STATIC right floor: the deterministic oracle.
[[nodiscard]] double ir_extensive(double q, double static_fmin)
{
  auto planning = make_2scene_3phase_hydro_planning(1.0, 1.0);
  ir_set_inflows(planning, q, q);
  planning.simulation.scenario_array.resize(1);
  planning.simulation.scenario_array[0].probability_factor = 1.0;
  planning.simulation.scene_array.resize(1);
  planning.simulation.phase_array = {
      Phase {
          .uid = Uid {1},
          .first_stage = 0,
          .count_stage = kIrNumStages,
      },
  };
  ir_add_right(planning, std::nullopt, static_fmin);
  PlanningLP plp(std::move(planning));
  auto status = plp.resolve();
  REQUIRE(status.has_value());
  REQUIRE(*status == 1);
  return plp.system(first_scene_index(), PhaseIndex {0})
      .linear_interface()
      .get_obj_value();
}

}  // namespace

TEST_CASE("Inflow fmin_rule - JSON round-trip")  // NOLINT
{
  constexpr std::string_view json = R"({
    "uid": 7, "name": "eco", "junction_a": 1, "junction_b": 2,
    "fmin_rule": {
      "axis": "inflow", "flows": ["inflow_a", 3], "aggregate": "stage_mean",
      "segments": [{"volume": 0, "slope": 0.4, "constant": 2.0}],
      "floor": 1.0, "cap": 12.0
    }
  })";
  const auto ww = daw::json::from_json<Waterway>(json);
  REQUIRE(ww.fmin_rule.has_value());
  const auto& r = ww.fmin_rule.value_or(RightBoundRule {});
  CHECK(r.axis == BoundRuleAxis::inflow);
  CHECK(r.aggregate == InflowAggregate::stage_mean);
  REQUIRE(r.flows.size() == 2);
  CHECK(std::get<Name>(r.flows[0]) == "inflow_a");
  CHECK(std::get<Uid>(r.flows[1]) == Uid {3});
  CHECK(r.cap.value_or(0.0) == doctest::Approx(12.0));

  const auto again = daw::json::from_json<Waterway>(daw::json::to_json(ww));
  REQUIRE(again.fmin_rule.has_value());
  const auto& r2 = again.fmin_rule.value_or(RightBoundRule {});
  CHECK(r2.flows.size() == 2);
  CHECK(r2.aggregate == InflowAggregate::stage_mean);
  REQUIRE(r2.segments.size() == 1);
  CHECK(r2.segments[0].slope == doctest::Approx(0.4));

  SUBCASE("absent rule stays absent; legacy rule emits no inflow keys")
  {
    const auto plain = daw::json::from_json<Waterway>(
        R"({"uid": 1, "name": "w", "junction_a": 1})");
    CHECK_FALSE(plain.fmin_rule.has_value());
    CHECK(daw::json::to_json(plain).find("fmin_rule") == std::string::npos);

    const RightBoundRule legacy {
        .reservoir = SingleId {Uid {1}},
        .segments = {{.volume = 0.0, .slope = 1.0, .constant = 0.0}},
    };
    const auto out = daw::json::to_json(legacy);
    CHECK(out.find("flows") == std::string::npos);
    CHECK(out.find("aggregate") == std::string::npos);
  }

  SUBCASE("FlowRight.fmin_rule")
  {
    const auto fr = daw::json::from_json<FlowRight>(R"({
      "uid": 1, "name": "r", "junction_a": 1, "fmax": 50,
      "fmin_rule": {"axis": "inflow", "flows": [1],
                    "segments": [{"volume": 0, "slope": 0.5,
                                  "constant": 0}]}})");
    REQUIRE(fr.fmin_rule.has_value());
    CHECK(fr.fmin_rule.value_or(RightBoundRule {}).aggregate
          == InflowAggregate::block);
    const auto back = daw::json::from_json<FlowRight>(daw::json::to_json(fr));
    CHECK(back.fmin_rule.has_value());
  }
}

TEST_CASE("Inflow fmin_rule - floor follows each scenario's inflow")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  ir_set_inflows(planning, kIrWet, kIrDry);
  planning.system.waterway_array[0].fmin_rule = ir_ramp(1.0, 0.5, 2.0, 5.0);
  ir_add_right(planning, ir_ramp(0.0, 0.25, 0.0, 100.0));
  PlanningLP plp(std::move(planning));

  for (const Index phase : {0, 1, 2}) {
    auto& wet = plp.system(first_scene_index(), PhaseIndex {phase});
    auto& dry = plp.system(SceneIndex {1}, PhaseIndex {phase});
    for (std::size_t b = 0; b < static_cast<std::size_t>(kIrBlocksPerStage);
         ++b)
    {
      CAPTURE(phase);
      CAPTURE(b);
      // wet: 1 + 0.5·11 = 6.5 → cap 5;  dry: 1 + 0.5·5 = 3.5.
      CHECK(ww_low(wet, 0, b) == doctest::Approx(5.0));
      CHECK(ww_low(dry, 0, b) == doctest::Approx(3.5));
      CHECK(fr_low(wet, b) == doctest::Approx(0.25 * kIrWet));
      CHECK(fr_low(dry, b) == doctest::Approx(0.25 * kIrDry));
    }
  }

  SUBCASE("monolithic solve is feasible")
  {
    auto status = plp.resolve();
    REQUIRE(status.has_value());
    CHECK(*status == 2);  // number of solved scenes
  }
}

TEST_CASE("Inflow fmin_rule - stage_mean aggregate")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  // Block-varying inflow 2, 4, 6, 8 (mean 5) in every stage / scenario.
  std::vector<std::vector<std::vector<double>>> sched(
      2,
      std::vector<std::vector<double>>(
          kIrNumStages, std::vector<double> {2.0, 4.0, 6.0, 8.0}));
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  planning.system.waterway_array[0].fmin_rule =
      ir_ramp(0.0, 1.0, 0.0, 100.0, InflowAggregate::stage_mean);
  PlanningLP plp(std::move(planning));
  auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
  for (std::size_t b = 0; b < static_cast<std::size_t>(kIrBlocksPerStage); ++b)
  {
    CHECK(ww_low(sys, 0, b) == doctest::Approx(5.0));
  }
}

TEST_CASE(  // NOLINT
    "Inflow fmin_rule - aperture inflow rewrites the floor, apertures "
    "overwrite each other")
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  ir_set_inflows(planning, kIrWet, kIrDry);
  planning.system.waterway_array[0].fmin_rule = ir_ramp(1.0, 0.5, 2.0, 5.0);
  ir_add_right(planning, ir_ramp(0.0, 0.25, 0.0, 100.0));
  PlanningLP plp(std::move(planning));
  auto& sys = plp.system(first_scene_index(), PhaseIndex {1});

  CHECK(ww_low(sys, 0, 0) == doctest::Approx(5.0));  // base: wet

  // Dry aperture on the wet scene's LP (per_scene: same LP reused).
  ir_apply_aperture(sys, kIrDry);
  for (std::size_t b = 0; b < static_cast<std::size_t>(kIrBlocksPerStage); ++b)
  {
    CHECK(ww_low(sys, 0, b) == doctest::Approx(ir_clamp(1, 0.5, 2, 5, kIrDry)));
    CHECK(fr_low(sys, b) == doctest::Approx(0.25 * kIrDry));
  }
  // Very dry: the floor clamps at 2.
  ir_apply_aperture(sys, 1.0);
  CHECK(ww_low(sys, 0, 2) == doctest::Approx(2.0));
  CHECK(fr_low(sys, 2) == doctest::Approx(0.25));
  // Back to the base hydrology: no residue of the previous aperture.
  ir_apply_aperture(sys, kIrWet);
  CHECK(ww_low(sys, 0, 3) == doctest::Approx(5.0));
  CHECK(fr_low(sys, 3) == doctest::Approx(0.25 * kIrWet));

  SUBCASE("no rule: the hook is a no-op")
  {
    auto plain = make_2scene_3phase_hydro_planning(0.5, 0.5);
    ir_set_inflows(plain, kIrWet, kIrDry);
    PlanningLP plp2(std::move(plain));
    auto& s2 = plp2.system(first_scene_index(), PhaseIndex {1});
    CHECK_FALSE(has_inflow_bound_rules(s2.collections()));
    ir_apply_aperture(s2, kIrDry);
    CHECK(ww_low(s2, 0, 0) == doctest::Approx(0.0));
  }
}

TEST_CASE(  // NOLINT
    "Inflow fmin_rule - a dry aperture infeasible with the full floor is "
    "feasible with the rule")
{
  const auto solve_dry_aperture = [](bool with_rule) -> bool
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    ir_set_inflows(planning, kIrWet, kIrDry);
    planning.system.reservoir_array[0].eini = 0.0;
    if (with_rule) {
      planning.system.waterway_array[0].fmin_rule =
          ir_ramp(0.0, 0.9, 0.0, 100.0);
    } else {
      planning.system.waterway_array[0].fmin = 8.0;  // fine when wet
    }
    PlanningLP plp(std::move(planning));
    auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
    ir_apply_aperture(sys, kIrDry);  // 4 blocks · 5 < 4 · 8
    auto& li = sys.linear_interface();
    const auto res = li.resolve(SolverOptions {});
    return res.has_value() && li.is_optimal();
  };
  CHECK_FALSE(solve_dry_aperture(false));
  CHECK(solve_dry_aperture(true));
}

TEST_CASE("Inflow fmin_rule - refusals")  // NOLINT
{
  const auto build = [](auto&& mutate)
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    ir_set_inflows(planning, kIrWet, kIrDry);
    mutate(planning);
    PlanningLP plp(std::move(planning));
    plp.system(first_scene_index(), PhaseIndex {0}).ensure_lp_built();
  };

  SUBCASE("Flow with inflow_model (AR, state-dependent)")
  {
    CHECK_THROWS(build(
        [](Planning& p)
        {
          p.system.waterway_array[0].fmin_rule = ir_ramp(0, 0.5, 0, 10);
          p.system.flow_array[0].inflow_model = InflowModel {
              .type = Name {"ar1"},
              .phi = 0.5,
          };
        }));
  }
  SUBCASE("priced Flow (fcost: decision band, #1161)")
  {
    CHECK_THROWS_WITH(build(
                          [](Planning& p)
                          {
                            p.system.waterway_array[0].fmin_rule =
                                ir_ramp(0, 0.5, 0, 10);
                            p.system.flow_array[0].fcost = 100.0;
                          }),
                      doctest::Contains("which has an fcost"));
  }
  SUBCASE("unknown Flow")
  {
    CHECK_THROWS(build(
        [](Planning& p)
        {
          auto rule = ir_ramp(0, 0.5, 0, 10);
          rule.flows = {SingleId {Name {"nope"}}};
          p.system.waterway_array[0].fmin_rule = rule;
        }));
  }
  SUBCASE("non-inflow axis / empty flows")
  {
    CHECK_THROWS(build(
        [](Planning& p)
        {
          auto rule = ir_ramp(0, 0.5, 0, 10);
          rule.axis = BoundRuleAxis::stage_month;
          p.system.waterway_array[0].fmin_rule = rule;
        }));
    CHECK_THROWS(build(
        [](Planning& p)
        {
          auto rule = ir_ramp(0, 0.5, 0, 10);
          rule.flows.clear();
          ir_add_right(p, rule);
        }));
  }
}

TEST_CASE(  // NOLINT
    "Inflow fmin_rule - SDDP equals the explicit per-scenario optimum")
{
  constexpr double k = 0.4;
  auto planning = make_2scene_3phase_hydro_planning(0.6, 0.4);
  ir_set_inflows(planning, kIrWet, kIrDry);
  ir_add_right(planning, ir_ramp(0.0, k, 0.0, 100.0));
  PlanningLP plp(std::move(planning));

  SDDPMethod sddp(plp, ir_sddp_opts(25, /*synthetic_apertures=*/false));
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();

  // The rule binds (withdrawn water is lost), so wet and dry carry
  // different floors: 0.4·11 and 0.4·5.
  const double extensive = (0.6 * ir_extensive(kIrWet, k * kIrWet))
      + (0.4 * ir_extensive(kIrDry, k * kIrDry));
  CHECK(last.lower_bound == doctest::Approx(extensive).epsilon(1.0e-5));
  CHECK(last.upper_bound == doctest::Approx(extensive).epsilon(1.0e-5));
}

TEST_CASE(  // NOLINT
    "Inflow fmin_rule - SDDP with apertures: LB <= UB, chunk modes agree")
{
  const auto run =
      [](ApertureChunkMode mode,
         ForwardSamplingMode sampling = ForwardSamplingMode::persistent)
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    ir_set_inflows(planning, kIrWet, kIrDry);
    planning.system.reservoir_array[0].eini = 0.0;
    // A dry aperture on the wet path would be infeasible with a 0.9·11
    // floor; the rule gives each aperture its own floor.
    planning.system.waterway_array[0].fmin_rule = ir_ramp(0.0, 0.9, 0.0, 100.0);
    ir_add_right(planning, ir_ramp(0.0, 0.05, 0.0, 100.0));
    PlanningLP plp(std::move(planning));
    auto opts = ir_sddp_opts(15, /*synthetic_apertures=*/true);
    opts.aperture_chunk_mode = mode;
    opts.forward_sampling = sampling;
    if (sampling == ForwardSamplingMode::resampled) {
      opts.cut_sharing = CutSharingMode::multicut;
    }
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return std::pair {results->back().lower_bound, results->back().upper_bound};
  };

  const auto [lb_s, ub_s] = run(ApertureChunkMode::per_scene);
  const auto [lb_a, ub_a] = run(ApertureChunkMode::per_aperture);
  CHECK(lb_s <= ub_s + (1.0e-6 * std::max(1.0, std::abs(ub_s))));
  CHECK(lb_s == doctest::Approx(lb_a).epsilon(1.0e-7));
  CHECK(ub_s == doctest::Approx(ub_a).epsilon(1.0e-7));

  const auto [lb_r, ub_r] =
      run(ApertureChunkMode::per_scene, ForwardSamplingMode::resampled);
  CHECK(std::isfinite(lb_r));
  CHECK(std::isfinite(ub_r));  // resampled UB is a sample estimate
}

// ── FlowRight.fmax_rule: the cap twin of fmin_rule ──────────────────────
//
// `fmax_b = min(fmax, clamp(a + k·Q_b, floor, cap))`, evaluated as data
// exactly like the floor.  Use case: the Maule irrigation deficit
// max(QRiego − QHoyaInter, 0) of each hydrology caps the irrigation
// label (PLP GetQsMaule, genpdmaule.f:597-634).

namespace
{

/// Right with an inflow cap `fmax_rule` and own `fmax` @p own_fmax.
void ir_add_capped_right(Planning& planning,
                         RightBoundRule rule,
                         double own_fmax = 100.0)
{
  FlowRight fr {
      .uid = Uid {1},
      .name = "capped_right",
      .junction_a = SingleId {Uid {1}},
      .fmax = own_fmax,
  };
  fr.fmax_rule = std::move(rule);
  planning.system.flow_right_array.push_back(std::move(fr));
}

[[nodiscard]] double fr_upp(SystemLP& sys, std::size_t block_pos)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto& cols = fr.flow_cols_at(scenario, stage);
  return sys.linear_interface()
      .get_col_upp()[cols.at(stage.blocks()[block_pos].uid())];
}

/// Deficit rule `max(q_req − Q, 0)`: slope −1, constant q_req, floor 0.
[[nodiscard]] RightBoundRule ir_deficit(double q_req)
{
  return ir_ramp(q_req, -1.0, 0.0, 1.0e6);
}

}  // namespace

TEST_CASE("Inflow fmax_rule - JSON round-trip")  // NOLINT
{
  const auto fr = daw::json::from_json<FlowRight>(R"({
    "uid": 1, "name": "r", "fmax": 50,
    "fmax_rule": {"axis": "inflow", "flows": [1],
                  "segments": [{"volume": 0, "slope": -1,
                                "constant": 12}]}})");
  REQUIRE(fr.fmax_rule.has_value());
  CHECK_FALSE(fr.fmin_rule.has_value());
  const auto back = daw::json::from_json<FlowRight>(daw::json::to_json(fr));
  REQUIRE(back.fmax_rule.has_value());
  CHECK(back.fmax_rule.value_or(RightBoundRule {}).segments.size() == 1);
}

TEST_CASE("combine_rule_cap never exceeds the own fmax")  // NOLINT
{
  CHECK(combine_rule_cap(7.0, 5.0) == doctest::Approx(5.0));
  CHECK(combine_rule_cap(3.0, 5.0) == doctest::Approx(3.0));
  CHECK(combine_rule_cap(3.0, std::nullopt) == doctest::Approx(3.0));
}

TEST_CASE(  // NOLINT
    "Inflow fmax_rule - the cap follows each scenario's deficit")
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  ir_set_inflows(planning, kIrWet, kIrDry);
  // max(12 − Q, 0): wet 12 − 11 = 1, dry 12 − 5 = 7.
  ir_add_capped_right(planning, ir_deficit(12.0));
  PlanningLP plp(std::move(planning));

  for (const Index phase : {0, 1, 2}) {
    auto& wet = plp.system(first_scene_index(), PhaseIndex {phase});
    auto& dry = plp.system(SceneIndex {1}, PhaseIndex {phase});
    for (std::size_t b = 0; b < static_cast<std::size_t>(kIrBlocksPerStage);
         ++b)
    {
      CAPTURE(phase);
      CAPTURE(b);
      CHECK(fr_upp(wet, b) == doctest::Approx(1.0));
      CHECK(fr_upp(dry, b) == doctest::Approx(7.0));
      CHECK(fr_low(wet, b) == doctest::Approx(0.0));
    }
  }

  SUBCASE("monolithic solve is feasible")
  {
    auto status = plp.resolve();
    REQUIRE(status.has_value());
    CHECK(*status == 2);
  }
}

TEST_CASE("Inflow fmax_rule - the own fmax stays a bound")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  ir_set_inflows(planning, kIrWet, kIrDry);
  // Dry deficit 7 above the own fmax 4: the cap is 4; wet 1 stays 1.
  ir_add_capped_right(planning, ir_deficit(12.0), 4.0);
  PlanningLP plp(std::move(planning));
  auto& wet = plp.system(first_scene_index(), PhaseIndex {0});
  auto& dry = plp.system(SceneIndex {1}, PhaseIndex {0});
  CHECK(fr_upp(wet, 0) == doctest::Approx(1.0));
  CHECK(fr_upp(dry, 0) == doctest::Approx(4.0));
}

TEST_CASE(  // NOLINT
    "Inflow fmax_rule - aperture inflow rewrites the cap, the deficit "
    "floors at zero")
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  ir_set_inflows(planning, kIrWet, kIrDry);
  ir_add_capped_right(planning, ir_deficit(12.0));
  PlanningLP plp(std::move(planning));
  auto& sys = plp.system(first_scene_index(), PhaseIndex {1});

  CHECK(fr_upp(sys, 0) == doctest::Approx(1.0));  // base: wet
  ir_apply_aperture(sys, kIrDry);
  for (std::size_t b = 0; b < static_cast<std::size_t>(kIrBlocksPerStage); ++b)
  {
    CHECK(fr_upp(sys, b) == doctest::Approx(7.0));
  }
  // Very wet: no deficit, the cap is 0 (not negative).
  ir_apply_aperture(sys, 20.0);
  CHECK(fr_upp(sys, 2) == doctest::Approx(0.0));
  // Back to the base hydrology: no residue of the previous aperture.
  ir_apply_aperture(sys, kIrWet);
  CHECK(fr_upp(sys, 3) == doctest::Approx(1.0));
  CHECK(has_inflow_bound_rules(sys.collections()));
}

TEST_CASE(  // NOLINT
    "Inflow fmax_rule - with fmin_rule on the same right both follow the "
    "aperture")
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  ir_set_inflows(planning, kIrWet, kIrDry);
  // floor 0.05·Q, cap 12 − Q (floor below the cap in both hydrologies)
  ir_add_capped_right(planning, ir_deficit(12.0));
  planning.system.flow_right_array.back().fmin_rule =
      ir_ramp(0.0, 0.05, 0.0, 100.0);
  PlanningLP plp(std::move(planning));
  auto& sys = plp.system(first_scene_index(), PhaseIndex {1});
  CHECK(fr_low(sys, 0) == doctest::Approx(0.05 * kIrWet));
  CHECK(fr_upp(sys, 0) == doctest::Approx(1.0));
  ir_apply_aperture(sys, kIrDry);
  CHECK(fr_low(sys, 1) == doctest::Approx(0.05 * kIrDry));
  CHECK(fr_upp(sys, 1) == doctest::Approx(7.0));
}
