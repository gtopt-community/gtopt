// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_cut_sign_check.cpp
 * @brief     Tests of the SDDP cut sign check (`cut_sign_check`)
 * @date      2026-12-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Unit tests of `CutSignReport` on synthetic physical cut rows
 * (`a_α α + Σ a_j x_j ≥ b`, slope d(α)/d(x_j) = −a_j / a_α): roundoff
 * floor, aggregation per state, probability, units and labels.  Then
 * two small SDDP runs on the 3-phase hydro fixture: a normal reservoir
 * (no warning) and the same reservoir made an "up-counter" (water it
 * cannot use must be spilled at a cost: more stored volume → higher
 * future cost), which the check must flag.
 */

#include <cmath>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_sign_check.hpp>
#include <gtopt/sddp_method.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

using CutSignCoeffs = std::vector<std::pair<ColIndex, double>>;

[[nodiscard]] CutSignCoeffs cut_sign_row(
    std::initializer_list<std::pair<int, double>> entries)
{
  CutSignCoeffs row;
  for (const auto& [col, coeff] : entries) {
    row.emplace_back(ColIndex {col}, coeff);
  }
  return row;
}

[[nodiscard]] CutSignState cut_sign_test_state(std::string cls,
                                               std::string name,
                                               std::string purpose)
{
  std::string unit {cut_sign_state_unit(cls)};
  return CutSignState {
      .class_name = std::move(cls),
      .name = std::move(name),
      .attribute = "efin",
      .unit = std::move(unit),
      .purpose = std::move(purpose),
  };
}

}  // namespace

TEST_CASE("SDDP cut sign check - units, purposes, volume-like states")
{
  CHECK(cut_sign_state_unit("Reservoir") == "hm3");
  CHECK(cut_sign_state_unit("VolumeRight") == "hm3");
  CHECK(cut_sign_state_unit("Battery") == "MWh");
  CHECK(cut_sign_state_unit("ThermalStorage") == "MWh");
  CHECK(cut_sign_state_unit("LngTerminal") == "m3");
  CHECK(cut_sign_state_unit("CoalStockpile") == "t");
  CHECK(cut_sign_state_unit("EmissionZone") == "tCO2");
  CHECK(cut_sign_state_unit("SomethingNew") == "unit");

  CHECK(cut_sign_state_purpose("Reservoir") == "reservoir volume");
  CHECK(cut_sign_state_purpose("EmissionZone")
        == "cumulative emissions (up-counter)");
  CHECK(cut_sign_state_purpose("SomethingNew") == "storage level");

  CHECK(cut_sign_volume_like("efin"));
  CHECK_FALSE(cut_sign_volume_like("capainst"));
  CHECK_FALSE(cut_sign_volume_like("alpha"));
  CHECK_FALSE(cut_sign_volume_like("sini"));
}

