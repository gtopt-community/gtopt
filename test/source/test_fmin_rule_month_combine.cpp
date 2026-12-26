// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_fmin_rule_month_combine.cpp
 * @brief     `fmin_rule` month filter (`RightBoundSegment::months`) and
 *            combination with the element's own fmin (`combine`)
 * @date      2026-12-08
 *
 * Dry-season minimum flows (e.g. Peru) change by month and apply only in
 * some months, and they RAISE the element's own `fmin` rather than
 * replace it:
 *
 *   * `months` on a segment: the rule of a stage is the function of the
 *     segments listed for the stage's month; a month without one leaves
 *     the rule inactive (the own `fmin` applies).
 *   * `combine = "max"`: floor = max(fmin, rule), still capped by fmax;
 *     default `replace` keeps today's behaviour.
 *
 * Both stay DATA per (scenario, stage, aperture): the SDDP aperture
 * re-evaluation follows them, convexity is unchanged.
 *
 *   * unit: month evaluation, combination, JSON, refusals, validation.
 *   * identity: a rule whose segments list all 12 months, and `max` over
 *     a zero own fmin, build the byte-identical LP of the legacy rule and
 *     the same SDDP run.
 *   * e2e: per-month floors at build, after apertures, monolithic and
 *     SDDP (LB <= UB, chunk modes agree).
 */

#include <algorithm>
#include <cmath>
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
#include <gtopt/inflow_bound_rule.hpp>
#include <gtopt/json/json_flow_right.hpp>
#include <gtopt/json/json_waterway.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/right_bound_rule.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/waterway_lp.hpp>

#include "lp_file_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int mc_kStages = 3;
constexpr int mc_kBlocks = 4;
constexpr double mc_kWet = 11.0;
constexpr double mc_kDry = 5.0;

void mc_set_inflows(Planning& planning, double q0, double q1)
{
  std::vector<std::vector<std::vector<double>>> sched;
  for (const double q : {q0, q1}) {
    sched.emplace_back(
        static_cast<std::size_t>(mc_kStages),
        std::vector<double>(static_cast<std::size_t>(mc_kBlocks), q));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
}

/// Dry season: june `1 + 0.5 Q`, july `2 + 0.5 Q`; nothing otherwise.
[[nodiscard]] RightBoundRule mc_dry_season_rule(
    RuleCombine combine = RuleCombine::replace)
{
  return RightBoundRule {
      .segments =
          {
              {
                  .volume = 0.0,
                  .slope = 0.5,
                  .constant = 1.0,
                  .months = {MonthType::june},
              },
              {
                  .volume = 0.0,
                  .slope = 0.5,
                  .constant = 2.0,
                  .months = {MonthType::july},
              },
          },
      .cap = 100.0,
      .floor = 0.0,
      .axis = BoundRuleAxis::inflow,
      .flows = {SingleId {Uid {1}}},
      .combine = combine,
  };
}

/// Stages june, july, january, one per phase.
[[nodiscard]] Planning mc_planning()
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  mc_set_inflows(planning, mc_kWet, mc_kDry);
  auto& stages = planning.simulation.stage_array;
  stages[0].month = MonthType::june;
  stages[1].month = MonthType::july;
  stages[2].month = MonthType::january;
  return planning;
}

void mc_add_right(Planning& planning,
                  std::optional<RightBoundRule> rule,
                  std::optional<double> own_fmin)
{
  FlowRight fr {
      .uid = Uid {1},
      .name = "eco_right",
      .junction_a = SingleId {Uid {1}},
      .fmax = 100.0,
  };
  if (own_fmin.has_value()) {
    fr.fmin = *own_fmin;
  }
  fr.fmin_rule = std::move(rule);
  planning.system.flow_right_array.push_back(std::move(fr));
}

[[nodiscard]] double mc_ww_low(SystemLP& sys, std::size_t block_pos)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& ww = sys.element<WaterwayLP>(WaterwayLPSId {Uid {1}});
  const auto col =
      ww.lookup_flow_col(scenario, stage, stage.blocks()[block_pos].uid());
  REQUIRE(col.has_value());
  return sys.linear_interface().get_col_low()[col.value_or(ColIndex {0})];
}

