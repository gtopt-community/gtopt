// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_splice_discount_last.cpp
 * @brief     Boundary splice of the cuts of a NON-last source phase uses
 *            the source factor with the target's horizon-end rule
 *            (`discount_factor_last`)
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The manifest phase table recorded only `discount_factor_end`: the
 * annual factor at the phase end times the stage `discount_factor`
 * override of the FIRST stage of the NEXT phase.  The boundary target
 * factor uses the override of the target's OWN last stage.  Truncating a
 * case at a phase boundary and loading its own phase-k cuts as the
 * boundary therefore applied override(last stage of k) /
 * override(first stage of k+1) instead of 1: x1.25 for 3 stages of
 * 8760 h, rate 10 %, phases [s1], [s2, s3] and overrides s2 = 0.8,
 * s3 = 0.7.  The manifest now records `discount_factor_last` (annual
 * factor x the override of the phase's own last stage) and the boundary
 * compares against it.
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double dl_rate = 0.10;
constexpr double dl_year = 8760.0;
constexpr double dl_ov2 = 0.8;
constexpr double dl_ov3 = 0.7;

/// The audit case: 3 one-block stages of 8760 h, rate 10 %, phases
/// [s1], [s2, s3], stage overrides s2 = 0.8, s3 = 0.7.
[[nodiscard]] cuts::SpliceTarget dl_audit_target(bool truncated)
{
  cuts::SpliceTarget t;
  t.annual_discount_rate = dl_rate;
  t.elements = {{.cls = "Reservoir", .name = "rsv1", .uid = 1}};
  if (truncated) {
    // the case truncated at the end of s1: one phase, no override
    t.horizon_hours = dl_year;
    t.phases = {{
        .uid = 1,
        .start_hours = 0.0,
        .end_hours = dl_year,
        .num_stages = 1,
        .discount_factor_end = cuts::discount_factor_at(dl_rate, dl_year),
        .discount_factor_last = cuts::discount_factor_at(dl_rate, dl_year),
    }};
    t.phase_discount_override = {{1, 1.0}};
    t.boundary_discount_override = 1.0;
    t.stage_discount_overrides = false;
  } else {
    t.horizon_hours = 3 * dl_year;
    const double df1 = cuts::discount_factor_at(dl_rate, dl_year);
    const double df3 = cuts::discount_factor_at(dl_rate, 3 * dl_year);
    t.phases = {
        {
            .uid = 1,
            .start_hours = 0.0,
            .end_hours = dl_year,
            .num_stages = 1,
            .discount_factor_end = df1 * dl_ov2,
            .discount_factor_last = df1,
        },
        {
            .uid = 2,
            .start_hours = dl_year,
            .end_hours = 3 * dl_year,
            .num_stages = 2,
            .discount_factor_end = df3 * dl_ov3,
            .discount_factor_last = df3 * dl_ov3,
        },
    };
    t.phase_discount_override = {{1, dl_ov2}, {2, dl_ov3}};
    t.boundary_discount_override = dl_ov3;
    t.stage_discount_overrides = true;
  }
  return t;
}

/// The source manifest of the full audit case (as fill_run_context
/// writes it).
[[nodiscard]] cuts::CutManifest dl_audit_manifest(const cuts::CutTable& t)
{
  const auto full = dl_audit_target(/*truncated=*/false);
  cuts::CutManifest m;
  m.origin = "gtopt";
  m.annual_discount_rate = dl_rate;
  m.horizon_hours = full.horizon_hours;
  m.representative_hours = full.horizon_hours;
  m.num_phases = 2;
  m.num_stages = 3;
  m.phases = full.phases;
  m.stage_discount_overrides = true;
  m.payload_sha256 = cuts::payload_sha256(t);
  m.num_cuts = t.rows.size();
  return m;
}

/// Phase-1 cut of the audit run (USD; the coefficient per state unit).
[[nodiscard]] cuts::CutTable dl_phase1_table()
{
  cuts::CutTable t;
  t.has_phase = true;
  t.has_iteration = true;
  t.has_scene = true;
  t.states = {"Reservoir:rsv1"};
  t.rows = {
      {.phase = 1,
       .iteration = 1,
       .scene = 1,
       .rhs = 11438677.685950447,
       .coeffs = {-11438.677685950413}},
  };
  return t;
}

/// 3-stage hydro SDDP source: phases [s1], [s2, s3], rate 10 %, stage
/// overrides s2 = 0.8, s3 = 0.7 (4 h stages of the hydro fixture).
[[nodiscard]] Planning dl_hydro_source(const std::filesystem::path& out)
{
  auto p = make_nphase_simple_hydro_planning(3);
  p.simulation.annual_discount_rate = dl_rate;
  p.simulation.stage_array[1].discount_factor = dl_ov2;
  p.simulation.stage_array[2].discount_factor = dl_ov3;
  p.simulation.phase_array = {
      {.uid = Uid {1}, .first_stage = 0, .count_stage = 1},
      {.uid = Uid {2}, .first_stage = 1, .count_stage = 2},
  };
  p.options.output_directory = out.string();
  return p;
}

/// The same case truncated at the end of s1 (one phase, one stage).
[[nodiscard]] Planning dl_hydro_truncated(const std::filesystem::path& out)
{
  auto p = make_nphase_simple_hydro_planning(1);
  p.simulation.annual_discount_rate = dl_rate;
  p.options.output_directory = out.string();
  return p;
}

[[nodiscard]] std::string dl_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

[[nodiscard]] bool dl_has(const std::vector<std::string>& lines,
                          std::string_view needle)
{
  return std::ranges::any_of(
      lines, [&](const std::string& l) { return l.contains(needle); });
}

}  // namespace