TEST_CASE("SDDP cut sign check - classifier on synthetic cuts")
{
  const ColIndex alpha {0};
  CutSignReport report;
  const auto r_idx = report.add_state(
      cut_sign_test_state("Reservoir", "r1", "reservoir volume"));
  const auto v_idx = report.add_state(
      cut_sign_test_state("VolumeRight", "v1", "up-counter (reset_value)"));
  // Same key again: deduplicated.
  CHECK(report.add_state(
            cut_sign_test_state("Reservoir", "r1", "reservoir volume"))
        == r_idx);
  REQUIRE(report.states().size() == 2);

  const CutSignReport::ColumnMap cols {
      {ColIndex {1}, r_idx},
      {ColIndex {2}, v_idx},
  };

  SUBCASE("normal cut: non-negative stored coefficients are clean")
  {
    const auto res = report.add_cut(cut_sign_row({
                                        {0, 1.0},
                                        {1, 45.0},
                                        {2, 3.0},
                                    }),
                                    alpha,
                                    cols);
    CHECK(res.checked);
    CHECK(res.volume_coefficients == 2);
    CHECK(res.positive == 0);
    CHECK(report.clean());
    CHECK(report.cuts_checked() == 1);
    CHECK(report.coefficients_checked() == 2);
    const auto text = report.describe();
    CHECK(text.contains("all d(alpha)/d(state) <= 0"));
    CHECK(report.offenders().empty());
  }

  SUBCASE("positive slope: stored coefficient < 0 is flagged")
  {
    // α − 3 x_v ≥ b  ⇔  α ≥ b + 3 x_v: slope +3 USD/hm3.
    const auto res = report.add_cut(cut_sign_row({
                                        {0, 1.0},
                                        {1, 45.0},
                                        {2, -3.0},
                                    }),
                                    alpha,
                                    cols);
    CHECK(res.positive == 1);
    CHECK_FALSE(report.clean());
    CHECK(report.cuts_flagged() == 1);
    CHECK(report.coefficients_flagged() == 1);
    CHECK(report.offending_states() == 1);
    const auto top = report.offenders();
    REQUIRE(top.size() == 1);
    CHECK(top.front().state.name == "v1");
    CHECK(top.front().count == 1);
    CHECK(top.front().seen == 1);
    CHECK(top.front().max_slope == doctest::Approx(3.0));
    const auto text = report.describe();
    CHECK(text.contains("POSITIVE"));
    CHECK(text.contains("VolumeRight 'v1' efin [up-counter (reset_value)]"));
    CHECK(text.contains("USD/hm3"));
    CHECK(text.contains("1 of 1 cut(s)"));
  }

  SUBCASE("roundoff floor: c * eps * max |slope| of the cut")
  {
    // M = 1e3 → floor = 1e3 · eps · 1e3 ≈ 2.2e-10.
    const double floor = 1e3 * std::numeric_limits<double>::epsilon() * 1e3;
    const auto tiny = report.add_cut(cut_sign_row({
                                         {0, 1.0},
                                         {1, 1e3},
                                         {2, -1e-12},
                                     }),
                                     alpha,
                                     cols);
    CHECK(tiny.floor == doctest::Approx(floor));
    CHECK(tiny.positive == 0);
    CHECK(report.clean());

    const auto real = report.add_cut(cut_sign_row({
                                         {0, 1.0},
                                         {1, 1e3},
                                         {2, -1e-9},
                                     }),
                                     alpha,
                                     cols);
    CHECK(real.positive == 1);
    CHECK_FALSE(report.clean());

    // A lone tiny positive slope sets the magnitude itself: still flagged
    // (the floor is relative, never a bare eps).
    CutSignReport lone;
    const auto li = lone.add_state(
        cut_sign_test_state("Reservoir", "r1", "reservoir volume"));
    const CutSignReport::ColumnMap lone_cols {
        {ColIndex {1}, li},
    };
    const auto res = lone.add_cut(cut_sign_row({
                                      {0, 1.0},
                                      {1, -1e-6},
                                  }),
                                  alpha,
                                  lone_cols);
    CHECK(res.positive == 1);
  }

  SUBCASE("non-volume columns neither set the magnitude nor are flagged")
  {
    // Column 3 (e.g. a capainst state) has slope +1e6: not in the map, so
    // M is taken over the volume-like coefficients only (M = 1e-8).
    const auto res = report.add_cut(cut_sign_row({
                                        {0, 1.0},
                                        {2, -1e-8},
                                        {3, -1e6},
                                    }),
                                    alpha,
                                    cols);
    CHECK(res.volume_coefficients == 1);
    CHECK(res.floor
          == doctest::Approx(1e3 * std::numeric_limits<double>::epsilon()
                             * 1e-8));
    CHECK(res.positive == 1);
    CHECK_FALSE(report.clean());
    const auto top = report.offenders();
    REQUIRE(top.size() == 1);
    CHECK(top.front().state.name == "v1");
  }

  SUBCASE("spill-cost bound: positive slope up to it is expected, INFO")
  {
    CutSignState spill =
        cut_sign_test_state("Reservoir", "r2", "reservoir volume");
    spill.expected_bound = 10.0;
    const auto s_idx = report.add_state(spill);
    const CutSignReport::ColumnMap spill_cols {
        {ColIndex {4}, s_idx},
    };
    // Slope +10 = the bound: expected, not an offence.
    const auto at = report.add_cut(cut_sign_row({
                                       {0, 1.0},
                                       {4, -10.0},
                                   }),
                                   alpha,
                                   spill_cols);
    CHECK(at.expected == 1);
    CHECK(at.positive == 0);
    // Raw slope +5 at probability 0.5 → +10 at unit probability: expected.
    const auto prob = report.add_cut(cut_sign_row({
                                         {0, 1.0},
                                         {4, -5.0},
                                     }),
                                     alpha,
                                     spill_cols,
                                     0.5);
    CHECK(prob.expected == 1);
    CHECK(report.clean());
    CHECK(report.cuts_expected() == 2);
    CHECK(report.coefficients_expected() == 2);
    CHECK(report.offenders().empty());
    const auto exp = report.expected_states();
    REQUIRE(exp.size() == 1);
    CHECK(exp.front().state.name == "r2");
    CHECK(exp.front().expected == 2);
    CHECK(exp.front().max_expected_slope == doctest::Approx(10.0));
    const auto info = report.describe_expected();
    CHECK(info.contains("spill-cost bound (expected) 10 USD/hm3"));
    CHECK(info.contains("Reservoir 'r2' efin"));
    CHECK(report.describe().contains("within the spill-cost bound"));

    // Above the bound (beyond the 1e-6 relative tolerance): WARN.
    const auto above = report.add_cut(cut_sign_row({
                                          {0, 1.0},
                                          {4, -10.5},
                                      }),
                                      alpha,
                                      spill_cols);
    CHECK(above.positive == 1);
    CHECK(above.expected == 0);
    CHECK_FALSE(report.clean());
    const auto top = report.offenders();
    REQUIRE(top.size() == 1);
    CHECK(top.front().max_slope == doctest::Approx(10.5));

    // A state without a bound (v1) is never expected.
    const auto v = report.add_cut(cut_sign_row({
                                      {0, 1.0},
                                      {2, -1.0},
                                  }),
                                  alpha,
                                  cols);
    CHECK(v.positive == 1);

    // merge keeps the expected tallies.
    CutSignReport total;
    total.merge(report);
    CHECK(total.cuts_expected() == 2);
    CHECK(total.expected_states().front().expected == 2);
  }

  SUBCASE("alpha coefficient and scene probability are divided out")
  {
    // 2 α − 4 x_v ≥ b → slope +2; probability 0.5 → +4 at unit prob.
    const auto res = report.add_cut(cut_sign_row({
                                        {0, 2.0},
                                        {2, -4.0},
                                    }),
                                    alpha,
                                    cols,
                                    0.5);
    CHECK(res.positive == 1);
    const auto top = report.offenders();
    REQUIRE(top.size() == 1);
    CHECK(top.front().max_slope == doctest::Approx(4.0));
  }

  SUBCASE("rows without a positive alpha coefficient are skipped")
  {
    const auto no_alpha = report.add_cut(cut_sign_row({
                                             {1, 1.0},
                                             {2, -1.0},
                                         }),
                                         alpha,
                                         cols);
    CHECK_FALSE(no_alpha.checked);
    const auto neg_alpha = report.add_cut(cut_sign_row({
                                              {0, -1.0},
                                              {2, -1.0},
                                          }),
                                          alpha,
                                          cols);
    CHECK_FALSE(neg_alpha.checked);
    CHECK(report.cuts_skipped() == 2);
    CHECK(report.cuts_checked() == 0);
    CHECK(report.describe().contains("2 without an alpha coefficient"));
  }

  SUBCASE("aggregation per state: count, max slope, ordering, top N")
  {
    for (const double a : {-1.0, -5.0, -2.0}) {
      report.add_cut(cut_sign_row({
                         {0, 1.0},
                         {2, a},
                     }),
                     alpha,
                     cols);
    }
    report.add_cut(cut_sign_row({
                       {0, 1.0},
                       {1, -7.0},
                   }),
                   alpha,
                   cols);
    const auto top = report.offenders();
    REQUIRE(top.size() == 2);
    CHECK(top[0].state.name == "v1");  // 3 offences first
    CHECK(top[0].count == 3);
    CHECK(top[0].max_slope == doctest::Approx(5.0));
    CHECK(top[1].state.name == "r1");
    CHECK(top[1].count == 1);
    CHECK(top[1].max_slope == doctest::Approx(7.0));
    CHECK(report.offenders(1).size() == 1);
    CHECK(report.cuts_flagged() == 4);
    const auto text = report.describe(1);
    CHECK(text.contains("top 1:"));
    CHECK_FALSE(text.contains("'r1'"));

    // merge: totals add up by state key.
    CutSignReport total;
    total.merge(report);
    total.merge(report);
    CHECK(total.cuts_checked() == 8);
    CHECK(total.cuts_flagged() == 8);
    const auto ttop = total.offenders();
    REQUIRE(ttop.size() == 2);
    CHECK(ttop[0].count == 6);
    CHECK(ttop[0].max_slope == doctest::Approx(5.0));
    total.clear();
    CHECK(total.cuts_checked() == 0);
    CHECK(total.states().empty());
  }
}