/// Solved flow of the waterway / the right at @p block_pos of the
/// @p stage_pos-th stage of the cell.
[[nodiscard]] double mc_ww_sol(SystemLP& sys,
                               std::size_t stage_pos,
                               std::size_t block_pos)
{
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages()[stage_pos];
  const auto& ww = sys.element<WaterwayLP>(WaterwayLPSId {Uid {1}});
  const auto col =
      ww.lookup_flow_col(scenario, stage, stage.blocks()[block_pos].uid());
  REQUIRE(col.has_value());
  return sys.linear_interface().get_col_sol()[col.value_or(ColIndex {0})];
}

[[nodiscard]] double mc_fr_sol(SystemLP& sys,
                               std::size_t stage_pos,
                               std::size_t block_pos)
{
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages()[stage_pos];
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto& cols = fr.flow_cols_at(scenario, stage);
  return sys.linear_interface()
      .get_col_sol()[cols.at(stage.blocks()[block_pos].uid())];
}

[[nodiscard]] double mc_fr_low(SystemLP& sys, std::size_t block_pos)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto& cols = fr.flow_cols_at(scenario, stage);
  return sys.linear_interface()
      .get_col_low()[cols.at(stage.blocks()[block_pos].uid())];
}

/// Pin Flow 1 to @p q in every block and re-evaluate the inflow rules,
/// exactly as the SDDP aperture pass does.
void mc_apply_aperture(SystemLP& sys, double q)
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

[[nodiscard]] std::string mc_read(const std::string& path)
{
  std::ifstream in(path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

[[nodiscard]] std::vector<std::string> mc_lp_texts(PlanningLP& plp,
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
      out.push_back(mc_read(stem + ".lp"));
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return out;
}

[[nodiscard]] SDDPOptions mc_sddp_opts(ApertureChunkMode mode)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 15;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = CutSharingMode::none;
  opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
  opts.aperture_chunk_mode = mode;
  opts.enable_api = false;
  return opts;
}

}  // namespace

// ── unit ───────────────────────────────────────────────────────────────────

TEST_CASE("fmin_rule months - evaluate_bound_rule_in_month")  // NOLINT
{
  const auto rule = mc_dry_season_rule();
  CHECK(rule_has_months(rule));
  CHECK(evaluate_bound_rule_in_month(rule, 4.0, MonthType::june).value_or(-1.0)
        == doctest::Approx(3.0));
  CHECK(evaluate_bound_rule_in_month(rule, 4.0, MonthType::july).value_or(-1.0)
        == doctest::Approx(4.0));
  CHECK_FALSE(
      evaluate_bound_rule_in_month(rule, 4.0, MonthType::january).has_value());
  CHECK_THROWS(std::ignore =
                   evaluate_bound_rule_in_month(rule, 4.0, std::nullopt));

  SUBCASE("a month's own breakpoints, both sides")
  {
    // june: 1 below 10, then 1 + 0.2 (Q - 10); july flat 5.
    const RightBoundRule r {
        .segments =
            {
                {
                    .volume = 0.0,
                    .slope = 0.0,
                    .constant = 1.0,
                    .months = {MonthType::june},
                },
                {
                    .volume = 0.0,
                    .slope = 0.0,
                    .constant = 5.0,
                    .months = {MonthType::july},
                },
                {
                    .volume = 10.0,
                    .slope = 0.2,
                    .constant = -1.0,
                    .months = {MonthType::june},
                },
            },
        .axis = BoundRuleAxis::inflow,
    };
    CHECK(evaluate_bound_rule_in_month(r, 9.9, MonthType::june).value_or(-1)
          == doctest::Approx(1.0));
    CHECK(evaluate_bound_rule_in_month(r, 10.1, MonthType::june).value_or(-1)
          == doctest::Approx(1.02));
    CHECK(evaluate_bound_rule_in_month(r, 9.9, MonthType::july).value_or(-1)
          == doctest::Approx(5.0));
    CHECK(evaluate_bound_rule_in_month(r, 10.1, MonthType::july).value_or(-1)
          == doctest::Approx(5.0));
  }

  SUBCASE("no months filter: exactly evaluate_bound_rule")
  {
    RightBoundRule plain = rule;
    for (auto& seg : plain.segments) {
      seg.months.clear();
    }
    CHECK_FALSE(rule_has_months(plain));
    CHECK(evaluate_bound_rule_in_month(plain, 7.0, std::nullopt).value_or(-1)
          == evaluate_bound_rule(plain, 7.0));
  }
}