TEST_CASE(  // NOLINT
    "cut splice: phase table records discount_factor_end and "
    "discount_factor_last")
{
  const auto dir = test::unique_test_dir("splice_dfl_table");
  const PlanningLP planning_lp(dl_hydro_source(dir));
  const auto t = cuts::splice_target_of(planning_lp);
  REQUIRE(t.phases.size() == 2);
  const auto& p1 = t.phases[0];
  const auto& p2 = t.phases[1];
  const double df1 = cuts::discount_factor_at(dl_rate, p1.end_hours);
  const double df2 = cuts::discount_factor_at(dl_rate, p2.end_hours);

  // phase 1: next-stage rule (s2 = 0.8) vs own-last rule (s1 = 1)
  CHECK(p1.discount_factor_end == doctest::Approx(df1 * dl_ov2));
  CHECK(p1.discount_factor_last.value_or(-1.0) == doctest::Approx(df1));
  // the last phase: both rules give its own last stage (s3 = 0.7)
  CHECK(p2.discount_factor_end == doctest::Approx(df2 * dl_ov3));
  CHECK(p2.discount_factor_last.value_or(-1.0)
        == doctest::Approx(df2 * dl_ov3));

  // the run manifest carries the same table, and its JSON round-trips
  cuts::CutManifest m;
  cuts::fill_run_context(planning_lp, m, "sddp");
  REQUIRE(m.phases.size() == 2);
  CHECK(m.phases[0].discount_factor_last.value_or(-1.0)
        == doctest::Approx(df1));
  const auto json = cuts::manifest_to_json(m);
  CHECK(json.contains("\"discount_factor_last\""));
  const auto back = cuts::parse_manifest(json);
  REQUIRE(back.has_value());
  REQUIRE(back->phases.size() == 2);
  CHECK(back->phases[0].discount_factor_end == doctest::Approx(df1 * dl_ov2));
  CHECK(back->phases[0].discount_factor_last.value_or(-1.0)
        == doctest::Approx(df1));
  CHECK(back->phases[1].discount_factor_last.value_or(-1.0)
        == doctest::Approx(df2 * dl_ov3));
}

TEST_CASE(  // NOLINT
    "cut splice: truncated case loading its own phase-1 cuts is the "
    "identity (x1.25 regression)")
{
  const auto table = dl_phase1_table();
  const auto m = dl_audit_manifest(table);
  const auto target = dl_audit_target(/*truncated=*/true);

  const auto plan = cuts::plan_splice(
      table, &m, target, cuts::SpliceOverrides {}, cuts::SpliceMode::automatic);
  REQUIRE(plan.has_value());
  CHECK(plan->select_phase.value_or(-1) == 1);
  CHECK(plan->time_factor == doctest::Approx(1.0));
  CHECK_FALSE(plan->operations_json().contains("discount_shift"));
  CHECK(dl_has(plan->log, "truncated at a phase boundary"));
  CHECK(dl_has(plan->log, "discount_factor_last"));
  CHECK_FALSE(dl_has(plan->warnings, "discount_factor_last"));

  SUBCASE("the next-stage factor would have given x1.25")
  {
    // the factor the boundary used before 1.4.0
    CHECK(target.horizon_hours == doctest::Approx(dl_year));
    CHECK(cuts::discount_factor_at(dl_rate, dl_year)
              / m.phases[0].discount_factor_end
          == doctest::Approx(1.25));
  }
}