// ─── SDDP end-to-end ───────────────────────────────────────────────────────

namespace
{

[[nodiscard]] SDDPOptions cut_sign_sddp_options(bool check)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 4;
  opts.convergence_tol = 1e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.cut_sign_check = check;
  return opts;
}

}  // namespace

TEST_CASE("SDDP cut sign check - normal reservoir raises no warning")
{
  PlanningLP planning_lp(make_3phase_hydro_planning());
  SDDPMethod sddp(planning_lp, cut_sign_sddp_options(/*check=*/true));
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  const auto& report = sddp.cut_sign_report();
  CHECK(report.cuts_checked() > 0);
  CHECK(report.coefficients_checked() > 0);
  CHECK(report.clean());
  CHECK(report.offenders().empty());
  REQUIRE_FALSE(report.states().empty());
  CHECK(report.states().front().state.class_name == "Reservoir");
  CHECK(report.states().front().state.name == "rsv1");
  CHECK(report.states().front().state.unit == "hm3");
  for (const auto& ir : *results) {
    CHECK(ir.cut_sign_flagged == 0);
  }
  CHECK(results->front().cut_sign_checked > 0);
}

TEST_CASE("SDDP cut sign check - spillway-cost reservoir is expected")
{
  // Same fixture, but the turbine path carries at most 2 m3/s while the
  // inflow is 10 m3/s: the reservoir (emax 500, eini 250) fills during
  // phase 2 and every extra unit of stored water leaves through its own
  // spillway at `spillway_cost`.  The positive slope on rsv1 is the
  // reservoir's own spill cost: "spill-cost bound (expected)", INFO.
  auto planning = make_3phase_hydro_planning();
  REQUIRE_FALSE(planning.system.waterway_array.empty());
  REQUIRE_FALSE(planning.system.reservoir_array.empty());
  planning.system.waterway_array.front().fmax = 2.0;
  planning.system.reservoir_array.front().spillway_cost = 10.0;

  PlanningLP planning_lp(planning);
  SDDPMethod sddp(planning_lp, cut_sign_sddp_options(/*check=*/true));
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  const auto& report = sddp.cut_sign_report();
  CHECK(report.cuts_checked() > 0);
  CHECK(report.clean());
  CHECK(report.coefficients_expected() > 0);
  const auto exp = report.expected_states();
  REQUIRE_FALSE(exp.empty());
  CHECK(exp.front().state.name == "rsv1");
  // flow_conversion_rate 1: bound = spillway_cost + spill O&M >= 10, times
  // the hours of the stage: one spill flow for all its 1 h blocks.
  CHECK(exp.front().state.expected_bound >= 10.0);
  CHECK(exp.front().max_expected_slope > 0.0);
  CHECK(exp.front().max_expected_slope
        <= exp.front().state.expected_bound * (1.0 + kCutSignBoundRelTol));
  CHECK(report.describe_expected().contains("spill-cost bound (expected)"));
  for (const auto& ir : *results) {
    CHECK(ir.cut_sign_flagged == 0);
  }
}