TEST_CASE("fmin_rule combine - combine_rule_floor")  // NOLINT
{
  CHECK(combine_rule_floor(RuleCombine::replace, 3.0, 5.0)
        == doctest::Approx(3.0));
  CHECK(combine_rule_floor(RuleCombine::max, 3.0, 5.0) == doctest::Approx(5.0));
  CHECK(combine_rule_floor(RuleCombine::max, 7.0, 5.0) == doctest::Approx(7.0));
  CHECK(combine_rule_floor(RuleCombine::max, 3.0, std::nullopt)
        == doctest::Approx(3.0));
}

TEST_CASE("fmin_rule months / combine - JSON")  // NOLINT
{
  const auto ww = daw::json::from_json<Waterway>(R"({
    "uid": 1, "name": "charcani6", "junction_a": 1, "fmin": 2.0,
    "fmin_rule": {
      "axis": "inflow", "flows": [1], "combine": "max",
      "segments": [
        {"volume": 0, "slope": 0, "constant": 9.7,
         "months": ["june", "july"]},
        {"volume": 0, "slope": 0, "constant": 11.4, "months": ["august"]}
      ]}})");
  REQUIRE(ww.fmin_rule.has_value());
  const auto& r = ww.fmin_rule.value_or(RightBoundRule {});
  CHECK(r.combine == RuleCombine::max);
  REQUIRE(r.segments.size() == 2);
  CHECK(r.segments[0].months
        == std::vector<MonthType> {MonthType::june, MonthType::july});
  CHECK(r.segments[1].months == std::vector<MonthType> {MonthType::august});

  const auto back = daw::json::from_json<Waterway>(daw::json::to_json(ww));
  const auto& r2 = back.fmin_rule.value_or(RightBoundRule {});
  CHECK(r2.combine == RuleCombine::max);
  REQUIRE(r2.segments.size() == 2);
  CHECK(r2.segments[0].months.size() == 2);

  SUBCASE("legacy rule: no months / combine keys")
  {
    RightBoundRule legacy = mc_dry_season_rule();
    for (auto& seg : legacy.segments) {
      seg.months.clear();
    }
    const auto out = daw::json::to_json(legacy);
    CHECK(out.find("months") == std::string::npos);
    CHECK(out.find("combine") == std::string::npos);
  }
  SUBCASE("bad names throw")
  {
    CHECK_THROWS(std::ignore = daw::json::from_json<RightBoundRule>(
                     R"({"combine": "min", "segments": []})"));
    CHECK_THROWS(std::ignore = daw::json::from_json<RightBoundRule>(
                     R"({"segments": [{"volume": 0, "slope": 0,
                         "constant": 1, "months": ["jumbo"]}]})"));
  }
}

TEST_CASE("fmin_rule months - refusals")  // NOLINT
{
  const auto build = [](auto&& mutate)
  {
    auto planning = mc_planning();
    mutate(planning);
    PlanningLP plp(std::move(planning));
    plp.system(first_scene_index(), PhaseIndex {0}).ensure_lp_built();
  };

  SUBCASE("a stage without a calendar month")
  {
    CHECK_THROWS(build(
        [](Planning& p)
        {
          p.simulation.stage_array[0].month.reset();
          p.system.waterway_array[0].fmin_rule = mc_dry_season_rule();
        }));
  }
  SUBCASE("a month listed twice on one segment")
  {
    CHECK_THROWS(build(
        [](Planning& p)
        {
          auto rule = mc_dry_season_rule();
          rule.segments[0].months = {MonthType::june, MonthType::june};
          p.system.waterway_array[0].fmin_rule = rule;
        }));
  }
  SUBCASE("months / combine on a volume bound_rule: validation error")
  {
    auto planning = mc_planning();
    RightBoundRule cap {
        .reservoir = SingleId {Uid {1}},
        .segments =
            {
                {
                    .volume = 0.0,
                    .slope = 1.0,
                    .constant = 0.0,
                    .months = {MonthType::june},
                },
            },
        .combine = RuleCombine::max,
    };
    mc_add_right(planning, std::nullopt, std::nullopt);
    planning.system.flow_right_array[0].bound_rule = std::move(cap);
    const auto result = validate_planning(planning);
    const auto has = [&](std::string_view needle)
    {
      return std::ranges::any_of(
          result.errors,
          [&](const std::string& e)
          { return e.contains("eco_right") && e.contains(needle); });
    };
    CHECK(has("\"months\""));
    CHECK(has("\"combine\""));
  }
}