TEST_CASE(  // NOLINT
    "cut splice: a foreign target keeps the next-stage source factor")
{
  // not a truncation (the target rate is 5 %, not 10 %): the source
  // factor is the one the source applied to the first cost after the
  // phase (override of s2 = 0.8), e.g. a PLP-style source into a
  // rate-based target
  const auto table = dl_phase1_table();
  const auto m = dl_audit_manifest(table);
  auto target = dl_audit_target(/*truncated=*/true);
  target.annual_discount_rate = 0.05;
  target.phases[0].discount_factor_last =
      cuts::discount_factor_at(0.05, dl_year);
  const auto plan = cuts::plan_splice(
      table, &m, target, cuts::SpliceOverrides {}, cuts::SpliceMode::automatic);
  REQUIRE(plan.has_value());
  CHECK(plan->time_factor
        == doctest::Approx(
            cuts::discount_factor_at(0.05, dl_year)
            / (cuts::discount_factor_at(dl_rate, dl_year) * dl_ov2)));
  CHECK_FALSE(dl_has(plan->log, "truncated"));
}

TEST_CASE(  // NOLINT
    "cut splice: a manifest without discount_factor_last still loads")
{
  const auto table = dl_phase1_table();
  auto m = dl_audit_manifest(table);
  for (auto& p : m.phases) {
    p.discount_factor_last.reset();
  }
  // written without the field, read back without it
  const auto json = cuts::manifest_to_json(m);
  std::string old_json = json;
  for (auto pos = old_json.find(", \"discount_factor_last\": ");
       pos != std::string::npos;
       pos = old_json.find(", \"discount_factor_last\": "))
  {
    const auto end = old_json.find('}', pos);
    old_json.erase(pos, end - pos);
  }
  REQUIRE_FALSE(old_json.contains("discount_factor_last"));
  const auto old = cuts::parse_manifest(old_json);
  REQUIRE(old.has_value());
  REQUIRE(old->phases.size() == 2);
  CHECK_FALSE(old->phases[0].discount_factor_last.has_value());
  CHECK_FALSE(old->phases[1].discount_factor_last.has_value());

  SUBCASE("non-last source phase: discount_factor_end with a warning")
  {
    const auto plan = cuts::plan_splice(table,
                                        &*old,
                                        dl_audit_target(/*truncated=*/true),
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor == doctest::Approx(1.25));
    CHECK(dl_has(plan->warnings, "no discount_factor_last for source phase 1"));
  }
  SUBCASE("last source phase: discount_factor_end is exact, no warning")
  {
    cuts::CutTable t2 = table;
    t2.rows.front().phase = 2;
    auto m2 = *old;
    m2.payload_sha256 = cuts::payload_sha256(t2);
    const auto full = dl_audit_target(/*truncated=*/false);
    const auto plan = cuts::plan_splice(
        t2, &m2, full, cuts::SpliceOverrides {}, cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor == doctest::Approx(1.0));
    CHECK_FALSE(dl_has(plan->warnings, "discount_factor_last"));
  }
}