TEST_CASE("SDDP cut sign check - costly bypass reservoir is flagged")
{
  // Same capped turbine path, but the excess water leaves through a
  // priced bypass waterway (fcost 10 per (m3/s)·h), not the reservoir's
  // own spillway: its spill-cost bound is only the spill O&M, so the
  // positive slope on rsv1 (an artificial up-counter: more stored volume
  // → higher future cost) is a WARN offence.
  auto planning = make_3phase_hydro_planning();
  REQUIRE_FALSE(planning.system.waterway_array.empty());
  REQUIRE_FALSE(planning.system.reservoir_array.empty());
  planning.system.waterway_array.front().fmax = 2.0;
  planning.system.waterway_array.push_back(Waterway {
      .uid = Uid {2},
      .name = "ww_bypass",
      .junction_a = Uid {1},
      .junction_b = Uid {2},
      .fmin = 0.0,
      .fmax = 1000.0,
      .fcost = 10.0,
  });

  SUBCASE("check on: warning with the state, count, slope and units")
  {
    PlanningLP planning_lp(planning);
    SDDPMethod sddp(planning_lp, cut_sign_sddp_options(/*check=*/true));
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());

    const auto& report = sddp.cut_sign_report();
    CHECK(report.cuts_checked() > 0);
    CHECK_FALSE(report.clean());
    const auto top = report.offenders();
    REQUIRE_FALSE(top.empty());
    CHECK(top.front().state.class_name == "Reservoir");
    CHECK(top.front().state.name == "rsv1");
    CHECK(top.front().state.purpose == "reservoir volume");
    CHECK(top.front().state.unit == "hm3");
    CHECK(top.front().count > 0);
    CHECK(top.front().max_slope > top.front().state.expected_bound);
    CHECK(report.describe().contains("USD/hm3"));
    CHECK(results->front().cut_sign_flagged > 0);
  }

  SUBCASE("check off: nothing classified")
  {
    PlanningLP planning_lp(planning);
    SDDPMethod sddp(planning_lp, cut_sign_sddp_options(/*check=*/false));
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    CHECK(sddp.cut_sign_report().cuts_checked() == 0);
    for (const auto& ir : *results) {
      CHECK(ir.cut_sign_checked == 0);
    }
  }
}