// ── identity ───────────────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "fmin_rule months / combine - equivalent forms give the byte-identical "
    "LP and SDDP run")
{
  const test::PlainLpFiles plain_lp_files;
  // Legacy: `1 + 0.5 Q` every month, replace.
  const auto make = [](int form)
  {
    auto planning = mc_planning();
    auto rule = mc_dry_season_rule();
    rule.segments.resize(1);
    rule.segments[0].months.clear();
    if (form == 1) {
      // every month listed: the filter never removes anything
      for (int m = 1; m <= 12; ++m) {
        rule.segments[0].months.push_back(static_cast<MonthType>(m));
      }
    } else if (form == 2) {
      // max over a zero own fmin (rule >= 0): the same floor
      rule.combine = RuleCombine::max;
    }
    planning.system.waterway_array[0].fmin_rule = rule;
    mc_add_right(
        planning, rule, form == 2 ? std::optional {0.0} : std::nullopt);
    return planning;
  };

  PlanningLP legacy(make(0));
  const auto lp_legacy = mc_lp_texts(legacy, "mc_legacy");
  for (const int form : {1, 2}) {
    CAPTURE(form);
    PlanningLP other(make(form));
    const auto lp_other = mc_lp_texts(other, std::format("mc_form{}", form));
    REQUIRE(lp_legacy.size() == lp_other.size());
    for (std::size_t i = 0; i < lp_legacy.size(); ++i) {
      CAPTURE(i);
      CHECK_FALSE(lp_legacy[i].empty());
      CHECK(lp_legacy[i] == lp_other[i]);
    }
  }

  // Same SDDP trajectory with apertures (re-evaluated per aperture).
  PlanningLP a(make(0));
  PlanningLP b(make(1));
  SDDPMethod sa(a, mc_sddp_opts(ApertureChunkMode::per_scene));
  SDDPMethod sb(b, mc_sddp_opts(ApertureChunkMode::per_scene));
  const auto ra = sa.solve();
  const auto rb = sb.solve();
  REQUIRE(ra.has_value());
  REQUIRE(rb.has_value());
  REQUIRE(ra->size() == rb->size());
  for (std::size_t i = 0; i < ra->size(); ++i) {
    CAPTURE(i);
    CHECK((*ra)[i].lower_bound == (*rb)[i].lower_bound);
    CHECK((*ra)[i].upper_bound == (*rb)[i].upper_bound);
  }
}

