// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_basic.cpp
 * @brief     SddpCutOracle self-checks and the plain Benders cut paths
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The oracle (`gtopt/sddp_cut_oracle.hpp`) stitches the phase LPs into
 * the exact deterministic equivalent of the remaining phases and checks
 * every installed cut row against it with one adversarial LP per row.
 * This file pins the oracle itself (it must flag a planted invalid cut
 * and accept a planted valid one) and runs it over the plain backward
 * pass on the small hydro fixtures.
 */

#include <algorithm>
#include <cmath>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "cut_oracle_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SDDPOptions cut_oracle_basic_opts(int max_iterations)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};  // plain Benders backward pass
  opts.enable_api = false;
  return opts;
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE(  // NOLINT
      "cut oracle - plain Benders cuts are valid on the 3-phase hydro case")
  {
    auto planning = make_3phase_hydro_planning();
    PlanningLP plp(std::move(planning));
    const auto out = test::cut_oracle_run(plp, cut_oracle_basic_opts(8));
    test::cut_oracle_require_valid(out);
    MESSAGE("3phase hydro: records="
            << out.report.records.size() << " lps=" << out.report.lps_solved
            << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
            << " UB[USD]=" << out.final_ub);
    // Deterministic single scene: SDDP converges to the true optimum.
    CHECK(out.final_lb == doctest::Approx(out.true_optimum).epsilon(1e-6));
  }

  TEST_CASE(  // NOLINT
      "cut oracle - a planted invalid cut is flagged, a valid one is not")
  {
    auto planning = make_3phase_hydro_planning();
    PlanningLP plp(std::move(planning));
    const auto opts = cut_oracle_basic_opts(4);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());

    SddpCutOracle oracle(plp, opts);
    oracle.capture();
    const auto clean = oracle.audit();
    REQUIRE(clean.violation_count() == 0);
    REQUIRE_FALSE(clean.records.empty());

    // Lift an installed optimality row: it now overestimates by the lift
    // minus the slack it had.
    const auto it =
        std::ranges::find_if(clean.records,
                             [](const CutOracleRecord& r)
                             {
                               return r.kind == CutOracleKind::optimality
                                   && r.domain == CutOracleDomain::reachable;
                             });
    REQUIRE(it != clean.records.end());
    const auto phase_index =
        PhaseIndex {static_cast<Index>(it->phase_uid.value()) - 1};
    auto& li = plp.system(first_scene_index(), phase_index).linear_interface();
    const auto row = RowIndex {it->row};
    const double low_raw = li.get_row_low_raw()[to_size(row)];
    const double lift_raw = (0.5 * std::abs(low_raw)) + 1.0;
    const auto value_before =
        oracle.cut_value(first_scene_index(), phase_index, it->row, it->state);
    li.set_row_low_raw(row, low_raw + lift_raw);
    const auto value_after =
        oracle.cut_value(first_scene_index(), phase_index, it->row, it->state);
    REQUIRE(value_before.has_value());
    REQUIRE(value_after.has_value());
    const double lift_usd =
        value_after.value_or(0.0) - value_before.value_or(0.0);
    REQUIRE(lift_usd > 0.0);

    const auto dirty = oracle.audit();
    const auto dirty_it = std::ranges::find_if(
        dirty.records,
        [&](const CutOracleRecord& r)
        {
          return r.kind == CutOracleKind::optimality && r.row == it->row
              && r.phase_uid == it->phase_uid && r.domain == it->domain;
        });
    REQUIRE(dirty_it != dirty.records.end());
    CHECK(dirty_it->min_gap
          == doctest::Approx(it->min_gap - lift_usd).epsilon(1e-6));
    if (lift_usd > it->min_gap + 1.0) {
      CHECK(dirty_it->violated);
      CHECK(dirty.violation_count(CutOracleDomain::reachable) >= 1);
    }
    MESSAGE(dirty.describe_violations());

    // Lower it instead: valid again.
    li.set_row_low_raw(row, low_raw - lift_raw);
    const auto loose = oracle.audit();
    CHECK(loose.violation_count() == 0);
  }
}
