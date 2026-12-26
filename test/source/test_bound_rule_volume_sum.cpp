// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_bound_rule_volume_sum.cpp
 * @brief     `RightBoundRule.reservoirs`: a bound driven by the SUM of
 *            the volumes of several reservoirs
 * @date      2026-12-08
 *
 * A basin release plan (e.g. the Chili plan, Peru: Charcani VI releases
 * a monthly minimum that falls when the chain Pillones + El Pañe +
 * El Frayle + Charcani5 is empty) is a piecewise function of the TOTAL
 * stored volume of a reservoir chain.  `reservoirs` lists them; the
 * `reservoir_volume` axis then reads Σ_r V_r with exactly the
 * single-reservoir evaluation (build: case / predecessor-state volume;
 * `update_lp`: stage-start volume).
 *
 *   * unit: JSON, `rule_reservoirs`, evaluation of a known sum on both
 *     sides of every breakpoint, validation errors.
 *   * identity: `reservoirs = [R]` builds the byte-identical LP of
 *     `reservoir = R` and the same SDDP run.
 *   * e2e: a 3-reservoir chain with a pinned plan release.  The fixed
 *     plan is infeasible in a dry hydrology; the sum rule solves
 *     (monolithic and SDDP), the bound follows the STAGE-START sum in
 *     SDDP, and the plan binds where the volume allows.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/flow_right_lp.hpp>
#include <gtopt/json/json_flow_right.hpp>
#include <gtopt/json/json_volume_right.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/right_bound_rule.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/update_context.hpp>
#include <gtopt/validate_planning.hpp>

#include "lp_file_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int vs_kStages = 3;
constexpr int vs_kBlocks = 4;
constexpr double vs_kPlan = 10.0;
constexpr double vs_kSlope = 0.1;
constexpr double vs_kWet = 20.0;
constexpr double vs_kDry = 2.0;

/// `min(plan, k · V)` as a single-segment rule over the chain.
[[nodiscard]] RightBoundRule vs_chain_rule()
{
  return RightBoundRule {
      .segments =
          {
              {
                  .volume = 0.0,
                  .slope = vs_kSlope,
                  .constant = 0.0,
              },
          },
      .cap = vs_kPlan,
      .reservoirs =
          Array<SingleId> {
              SingleId {Name {"rsv1"}},
              SingleId {Uid {2}},
              SingleId {Name {"rsv3"}},
          },
  };
}

/// Per-scenario constant inflow at the downstream reservoir's junction.
void vs_set_inflows(Planning& planning, double q0, double q1)
{
  std::vector<std::vector<std::vector<double>>> sched;
  for (const double q : {q0, q1}) {
    sched.emplace_back(
        static_cast<std::size_t>(vs_kStages),
        std::vector<double>(static_cast<std::size_t>(vs_kBlocks), q));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
}

/// Chain rsv2 (j3) → rsv3 (j4) → rsv1 (j_up); the plan release is a
/// hard, pinned (fmin = fmax = plan) extraction at j_up, capped by
/// @p rule.  No turbine and a closed ww1: the ONLY outflow of the chain
/// is the plan release, so the summed storage is unique even though its
/// split among the three reservoirs is not.
[[nodiscard]] Planning vs_chain_planning(std::optional<RightBoundRule> rule,
                                         double eini_each = 20.0)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  vs_set_inflows(planning, vs_kWet, vs_kDry);
  auto& sys = planning.system;
  sys.turbine_array.clear();
  sys.waterway_array[0].fmax = 0.0;
  sys.reservoir_array[0].eini = eini_each;

  sys.junction_array.push_back({.uid = Uid {3}, .name = "j_top"});
  sys.junction_array.push_back({.uid = Uid {4}, .name = "j_mid"});
  sys.waterway_array.push_back({
      .uid = Uid {2},
      .name = "ww_top_mid",
      .junction_a = Uid {3},
      .junction_b = Uid {4},
      .fmin = 0.0,
      .fmax = 100.0,
  });
  sys.waterway_array.push_back({
      .uid = Uid {3},
      .name = "ww_mid_up",
      .junction_a = Uid {4},
      .junction_b = Uid {1},
      .fmin = 0.0,
      .fmax = 100.0,
  });
  for (const auto& [uid, name, junction] :
       {std::tuple {2, "rsv2", 3}, std::tuple {3, "rsv3", 4}})
  {
    auto rsv = sys.reservoir_array[0];
    rsv.uid = Uid {uid};
    rsv.name = name;
    rsv.junction = Uid {junction};
    rsv.eini = eini_each;
    sys.reservoir_array.push_back(std::move(rsv));
  }

  sys.flow_right_array = {
      {
          .uid = Uid {1},
          .name = "plan",
          .junction_a = Uid {1},
          .direction = -1,
          .fmin = vs_kPlan,
          .fmax = vs_kPlan,
          .bound_rule = std::move(rule),
      },
  };
  return planning;
}