TEST_CASE(  // NOLINT
    "cut splice: hot start keeps the next-stage rule per phase")
{
  cuts::CutTable t;
  t.has_phase = true;
  t.has_iteration = true;
  t.states = {"Reservoir:rsv1"};
  t.rows = {
      {.phase = 1, .iteration = 1, .scene = 1, .rhs = 100.0, .coeffs = {-1.0}},
      {.phase = 2, .iteration = 1, .scene = 1, .rhs = 50.0, .coeffs = {-1.0}},
  };
  const auto m = dl_audit_manifest(t);

  SUBCASE("same case: identity on every phase")
  {
    const auto plan = cuts::plan_splice(t,
                                        &m,
                                        dl_audit_target(/*truncated=*/false),
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic,
                                        cuts::SpliceRole::hot_start);
    REQUIRE(plan.has_value());
    REQUIRE(plan->phase_time_factor.size() == 2);
    CHECK(plan->phase_time_factor.at(1) == doctest::Approx(1.0));
    CHECK(plan->phase_time_factor.at(2) == doctest::Approx(1.0));
    CHECK(plan->identity());
    // a non-last target phase compares against discount_factor_end
    CHECK(dl_has(plan->log, "discount_factor_end"));
  }
  SUBCASE("truncated target: its last phase uses the horizon-end rule")
  {
    const auto plan = cuts::plan_splice(t,
                                        &m,
                                        dl_audit_target(/*truncated=*/true),
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic,
                                        cuts::SpliceRole::hot_start);
    REQUIRE(plan.has_value());
    CHECK(plan->drop_phases.contains(2));
    CHECK(plan->phase_time_factor.at(1) == doctest::Approx(1.0));
  }
}

TEST_CASE(  // NOLINT
    "cut splice e2e: 3-stage SDDP with stage overrides, truncated to s1, "
    "loads its phase-1 cuts unchanged")
{
  const auto dir = test::unique_test_dir("splice_dfl_e2e");
  const auto parquet = dir / "cuts" / "sddp_cuts.parquet";
  const auto csv = dir / "cuts" / "sddp_cuts.csv";

  // ── 1. source: 3 stages, phases [s1], [s2, s3], text cuts on ─────
  auto source = dl_hydro_source(dir / "src");
  source.options.method = MethodType::sddp;
  source.options.integrity_options.cut_text_output = true;
  double lb_src = 0.0;
  {
    PlanningLP planning_lp(std::move(source));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 30;
    opts.convergence_tol = 1e-9;
    opts.enable_api = false;
    opts.cuts_output_file = parquet.string();
    SDDPMethod sddp(planning_lp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    lb_src = results->back().lower_bound;
    CHECK(lb_src == doctest::Approx(results->back().upper_bound).epsilon(1e-6));
  }
  REQUIRE(std::filesystem::exists(csv));
  const auto table = cuts::read_cut_csv(csv);
  REQUIRE(table.has_value());
  REQUIRE_FALSE(table->rows.empty());

  // ── 2. target: the case truncated at the end of s1 ───────────────
  const auto target_planning = [&](const std::string& name)
  {
    auto p = dl_hydro_truncated(dir / name);
    FutureCost fc;
    fc.uid = Uid {1};
    fc.name = "fcf";
    fc.cuts_file = csv.string();
    fc.mode = BoundaryCutsMode::separated;
    p.system.future_cost_array = {fc};
    return p;
  };

  SUBCASE("the automatic splice keeps the cut values (no discount shift)")
  {
    const PlanningLP planning_lp(target_planning("plan"));
    const auto r = cuts::prepare_boundary_cuts_file(planning_lp, csv.string());
    REQUIRE(r.has_value());
    // the phase column is dropped (phase 1 selected), the values stay
    const auto spliced = cuts::read_cut_csv(r.value_or(""));
    REQUIRE(spliced.has_value());
    REQUIRE(spliced->rows.size() == table->rows.size());
    for (std::size_t i = 0; i < table->rows.size(); ++i) {
      CAPTURE(i);
      CHECK(spliced->rows[i].rhs == doctest::Approx(table->rows[i].rhs));
    }
    const auto sm =
        cuts::parse_manifest(dl_slurp(cuts::manifest_path_for(r.value_or(""))));
    REQUIRE(sm.has_value());
    CHECK_FALSE(sm->operations_json.contains("discount_shift"));
  }
  SUBCASE("the truncated optimum equals the source optimum")
  {
    PlanningLP planning_lp(target_planning("mono"));
    auto status = planning_lp.resolve();
    REQUIRE(status.has_value());
    const double obj = planning_lp.system(first_scene_index(), PhaseIndex {0})
                           .linear_interface()
                           .get_obj_value();
    CAPTURE(obj);
    CAPTURE(lb_src);
    // the boundary cuts bind (alpha carries the s2/s3 cost) and are loaded
    // as written: the 1-stage optimum is the 3-stage one
    CHECK(obj == doctest::Approx(lb_src).epsilon(1e-6));
  }
}