// ── e2e ────────────────────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "fmin_rule months / combine - per-month floors at build and after "
    "apertures")
{
  // Waterway: own fmin 2 (replace) ; FlowRight: own fmin 4 (max).
  auto planning = mc_planning();
  planning.system.waterway_array[0].fmin = 2.0;
  planning.system.waterway_array[0].fmin_rule = mc_dry_season_rule();
  mc_add_right(planning, mc_dry_season_rule(RuleCombine::max), 4.0);
  PlanningLP plp(std::move(planning));

  struct Expect
  {
    Index phase;
    double ww_wet;
    double ww_dry;
    double fr_wet;
    double fr_dry;
  };
  // june: rule 1 + 0.5 Q = 6.5 (wet) / 3.5 (dry); july: 7.5 / 4.5;
  // january: the rule is inactive — the own fmin (2 and 4).
  for (const auto& e : {Expect {.phase = 0,
                                .ww_wet = 6.5,
                                .ww_dry = 3.5,
                                .fr_wet = 6.5,
                                .fr_dry = 4.0},
                        Expect {.phase = 1,
                                .ww_wet = 7.5,
                                .ww_dry = 4.5,
                                .fr_wet = 7.5,
                                .fr_dry = 4.5},
                        Expect {.phase = 2,
                                .ww_wet = 2.0,
                                .ww_dry = 2.0,
                                .fr_wet = 4.0,
                                .fr_dry = 4.0}})
  {
    CAPTURE(e.phase);
    auto& wet = plp.system(first_scene_index(), PhaseIndex {e.phase});
    auto& dry = plp.system(SceneIndex {1}, PhaseIndex {e.phase});
    for (std::size_t b = 0; b < static_cast<std::size_t>(mc_kBlocks); ++b) {
      CAPTURE(b);
      CHECK(mc_ww_low(wet, b) == doctest::Approx(e.ww_wet));
      CHECK(mc_ww_low(dry, b) == doctest::Approx(e.ww_dry));
      CHECK(mc_fr_low(wet, b) == doctest::Approx(e.fr_wet));
      CHECK(mc_fr_low(dry, b) == doctest::Approx(e.fr_dry));
    }
  }

  SUBCASE("apertures re-evaluate, inactive months keep the own fmin")
  {
    auto& june = plp.system(first_scene_index(), PhaseIndex {0});
    mc_apply_aperture(june, 1.0);  // rule 1.5
    CHECK(mc_ww_low(june, 0) == doctest::Approx(1.5));
    CHECK(mc_fr_low(june, 0) == doctest::Approx(4.0));  // max(4, 1.5)
    mc_apply_aperture(june, 20.0);  // rule 11
    CHECK(mc_ww_low(june, 1) == doctest::Approx(11.0));
    CHECK(mc_fr_low(june, 1) == doctest::Approx(11.0));

    auto& jan = plp.system(first_scene_index(), PhaseIndex {2});
    mc_apply_aperture(jan, 20.0);
    CHECK(mc_ww_low(jan, 2) == doctest::Approx(2.0));
    CHECK(mc_fr_low(jan, 2) == doctest::Approx(4.0));
  }

  SUBCASE("monolithic solve is feasible")
  {
    // One phase over the three stages: the LP sees july's floors when
    // it decides june.  (With one phase per stage the solve is
    // sequential and myopic: see the subcase below.)
    auto whole = mc_planning();
    whole.system.waterway_array[0].fmin = 2.0;
    whole.system.waterway_array[0].fmin_rule = mc_dry_season_rule();
    mc_add_right(whole, mc_dry_season_rule(RuleCombine::max), 4.0);
    whole.simulation.phase_array = {
        {
            .uid = Uid {1},
            .first_stage = 0,
            .count_stage = static_cast<Size>(mc_kStages),
        },
    };
    PlanningLP mono(std::move(whole));
    const auto status = mono.resolve();
    REQUIRE(status.has_value());
    CHECK(*status == 2);

    // The solved flows honour each month's floor: june / july on the
    // rule, january on the own fmin (waterway 2, right max(4, -)).
    auto& wet = mono.system(first_scene_index(), PhaseIndex {0});
    auto& dry = mono.system(SceneIndex {1}, PhaseIndex {0});
    for (const auto& [stage, ww_wet, ww_dry, fr_wet, fr_dry] :
         {std::tuple {std::size_t {0}, 6.5, 3.5, 6.5, 4.0},
          std::tuple {std::size_t {1}, 7.5, 4.5, 7.5, 4.5},
          std::tuple {std::size_t {2}, 2.0, 2.0, 4.0, 4.0}})
    {
      CAPTURE(stage);
      for (std::size_t b = 0; b < static_cast<std::size_t>(mc_kBlocks); ++b) {
        CAPTURE(b);
        CHECK(mc_ww_sol(wet, stage, b) >= ww_wet - 1e-6);
        CHECK(mc_ww_sol(dry, stage, b) >= ww_dry - 1e-6);
        CHECK(mc_fr_sol(wet, stage, b) >= fr_wet - 1e-6);
        CHECK(mc_fr_sol(dry, stage, b) >= fr_dry - 1e-6);
      }
    }
  }

  SUBCASE("one phase per stage: a myopic june leaves july infeasible")
  {
    // The rule floors are hard: the phase-by-phase solve values no water
    // left at the end of june and drains the reservoir (cheap hydro, a
    // free right withdrawal); july's floors (7.5 + 7.5 wet, 4.5 + 4.5
    // dry) then exceed the inflow (11 / 5).  No silent relaxation.
    CHECK_FALSE(plp.resolve().has_value());
  }
}

TEST_CASE(  // NOLINT
    "fmin_rule months / combine - SDDP with apertures: LB <= UB, chunk "
    "modes agree")
{
  const auto run = [](ApertureChunkMode mode)
  {
    auto planning = mc_planning();
    planning.system.reservoir_array[0].eini = 0.0;
    planning.system.waterway_array[0].fmin = 1.0;
    planning.system.waterway_array[0].fmin_rule =
        mc_dry_season_rule(RuleCombine::max);
    // A small right (0.05 Q in the dry season, 0.5 otherwise) so every
    // aperture stays feasible with an empty reservoir.
    auto small = mc_dry_season_rule();
    for (auto& seg : small.segments) {
      seg.slope = 0.05;
      seg.constant = 0.0;
    }
    mc_add_right(planning, std::move(small), 0.5);
    PlanningLP plp(std::move(planning));
    SDDPMethod sddp(plp, mc_sddp_opts(mode));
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
}