/// Collapse the three single-stage phases into one 3-stage phase (the
/// monolithic extensive form of each scene).
void vs_single_phase(Planning& planning)
{
  planning.simulation.phase_array = {
      Phase {
          .uid = Uid {1},
          .first_stage = 0,
          .count_stage = vs_kStages,
      },
  };
}

/// Column bounds [low, upp] of the plan release in block 0 of @p stage.
[[nodiscard]] std::pair<double, double> vs_plan_bounds(SystemLP& sys,
                                                       std::size_t scen_pos,
                                                       std::size_t stage_pos)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios()[scen_pos];
  const auto& stage = sys.phase().stages()[stage_pos];
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto col =
      fr.flow_cols_at(scenario, stage).at(stage.blocks().front().uid());
  const auto& li = sys.linear_interface();
  return {li.get_col_low()[col], li.get_col_upp()[col]};
}

/// Σ_r stage-start volume of the chain in (@p sys, first stage), read
/// per reservoir exactly as a single-reservoir rule reads it.
[[nodiscard]] double vs_stage_start_sum(SystemLP& sys)
{
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  double sum = 0.0;
  for (const auto uid : {1, 2, 3}) {
    const auto& rsv = sys.element<ReservoirLP>(ReservoirLPSId {Uid {uid}});
    const auto rc = find_reservoir_ref_cache(rsv, scenario, stage);
    REQUIRE(rc.has_value());
    sum += physical_eini_from_cache(
        sys, scenario, stage, rc.value_or(ReservoirRefCache {}));
  }
  return sum;
}

[[nodiscard]] double vs_stage_end_sum(SystemLP& sys)
{
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  double sum = 0.0;
  for (const auto uid : {1, 2, 3}) {
    const auto& rsv = sys.element<ReservoirLP>(ReservoirLPSId {Uid {uid}});
    const auto rc = find_reservoir_ref_cache(rsv, scenario, stage);
    REQUIRE(rc.has_value());
    sum += physical_efin_from_cache(
        sys, scenario, stage, rc.value_or(ReservoirRefCache {}));
  }
  return sum;
}

[[nodiscard]] SDDPOptions vs_sddp_opts()
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = CutSharingMode::none;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  return opts;
}

