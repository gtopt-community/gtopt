// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_option.cpp
 * @brief     `sddp_options.cut_audit_oracle` (off | sample | full)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The runtime switch of the cut-validity oracle: JSON plumbing, the
 * per-iteration counters it fills, and the one-step sampled check
 * (`SddpCutOracle::audit_one_step`) the `sample` mode runs.
 */

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SDDPOptions cut_oracle_option_opts(CutAuditOracleMode mode,
                                                 bool apertures)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.apertures =
      apertures ? std::vector<Uid> {Uid {1}, Uid {2}} : std::vector<Uid> {};
  opts.cut_audit_oracle = mode;
  return opts;
}

[[nodiscard]] Planning cut_oracle_option_planning()
{
  auto planning = make_2scene_3phase_hydro_planning(0.6, 0.4);
  std::vector<std::vector<std::vector<double>>> sched;
  for (const double q : {11.0, 5.0}) {
    std::vector<std::vector<double>> per_stage;
    for (const auto& stage : planning.simulation.stage_array) {
      per_stage.emplace_back(static_cast<std::size_t>(stage.count_block), q);
    }
    sched.push_back(std::move(per_stage));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  return planning;
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("cut_audit_oracle - JSON, merge and accessor")  // NOLINT
  {
    SUBCASE("parse and round trip")
    {
      for (const auto mode : {CutAuditOracleMode::off,
                              CutAuditOracleMode::sample,
                              CutAuditOracleMode::full})
      {
        SddpOptions opts {};
        opts.cut_audit_oracle = mode;
        const std::string json = daw::json::to_json(opts);
        CAPTURE(json);
        const auto rt =
            daw::json::from_json<SddpOptions>(std::string_view {json});
        CHECK(rt.cut_audit_oracle == mode);
      }
      const auto none =
          daw::json::from_json<SddpOptions>(std::string_view {"{}"});
      CHECK_FALSE(none.cut_audit_oracle.has_value());
      CHECK_THROWS((void)daw::json::from_json<SddpOptions>(
          std::string_view {R"({"cut_audit_oracle": "everything"})"}));
    }
    SUBCASE("merge: overlay wins, unset keeps the base")
    {
      SddpOptions base {};
      base.cut_audit_oracle = CutAuditOracleMode::sample;
      base.merge(SddpOptions {});
      CHECK(base.cut_audit_oracle == CutAuditOracleMode::sample);
      SddpOptions overlay {};
      overlay.cut_audit_oracle = CutAuditOracleMode::full;
      base.merge(std::move(overlay));
      CHECK(base.cut_audit_oracle == CutAuditOracleMode::full);
    }
    SUBCASE("PlanningOptionsLP accessor defaults to off")
    {
      auto planning = cut_oracle_option_planning();
      {
        const PlanningLP plp(Planning {planning});
        CHECK(plp.options().sddp_cut_audit_oracle() == CutAuditOracleMode::off);
      }
      planning.options.sddp_options.cut_audit_oracle =
          CutAuditOracleMode::sample;
      const PlanningLP plp(std::move(planning));
      CHECK(plp.options().sddp_cut_audit_oracle()
            == CutAuditOracleMode::sample);
    }
  }

  TEST_CASE("cut_audit_oracle - per-iteration counters")  // NOLINT
  {
    for (const bool apertures : {false, true}) {
      CAPTURE(apertures);
      SUBCASE("off: nothing runs")
      {
        PlanningLP plp(cut_oracle_option_planning());
        SDDPMethod sddp(
            plp, cut_oracle_option_opts(CutAuditOracleMode::off, apertures));
        const auto results = sddp.solve();
        REQUIRE(results.has_value());
        for (const auto& ir : *results) {
          CHECK(ir.cut_oracle_checked == 0);
          CHECK(ir.cut_oracle_violations == 0);
          CHECK(std::isnan(ir.cut_oracle_optimum));
        }
      }
      SUBCASE("full: every cut checked, LB at or below the tree optimum")
      {
        PlanningLP plp(cut_oracle_option_planning());
        SDDPMethod sddp(
            plp, cut_oracle_option_opts(CutAuditOracleMode::full, apertures));
        const auto results = sddp.solve();
        REQUIRE(results.has_value());
        int checked = 0;
        for (const auto& ir : *results) {
          if (ir.cuts_added == 0) {
            continue;  // the final simulation pass adds no cut
          }
          checked += ir.cut_oracle_checked;
          CHECK(ir.cut_oracle_violations == 0);
          CHECK(ir.cut_oracle_max_violation == doctest::Approx(0.0));
          REQUIRE(std::isfinite(ir.cut_oracle_optimum));
          CHECK(ir.lower_bound <= ir.cut_oracle_optimum
                    + (1.0e-6 * (1.0 + std::abs(ir.cut_oracle_optimum))));
        }
        CHECK(checked > 0);
      }
      SUBCASE("sample: every cut checked at sampled states")
      {
        PlanningLP plp(cut_oracle_option_planning());
        SDDPMethod sddp(
            plp, cut_oracle_option_opts(CutAuditOracleMode::sample, apertures));
        const auto results = sddp.solve();
        REQUIRE(results.has_value());
        int checked = 0;
        for (const auto& ir : *results) {
          checked += ir.cut_oracle_checked;
          CHECK(ir.cut_oracle_violations == 0);
          CHECK(std::isnan(ir.cut_oracle_optimum));
        }
        CHECK(checked > 0);
      }
    }
  }

  TEST_CASE(
      "cut oracle - one-step check flags a planted invalid cut")  // NOLINT
  {
    PlanningLP plp(cut_oracle_option_planning());
    auto opts =
        cut_oracle_option_opts(CutAuditOracleMode::off, /*apertures=*/true);
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());

    CutOracleOptions oracle_opts;
    oracle_opts.matrices = false;  // structure only: no matrix reading
    SddpCutOracle oracle(plp, opts, oracle_opts);
    oracle.capture();
    const auto clean = oracle.audit_one_step();
    REQUIRE_FALSE(clean.records.empty());
    CHECK(clean.violation_count() == 0);
    CHECK(clean.lps_solved > 0);
    // Every drawn state is counted; one with an infeasible future is
    // counted too, and only those can leave a row unchecked.
    CHECK(clean.sampled_states > 0);
    CHECK(clean.infeasible_states <= clean.sampled_states);
    if (clean.infeasible_states == 0) {
      CHECK(clean.unchecked_rows == 0);
    }

    const auto it =
        std::ranges::find_if(clean.records,
                             [](const CutOracleRecord& r)
                             { return r.kind == CutOracleKind::optimality; });
    REQUIRE(it != clean.records.end());
    const auto scene_index =
        SceneIndex {static_cast<Index>(it->scene_uid.value()) - 1};
    const auto phase_index =
        PhaseIndex {static_cast<Index>(it->phase_uid.value()) - 1};
    auto& li = plp.system(scene_index, phase_index).linear_interface();
    const auto row = RowIndex {it->row};
    const double low_raw = li.get_row_low_raw()[to_size(row)];
    // Lift far beyond the slack the cut had at its tightest sample.
    li.set_row_low_raw(
        row, low_raw + std::abs(low_raw) + (10.0 * (1.0 + it->min_gap)));
    const auto dirty = oracle.audit_one_step();
    CHECK(dirty.violation_count() >= 1);
    CHECK(dirty.max_violation() > 0.0);
    MESSAGE(dirty.describe_violations(3));
  }
}
