// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_capacity_derating.cpp
 * @brief     `annual_derating` of the capacity built by an expansion
 * @date      2026-12-23
 *
 * A build of X MW keeps X·(1 − r)^a after a years.  The balance row used
 * to multiply the carried capacity by 1 − r·(time since the horizon
 * start) in every stage, so the loss compounded: 100 MW at 5 %/year were
 * 100·0.95·0.90·0.85·0.80·0.75 = 43.6 MW after five years, not 77.4 MW,
 * and existing capacity had to be rebuilt to stay above its own schedule.
 */

#include <cmath>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/system_lp.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// `n` stages of one @p hours block.  Demand 1000 MW served by g1
/// (1 $/MWh, expandable, 5 %/year) and a 500 $/MWh backstop: every MW of
/// g1 the inputs allow is worth building.
[[nodiscard]] Planning cdr_planning(std::size_t n,
                                    double hours,
                                    std::string_view capacity,
                                    std::string_view expmod,
                                    double annual_capcost,
                                    bool one_phase_per_stage = false)
{
  std::string blocks;
  std::string stages;
  std::string phases;
  for (std::size_t i = 0; i < n; ++i) {
    const std::string_view sep = i == 0 ? "" : ",";
    blocks +=
        std::format(R"({}{{"uid": {}, "duration": {}}})", sep, i + 1, hours);
    stages +=
        std::format(R"({}{{"uid": {}, "first_block": {}, "count_block": 1}})",
                    sep,
                    i + 1,
                    i);
    phases +=
        std::format(R"({}{{"uid": {}, "first_stage": {}, "count_stage": 1}})",
                    sep,
                    i + 1,
                    i);
  }
  const auto phase_array = one_phase_per_stage
      ? std::format(R"("phase_array": [{}],)", phases)
      : std::string {};
  Planning planning;
  planning.merge(parse_planning_json(std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
              "model_options": {{"use_single_bus": true,
                                "demand_fail_cost": 10000,
                                "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{}],
    {}
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "cdr",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                      "lmax": 1000}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1,
       "capacity": {}, "expcap": 100, "expmod": {}, "capmax": 1000,
       "annual_capcost": {}, "annual_derating": 0.05}},
      {{"uid": 2, "name": "bk", "bus": "b1", "gcost": 500,
       "capacity": 1000}}]}}
}})",
      blocks,
      stages,
      phase_array,
      capacity,
      expmod,
      annual_capcost)));
  return planning;
}

/// Installed capacity [MW] of g1 in every stage, phases in order.
[[nodiscard]] std::vector<double> cdr_installed(PlanningLP& plp)
{
  std::vector<double> out;
  for (auto& sys : plp.systems().front()) {
    const auto& g1 = sys.element<GeneratorLP>(GeneratorLPSId {Uid {1}});
    const auto sol = sys.linear_interface().get_col_sol();
    for (const auto& stage : sys.phase().stages()) {
      const auto col = g1.capacity_col_at(stage);
      REQUIRE(col.has_value());
      out.push_back(col ? sol[*col] : -1.0);
    }
  }
  return out;
}

[[nodiscard]] std::vector<double> cdr_solve(Planning planning)
{
  PlanningLP plp(std::move(planning));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  return cdr_installed(plp);
}

}  // namespace

TEST_CASE("annual_derating - 100 MW built once lose 5 % per year")  // NOLINT
{
  // 100·0.95^k: 100, 95, 90.25, 85.7375, 81.450625, 77.37809375.
  const auto mw =
      cdr_solve(cdr_planning(6, 8760.0, "0", "[1, 0, 0, 0, 0, 0]", 1000.0));
  REQUIRE(mw.size() == 6);
  for (std::size_t k = 0; k < mw.size(); ++k) {
    CAPTURE(k);
    CHECK(mw[k]
          == doctest::Approx(100.0 * std::pow(0.95, static_cast<double>(k))));
  }
  CHECK(mw.back() == doctest::Approx(77.37809375));
}

TEST_CASE("annual_derating - independent of the stages per year")  // NOLINT
{
  // 25 stages of 730 h: stage 12 starts after one year, 24 after two.
  std::string expmod = "[1";
  for (int i = 1; i < 25; ++i) {
    expmod += ", 0";
  }
  expmod += ']';
  const auto mw = cdr_solve(cdr_planning(25, 730.0, "0", expmod, 1000.0));
  REQUIRE(mw.size() == 25);
  CHECK(mw[0] == doctest::Approx(100.0));
  CHECK(mw[12] == doctest::Approx(95.0));
  CHECK(mw[24] == doctest::Approx(90.25));
}

TEST_CASE("annual_derating - a later build starts at its own stage")  // NOLINT
{
  // 100 MW in stages 1 and 3: 100, 95, 90.25 + 100, 0.95 × 190.25.
  const auto mw =
      cdr_solve(cdr_planning(4, 8760.0, "0", "[1, 0, 1, 0]", 1000.0));
  REQUIRE(mw.size() == 4);
  CHECK(mw[0] == doctest::Approx(100.0));
  CHECK(mw[1] == doctest::Approx(95.0));
  CHECK(mw[2] == doctest::Approx(190.25));
  CHECK(mw[3] == doctest::Approx(180.7375));
}

TEST_CASE("annual_derating - the existing capacity is not derated")  // NOLINT
{
  // The annuity 1e8 $/MW-year is far above the 499 $/MWh × 8760 h a MW
  // saves in a year, so nothing is built: the capacity is the schedule
  // 200, 200, 150 and the objective is dispatch only,
  //   8760 · [(200 + 200 + 150)·1 + (800 + 800 + 850)·500] $.
  // It used to force builds of 5 % of 200 MW in stage 2.
  PlanningLP plp(
      cdr_planning(3, 8760.0, "[200, 200, 150]", "[1, 1, 1]", 1.0e8));
  REQUIRE(plp.resolve().has_value());
  const auto mw = cdr_installed(plp);
  REQUIRE(mw.size() == 3);
  CHECK(mw[0] == doctest::Approx(200.0));
  CHECK(mw[1] == doctest::Approx(200.0));
  CHECK(mw[2] == doctest::Approx(150.0));
  CHECK(plp.systems().front().front().linear_interface().get_obj_value()
        == doctest::Approx(8760.0 * (550.0 + (2450.0 * 500.0))));
}

TEST_CASE("annual_derating - existing plus built capacity")  // NOLINT
{
  // 200 MW existing + 100 MW built in stage 1: only the build ages.
  const auto mw =
      cdr_solve(cdr_planning(3, 8760.0, "200", "[1, 0, 0]", 1000.0));
  REQUIRE(mw.size() == 3);
  CHECK(mw[0] == doctest::Approx(300.0));
  CHECK(mw[1] == doctest::Approx(295.0));
  CHECK(mw[2] == doctest::Approx(290.25));
}

TEST_CASE("annual_derating - same law across SDDP phases")  // NOLINT
{
  PlanningLP plp(cdr_planning(4,
                              8760.0,
                              "0",
                              "[1, 0, 1, 0]",
                              1000.0,
                              /*one_phase_per_stage=*/true));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.enable_api = false;
  opts.apertures = std::vector<Uid> {};
  SDDPMethod sddp(plp, opts);
  REQUIRE(sddp.solve().has_value());
  const auto mw = cdr_installed(plp);
  REQUIRE(mw.size() == 4);
  CHECK(mw[0] == doctest::Approx(100.0));
  CHECK(mw[1] == doctest::Approx(95.0));
  CHECK(mw[2] == doctest::Approx(190.25));
  CHECK(mw[3] == doctest::Approx(180.7375));
}
