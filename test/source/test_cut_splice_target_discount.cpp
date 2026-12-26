// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_splice_target_discount.cpp
 * @brief     Target present-value factor of the cut splice honours the
 *            target's stage discount_factor overrides (internal #914)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * plp2gtopt keeps PLP's discount in the stage `discount_factor`
 * (1/FactTasa) with a zero annual rate, and the boundary-cut manifest it
 * writes records the factor the planes carry at the horizon end (the last
 * stage's override, 0.7633 on CEN plp_2y).  The splice used to build the
 * target factor from the annual rate only (1 at rate 0), so a same-case
 * splice scaled the terminal future cost by 1 / 0.7633 = 1.31.
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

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

/// The stage `discount_factor` of the last stage of CEN plp_2y (stage 52,
/// 1 / FactTasa of plpeta.dat).
constexpr double plp2y_last_df = 0.7633447936831691;

/// 3 one-stage phases, annual rate 0, PLP-style stage overrides.
[[nodiscard]] Planning plp_like_planning(const std::filesystem::path& out)
{
  auto p = make_nphase_simple_hydro_planning(3);
  p.simulation.annual_discount_rate = 0.0;
  auto& st = p.simulation.stage_array;
  st[0].discount_factor = 1.0;
  st[1].discount_factor = 0.9;
  st[2].discount_factor = plp2y_last_df;
  p.options.output_directory = out.string();
  return p;
}

/// A plp2gtopt-style boundary table: no phase column, one state.
[[nodiscard]] cuts::CutTable boundary_table()
{
  cuts::CutTable t;
  t.has_phase = false;
  t.has_iteration = true;
  t.has_scene = true;
  t.states = {"Reservoir:rsv1"};
  t.rows = {
      {.iteration = 1, .scene = 1, .rhs = 2000.0, .coeffs = {-20.0}},
      {.iteration = 1, .scene = 1, .rhs = 1500.0, .coeffs = {-8.0}},
  };
  return t;
}

/// The manifest plp2gtopt writes (`gtopt_cuts.plp`): the run context of
/// the converted case (phase table with the stage overrides), the cuts at
/// the END of the horizon.
[[nodiscard]] cuts::CutManifest plp_manifest(const PlanningLP& planning_lp,
                                             const cuts::CutTable& t)
{
  cuts::CutManifest m;
  cuts::fill_run_context(planning_lp, m, "plp");
  m.origin = "plp";
  m.representative_hours = m.horizon_hours;
  m.payload_sha256 = cuts::payload_sha256(t);
  m.num_cuts = t.rows.size();
  return m;
}

void spit(const std::filesystem::path& p, std::string_view text)
{
  std::filesystem::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

}  // namespace

TEST_CASE("cut splice: parse_target_discount_mode")  // NOLINT
{
  CHECK(cuts::parse_target_discount_mode("stage").value_or(false));
  CHECK_FALSE(cuts::parse_target_discount_mode("annual").value_or(true));
  CHECK_FALSE(cuts::parse_target_discount_mode("").has_value());
  CHECK_FALSE(cuts::parse_target_discount_mode("Stage").has_value());
  CHECK(cuts::SpliceOverrides {}.target_stage_discount);
}

TEST_CASE(  // NOLINT
    "cut splice: splice_target_of records the stage discount overrides")
{
  const auto dir = test::unique_test_dir("splice_tdf_target");
  const PlanningLP planning_lp(plp_like_planning(dir));
  const auto t = cuts::splice_target_of(planning_lp);

  CHECK(t.stage_discount_overrides);
  CHECK(t.annual_discount_rate == doctest::Approx(0.0));
  CHECK(t.boundary_discount_override == doctest::Approx(plp2y_last_df));
  REQUIRE(t.phases.size() == 3);
  // the cost after phase k carries the override of the first stage of
  // phase k+1; after the last phase, the last stage's own
  CHECK(t.phase_discount_override.at(t.phases[0].uid) == doctest::Approx(0.9));
  CHECK(t.phase_discount_override.at(t.phases[1].uid)
        == doctest::Approx(plp2y_last_df));
  CHECK(t.phase_discount_override.at(t.phases[2].uid)
        == doctest::Approx(plp2y_last_df));
  CHECK(t.phases[0].discount_factor_end == doctest::Approx(0.9));
  CHECK(t.phases[2].discount_factor_end == doctest::Approx(plp2y_last_df));

  // the same table as the run manifest (source side of a later splice)
  cuts::CutManifest m;
  cuts::fill_run_context(planning_lp, m, "sddp");
  CHECK(m.stage_discount_overrides);
  REQUIRE(m.phases.size() == t.phases.size());
  for (std::size_t k = 0; k < m.phases.size(); ++k) {
    CHECK(m.phases[k].uid == t.phases[k].uid);
    CHECK(m.phases[k].discount_factor_end
          == doctest::Approx(t.phases[k].discount_factor_end));
  }

  SUBCASE("no overrides: plain annual factor")
  {
    auto p = make_nphase_simple_hydro_planning(2);
    p.simulation.annual_discount_rate = 0.1;
    p.options.output_directory = (dir / "plain").string();
    const PlanningLP plain(std::move(p));
    const auto tp = cuts::splice_target_of(plain);
    CHECK_FALSE(tp.stage_discount_overrides);
    CHECK(tp.boundary_discount_override == doctest::Approx(1.0));
    REQUIRE(tp.phases.size() == 2);
    CHECK(tp.phases[1].discount_factor_end
          == doctest::Approx(
              cuts::discount_factor_at(0.1, tp.phases[1].end_hours)));
  }
}

TEST_CASE(  // NOLINT
    "cut splice: same-case boundary splice with stage overrides is the "
    "identity (plp_2y 0.763 -> 1 regression)")
{
  const auto dir = test::unique_test_dir("splice_tdf_same");
  const PlanningLP planning_lp(plp_like_planning(dir));
  const auto table = boundary_table();
  const auto m = plp_manifest(planning_lp, table);
  const auto target = cuts::splice_target_of(planning_lp);

  SUBCASE("cut_target_discount = stage (default): factor exactly 1")
  {
    const auto plan = cuts::plan_splice(table,
                                        &m,
                                        target,
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor == doctest::Approx(1.0));
    CHECK(plan->identity());  // exactly 1: no discount_shift operation
    CHECK_FALSE(plan->operations_json().contains("discount_shift"));
  }
  SUBCASE("cut_target_discount = annual (old behaviour): x 1 / 0.7633")
  {
    cuts::SpliceOverrides ov;
    ov.target_stage_discount = false;
    const auto plan =
        cuts::plan_splice(table, &m, target, ov, cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor == doctest::Approx(1.0 / plp2y_last_df));
    CHECK(plan->time_factor == doctest::Approx(1.310024).epsilon(1e-6));
    CHECK_FALSE(plan->identity());
  }
}

TEST_CASE(  // NOLINT
    "cut splice: same-case hot-start splice with stage overrides is the "
    "identity per phase")
{
  const auto dir = test::unique_test_dir("splice_tdf_hot");
  const PlanningLP planning_lp(plp_like_planning(dir));
  cuts::CutManifest m;
  cuts::fill_run_context(planning_lp, m, "sddp");
  const auto target = cuts::splice_target_of(planning_lp);

  cuts::CutTable t;
  t.has_phase = true;
  t.has_iteration = true;
  t.states = {"Reservoir:rsv1"};
  for (const auto& p : target.phases) {
    t.rows.push_back({.phase = p.uid,
                      .iteration = 1,
                      .scene = 1,
                      .rhs = 100.0,
                      .coeffs = {-1.0}});
  }
  m.payload_sha256 = cuts::payload_sha256(t);

  const auto plan = cuts::plan_splice(t,
                                      &m,
                                      target,
                                      cuts::SpliceOverrides {},
                                      cuts::SpliceMode::automatic,
                                      cuts::SpliceRole::hot_start);
  REQUIRE(plan.has_value());
  REQUIRE(plan->phase_time_factor.size() == target.phases.size());
  for (const auto& [uid, f] : plan->phase_time_factor) {
    CAPTURE(uid);
    CHECK(f == doctest::Approx(1.0));
  }
  CHECK(plan->identity());

  SUBCASE("annual: each phase shifted by 1 / its override")
  {
    cuts::SpliceOverrides ov;
    ov.target_stage_discount = false;
    const auto old = cuts::plan_splice(t,
                                       &m,
                                       target,
                                       ov,
                                       cuts::SpliceMode::automatic,
                                       cuts::SpliceRole::hot_start);
    REQUIRE(old.has_value());
    for (const auto& p : target.phases) {
      CAPTURE(p.uid);
      CHECK(old->phase_time_factor.at(p.uid)
            == doctest::Approx(1.0 / target.phase_discount_override.at(p.uid)));
    }
  }
}

TEST_CASE(  // NOLINT
    "cut splice: target factor = annual factor x the target stage override")
{
  constexpr double year = 8760.0;
  constexpr double horizon = 2 * year;
  cuts::CutTable table = boundary_table();

  // source: a rate-based run whose cuts sit at 2 years
  cuts::CutManifest src;
  src.annual_discount_rate = 0.10;
  src.horizon_hours = horizon;
  src.representative_hours = horizon;
  src.payload_sha256 = cuts::payload_sha256(table);

  cuts::SpliceTarget tgt;
  tgt.horizon_hours = horizon;
  tgt.elements = {{.cls = "Reservoir", .name = "rsv1", .uid = 1}};

  SUBCASE("foreign case, different rate, no overrides")
  {
    tgt.annual_discount_rate = 0.05;
    const auto plan = cuts::plan_splice(table,
                                        &src,
                                        tgt,
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor
          == doctest::Approx(cuts::discount_factor_at(0.05, horizon)
                             / cuts::discount_factor_at(0.10, horizon)));
  }
  SUBCASE("foreign case, different rate, target stage override honoured")
  {
    tgt.annual_discount_rate = 0.05;
    tgt.stage_discount_overrides = true;
    tgt.boundary_discount_override = 0.8;
    const auto plan = cuts::plan_splice(table,
                                        &src,
                                        tgt,
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor
          == doctest::Approx(0.8 * cuts::discount_factor_at(0.05, horizon)
                             / cuts::discount_factor_at(0.10, horizon)));
    CHECK(std::ranges::any_of(
        plan->log,
        [](const std::string& l)
        { return l.contains("includes the stage discount_factor override"); }));

    cuts::SpliceOverrides ov;
    ov.target_stage_discount = false;
    const auto old =
        cuts::plan_splice(table, &src, tgt, ov, cuts::SpliceMode::automatic);
    REQUIRE(old.has_value());
    CHECK(old->time_factor
          == doctest::Approx(cuts::discount_factor_at(0.05, horizon)
                             / cuts::discount_factor_at(0.10, horizon)));
  }
  SUBCASE("explicit target rate keeps the target's stage override")
  {
    tgt.annual_discount_rate = 0.0;
    tgt.stage_discount_overrides = true;
    tgt.boundary_discount_override = 0.8;
    cuts::SpliceOverrides ov;
    ov.target_discount_rate = 0.10;
    const auto plan =
        cuts::plan_splice(table, &src, tgt, ov, cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor == doctest::Approx(0.8));
  }
  SUBCASE("a non-positive override is ignored")
  {
    tgt.annual_discount_rate = 0.10;
    tgt.boundary_discount_override = 0.0;
    const auto plan = cuts::plan_splice(table,
                                        &src,
                                        tgt,
                                        cuts::SpliceOverrides {},
                                        cuts::SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->time_factor == doctest::Approx(1.0));
  }
}

TEST_CASE(  // NOLINT
    "cut splice e2e: PLP-style boundary cuts of the same case load as-is "
    "(internal #914)")
{
  const auto dir = test::unique_test_dir("splice_tdf_e2e");
  const auto csv = dir / "case" / "boundary_cuts.csv";
  const auto table = boundary_table();
  {
    const PlanningLP probe(plp_like_planning(dir / "probe"));
    spit(csv, cuts::write_cut_csv(table));
    spit(cuts::manifest_path_for(csv),
         cuts::manifest_to_json(plp_manifest(probe, table)));
  }

  const auto make = [&](const std::string& name, FutureCost fc)
  {
    auto p = plp_like_planning(dir / name);
    fc.uid = Uid {1};
    fc.name = "fcf";
    fc.cuts_file = csv.string();
    // broadcast to every scene: the fixture's scene uids need not match
    // the file's `scene` column (a `separated` load would install none)
    if (!fc.mode) {
      fc.mode = BoundaryCutsMode::combined;
    }
    p.system.future_cost_array = {fc};
    return p;
  };

  SUBCASE("stage (default): the file itself, no splice")
  {
    const PlanningLP planning_lp(make("stage", {}));
    const auto r = cuts::prepare_boundary_cuts_file(planning_lp, csv.string());
    REQUIRE(r.has_value());
    CHECK(r.value_or("") == csv.string());
    CHECK_FALSE(std::filesystem::exists(dir / "stage" / "cuts_audit"));
  }
  SUBCASE("annual: spliced copy scaled by 1 / 0.7633 (old behaviour)")
  {
    FutureCost fc;
    fc.cut_target_discount = "annual";
    const PlanningLP planning_lp(make("annual", fc));
    const auto r = cuts::prepare_boundary_cuts_file(planning_lp, csv.string());
    REQUIRE(r.has_value());
    const auto out = std::filesystem::path {r.value_or("")};
    CHECK(out != csv);
    const auto spliced = cuts::read_cut_csv(out);
    REQUIRE(spliced.has_value());
    REQUIRE(spliced->rows.size() == table.rows.size());
    CHECK(spliced->rows[0].rhs
          == doctest::Approx(table.rows[0].rhs / plp2y_last_df));
    CHECK(spliced->rows[0].coeffs.at(0)
          == doctest::Approx(table.rows[0].coeffs[0] / plp2y_last_df));
  }
  SUBCASE("an unknown cut_target_discount is an input error")
  {
    FutureCost fc;
    fc.cut_target_discount = "yearly";
    const PlanningLP planning_lp(make("bad", fc));
    const auto r = cuts::prepare_boundary_cuts_file(planning_lp, csv.string());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("cut_target_discount"));
  }
  SUBCASE("SDDP: the automatic splice reaches the as-is optimum")
  {
    const auto solve = [](Planning p) -> double
    {
      p.options.method = MethodType::sddp;
      PlanningLP planning_lp(std::move(p));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 20;
      opts.convergence_tol = 1e-10;
      opts.enable_api = false;
      SDDPMethod sddp(planning_lp, opts);
      auto results = sddp.solve();
      REQUIRE(results.has_value());
      REQUIRE_FALSE(results->empty());
      return results->back().lower_bound;
    };
    FutureCost none;
    none.mode = BoundaryCutsMode::noload;
    const double lb_none = solve(make("sddp_none", none));
    FutureCost off;
    off.cut_splice = "off";
    const double lb_off = solve(make("sddp_off", off));
    const double lb_auto = solve(make("sddp_auto", {}));
    FutureCost annual;
    annual.cut_target_discount = "annual";
    const double lb_annual = solve(make("sddp_annual", annual));
    CAPTURE(lb_none);
    CAPTURE(lb_off);
    CAPTURE(lb_auto);
    CAPTURE(lb_annual);
    // the boundary cuts bind (alpha >= 700 at any end volume) ...
    REQUIRE(lb_off > lb_none + 1e-6);
    // ... the default splice is the identity ...
    CHECK(lb_auto == doctest::Approx(lb_off).epsilon(1e-9));
    // ... and `annual` scales the bound terminal cost by 1 / 0.7633
    CHECK(lb_annual > lb_off + 1e-6);
  }
}