[[nodiscard]] std::string vs_read(const std::string& path)
{
  std::ifstream in(path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// LP text of every (scene, phase) system of @p plp.
[[nodiscard]] std::vector<std::string> vs_lp_texts(PlanningLP& plp,
                                                   const std::string& tag)
{
  const auto dir = gtopt::test::unique_test_dir(tag);
  std::vector<std::string> out;
  for (const Index scene : {0, 1}) {
    for (const Index phase : {0, 1, 2}) {
      auto& sys = plp.system(SceneIndex {scene}, PhaseIndex {phase});
      sys.ensure_lp_built();
      const auto stem = (dir / std::format("lp_{}_{}", scene, phase)).string();
      REQUIRE(sys.linear_interface().write_lp(stem).has_value());
      out.push_back(vs_read(stem + ".lp"));
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return out;
}

[[nodiscard]] bool vs_has_error(const ValidationResult& r,
                                std::string_view a,
                                std::string_view b)
{
  return std::ranges::any_of(r.errors,
                             [&](const std::string& e)
                             { return e.contains(a) && e.contains(b); });
}

}  // namespace

// ── unit ───────────────────────────────────────────────────────────────────

TEST_CASE("RightBoundRule reservoirs - JSON round-trip")  // NOLINT
{
  const auto fr = daw::json::from_json<FlowRight>(R"({
    "uid": 1, "name": "chili", "junction_a": 1, "fmin": 9.7, "fmax": 11.4,
    "bound_rule": {
      "reservoirs": ["pillones", 2, "el_frayle", "charcani5"],
      "segments": [{"volume": 0, "slope": 0.1, "constant": 0}],
      "cap": 11.4
    }})");
  REQUIRE(fr.bound_rule.has_value());
  const auto& rule = fr.bound_rule.value_or(RightBoundRule {});
  CHECK(rule.axis == BoundRuleAxis::reservoir_volume);
  REQUIRE(rule.reservoirs.has_value());
  const auto sids = rule_reservoirs(rule);
  REQUIRE(sids.size() == 4);
  CHECK(std::get<Name>(sids[0]) == "pillones");
  CHECK(std::get<Uid>(sids[1]) == Uid {2});
  CHECK(std::get<Name>(sids[3]) == "charcani5");

  const auto back = daw::json::from_json<FlowRight>(daw::json::to_json(fr));
  const auto& rule2 = back.bound_rule.value_or(RightBoundRule {});
  REQUIRE(rule2.reservoirs.has_value());
  CHECK(rule_reservoirs(rule2).size() == 4);

  SUBCASE("legacy single-reservoir rule emits no reservoirs key")
  {
    const RightBoundRule legacy {
        .reservoir = SingleId {Uid {1}},
        .segments = {{.volume = 0.0, .slope = 1.0, .constant = 0.0}},
    };
    CHECK(daw::json::to_json(legacy).find("reservoirs") == std::string::npos);
    const auto one = rule_reservoirs(legacy);
    REQUIRE(one.size() == 1);
    CHECK(std::get<Uid>(one[0]) == Uid {1});
  }

  SUBCASE("VolumeRight.bound_rule accepts the list too")
  {
    const auto vr = daw::json::from_json<VolumeRight>(R"({
      "uid": 1, "name": "v", "reservoir": 1, "emax": 100,
      "bound_rule": {"reservoirs": [1, 2],
                     "segments": [{"volume": 0, "slope": 1,
                                   "constant": 0}]}})");
    REQUIRE(vr.bound_rule.has_value());
    CHECK(rule_reservoirs(vr.bound_rule.value_or(RightBoundRule {})).size()
          == 2);
  }
}

TEST_CASE(  // NOLINT
    "RightBoundRule reservoirs - built bound of a known sum on both sides "
    "of each breakpoint")
{
  // 2 below 50, ramp 0.2 on [50, 100) (continuous), 12 above.
  RightBoundRule rule {
      .segments =
          {
              {
                  .volume = 0.0,
                  .slope = 0.0,
                  .constant = 2.0,
              },
              {
                  .volume = 50.0,
                  .slope = 0.2,
                  .constant = -8.0,
              },
              {
                  .volume = 100.0,
                  .slope = 0.0,
                  .constant = 12.0,
              },
          },
      .reservoirs =
          Array<SingleId> {
              SingleId {Uid {1}},
              SingleId {Uid {2}},
              SingleId {Uid {3}},
          },
  };
  for (const auto& [sum, expected] : {std::pair {49.0, 2.0},
                                      std::pair {51.0, 2.2},
                                      std::pair {99.0, 11.8},
                                      std::pair {101.0, 12.0}})
  {
    CAPTURE(sum);
    CHECK(evaluate_bound_rule(rule, sum) == doctest::Approx(expected));

    // Split the sum unevenly over the chain: only the sum matters.
    auto planning = vs_chain_planning(rule);
    auto& rsvs = planning.system.reservoir_array;
    rsvs[0].eini = 0.5 * sum;
    rsvs[1].eini = 0.3 * sum;
    rsvs[2].eini = 0.2 * sum;
    planning.system.flow_right_array[0].fmin = 0.0;
    planning.system.flow_right_array[0].fmax = 100.0;
    PlanningLP plp(std::move(planning));
    auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
    CHECK(vs_plan_bounds(sys, 0, 0).second == doctest::Approx(expected));
  }
}

TEST_CASE("RightBoundRule reservoirs - validation")  // NOLINT
{
  const auto validate = [](auto&& mutate)
  {
    auto rule = vs_chain_rule();
    mutate(rule);
    auto planning = vs_chain_planning(std::move(rule));
    return validate_planning(planning);
  };

  SUBCASE("a well-formed list passes")
  {
    const auto r = validate([](RightBoundRule& /*rule*/) {});
    CHECK_FALSE(vs_has_error(r, "plan", "reservoirs"));
  }
  SUBCASE("unknown reservoir")
  {
    const auto r = validate(
        [](RightBoundRule& rule)
        {
          rule.reservoirs = Array<SingleId> {
              SingleId {Name {"rsv1"}},
              SingleId {Name {"el_pane"}},
          };
        });
    CHECK(vs_has_error(r, "FlowRight 'plan'", "unknown reservoir 'el_pane'"));
  }
  SUBCASE("empty list")
  {
    const auto r = validate([](RightBoundRule& rule)
                            { rule.reservoirs = Array<SingleId> {}; });
    CHECK(vs_has_error(r, "FlowRight 'plan'", "empty list"));
  }
  SUBCASE("duplicate entry (uid and name of the same reservoir)")
  {
    const auto r = validate(
        [](RightBoundRule& rule)
        {
          rule.reservoirs = Array<SingleId> {
              SingleId {Name {"rsv1"}},
              SingleId {Name {"rsv3"}},
              SingleId {Uid {3}},
          };
        });
    CHECK(vs_has_error(r, "FlowRight 'plan'", "'rsv3' more than once"));
  }
  SUBCASE("both reservoir and reservoirs")
  {
    const auto r = validate([](RightBoundRule& rule)
                            { rule.reservoir = SingleId {Uid {1}}; });
    CHECK(vs_has_error(r, "FlowRight 'plan'", "both"));
  }
  SUBCASE("unknown single reservoir")
  {
    const auto r = validate(
        [](RightBoundRule& rule)
        {
          rule.reservoirs.reset();
          rule.reservoir = SingleId {Name {"nope"}};
        });
    CHECK(vs_has_error(r, "FlowRight 'plan'", "unknown reservoir 'nope'"));
  }
}

// ── identity: a one-element list IS the single-reservoir rule ─────────────

TEST_CASE(  // NOLINT
    "RightBoundRule reservoirs - one element gives the byte-identical LP "
    "and SDDP run")
{
  const test::PlainLpFiles plain_lp_files;
  const auto make = [](bool as_list)
  {
    auto rule = vs_chain_rule();
    rule.reservoirs.reset();
    if (as_list) {
      rule.reservoirs = Array<SingleId> {SingleId {Name {"rsv1"}}};
    } else {
      rule.reservoir = SingleId {Name {"rsv1"}};
    }
    // Plenty of water: the single-reservoir rule must be feasible too.
    return vs_chain_planning(std::move(rule), 60.0);
  };

  PlanningLP single(make(false));
  PlanningLP listed(make(true));
  const auto lp_single = vs_lp_texts(single, "vsum_single");
  const auto lp_listed = vs_lp_texts(listed, "vsum_listed");
  REQUIRE(lp_single.size() == lp_listed.size());
  for (std::size_t i = 0; i < lp_single.size(); ++i) {
    CAPTURE(i);
    CHECK_FALSE(lp_single[i].empty());
    CHECK(lp_single[i] == lp_listed[i]);
  }

  SDDPMethod sddp_single(single, vs_sddp_opts());
  SDDPMethod sddp_listed(listed, vs_sddp_opts());
  const auto r_single = sddp_single.solve();
  const auto r_listed = sddp_listed.solve();
  REQUIRE(r_single.has_value());
  REQUIRE(r_listed.has_value());
  REQUIRE(r_single->size() == r_listed->size());
  for (std::size_t i = 0; i < r_single->size(); ++i) {
    CAPTURE(i);
    CHECK((*r_single)[i].lower_bound == (*r_listed)[i].lower_bound);
    CHECK((*r_single)[i].upper_bound == (*r_listed)[i].upper_bound);
  }
  // The update_lp-refreshed LPs agree too.
  const auto after_single = vs_lp_texts(single, "vsum_single_after");
  const auto after_listed = vs_lp_texts(listed, "vsum_listed_after");
  for (std::size_t i = 0; i < after_single.size(); ++i) {
    CAPTURE(i);
    CHECK(after_single[i] == after_listed[i]);
  }
}

// ── e2e: 3-reservoir chain, plan release ──────────────────────────────────

TEST_CASE(  // NOLINT
    "RightBoundRule reservoirs - monolithic: the fixed plan is infeasible "
    "when dry, the chain-sum rule solves")
{
  SUBCASE("fixed plan (no rule): infeasible")
  {
    auto planning = vs_chain_planning(std::nullopt);
    vs_single_phase(planning);
    PlanningLP plp(std::move(planning));
    // dry: 3 · 20 + 12 · 2 = 84 < 12 · 10.
    const auto status = plp.resolve();
    CHECK_FALSE((status.has_value() && *status == 2));
  }
  SUBCASE("sum rule: feasible, the bound is min(plan, k · Σ eini)")
  {
    auto planning = vs_chain_planning(vs_chain_rule());
    vs_single_phase(planning);
    PlanningLP plp(std::move(planning));
    const auto status = plp.resolve();
    REQUIRE(status.has_value());
    CHECK(*status == 2);
    // In-phase stages are built from the case eini (no update_lp in a
    // monolithic solve): 0.1 · 60 = 6 in every stage, pinned.
    for (const Index scene : {0, 1}) {
      auto& sys = plp.system(SceneIndex {scene}, PhaseIndex {0});
      for (std::size_t st = 0; st < static_cast<std::size_t>(vs_kStages); ++st)
      {
        CAPTURE(scene);
        CAPTURE(st);
        const auto [lo, up] = vs_plan_bounds(sys, 0, st);
        CHECK(up == doctest::Approx(6.0));
        CHECK(lo == doctest::Approx(6.0));
      }
    }
  }
  SUBCASE("single downstream reservoir instead of the sum: a lower bound")
  {
    auto rule = vs_chain_rule();
    rule.reservoirs.reset();
    rule.reservoir = SingleId {Uid {1}};
    auto planning = vs_chain_planning(std::move(rule));
    vs_single_phase(planning);
    PlanningLP plp(std::move(planning));
    auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
    CHECK(vs_plan_bounds(sys, 0, 0).second == doctest::Approx(2.0));
  }
}

TEST_CASE(  // NOLINT
    "RightBoundRule reservoirs - SDDP: the bound follows the stage-start "
    "sum, the plan binds where the volume allows")
{
  PlanningLP plp(vs_chain_planning(vs_chain_rule()));
  SDDPMethod sddp(plp, vs_sddp_opts());
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  CHECK(last.lower_bound
        <= last.upper_bound + (1.0e-6 * std::max(1.0, last.upper_bound)));

  // Hand trajectory (the plan release is the chain's only outflow, so
  // the summed storage is unique): S1 = 60, S_{t+1} = S_t + 4 q − 4 c_t,
  // c_t = min(10, 0.1 · S_t).
  //   wet (q = 20): c = 6, 10 (S2 = 116), 10 (S3 = 156) — the plan binds;
  //   dry (q = 2):  c = 6, 4.4 (S2 = 44), 3.44 (S3 = 34.4).
  const std::array<std::array<double, 3>, 2> expected {{
      {6.0, 10.0, 10.0},
      {6.0, 4.4, 3.44},
  }};
  for (const Index scene : {0, 1}) {
    for (const Index phase : {0, 1, 2}) {
      CAPTURE(scene);
      CAPTURE(phase);
      auto& sys = plp.system(SceneIndex {scene}, PhaseIndex {phase});
      const auto [lo, up] = vs_plan_bounds(sys, 0, 0);
      const auto exp_c = expected.at(static_cast<std::size_t>(scene))
                             .at(static_cast<std::size_t>(phase));
      CHECK(up == doctest::Approx(exp_c));
      CHECK(lo == doctest::Approx(exp_c));

      // The bound is min(plan, k · Σ_r stage-start V_r), the same
      // per-reservoir reads a single-reservoir rule makes ...
      const double start = vs_stage_start_sum(sys);
      CHECK(up == doctest::Approx(std::min(vs_kPlan, vs_kSlope * start)));
      if (phase > 0) {
        // ... and that stage-start sum is the predecessor's final sum.
        auto& prev = plp.system(SceneIndex {scene}, PhaseIndex {phase - 1});
        CHECK(start == doctest::Approx(vs_stage_end_sum(prev)));
      }
    }
  }
}
