// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_skip_uc.cpp
 * @brief     skip_commitment drops whole user constraints on commitment terms
 * @date      2026-12-23
 *
 * Under `model_options.skip_commitment` no commitment column exists.  A
 * user constraint with a `commitment(...)` term used to lose only that
 * term, which left a truncated row: an equality such as the PLEXOS
 * inertia definition `-1000·Inertia + Σ H·u = c` then pinned the other
 * terms to the constant part and made the level infeasible.  The whole
 * constraint is now skipped and reported once in the run summary;
 * constraints without commitment terms are built as before.
 */

#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{
/// Default `g1_link` row.
constexpr std::string_view k_link =
    "generator('g1').generation - 60 * commitment('uc_g1').status = 0";

/// One bus, one 1-block stage: load 60 MW, g1 30 USD/MWh with
/// Generator.pmin 25 MW and a commitment, g2 10 USD/MWh.
/// `link_row`: g1.generation = 60·u (an equality on a commitment term).
/// `cap_row`:  g2.generation <= 30 (no commitment term).
[[nodiscard]] std::string uc_case(bool skip_commitment,
                                  bool link_row,
                                  bool cap_row,
                                  std::string_view link = k_link)
{
  std::string rows;
  if (link_row) {
    rows += R"({"uid": 1, "name": "g1_link", "expression": ")"
        + std::string {link} + R"("})";
  }
  if (cap_row) {
    rows +=
        std::string {rows.empty() ? "" : ","} + R"({"uid": 2, "name": "g2_cap",
      "expression": "generator('g2').generation <= 30"})";
  }
  return std::string {R"({
  "options": {"annual_discount_rate": 0.0,
    "model_options": {"use_single_bus": true, "demand_fail_cost": 1.0e5,
                      "scale_objective": 1, "skip_commitment": )"}
  + (skip_commitment ? "true" : "false") + R"(
                      }},
  "simulation": {"block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1,
                     "chronological": true}],
    "scenario_array": [{"uid": 1}]},
  "system": {"name": "skip_commitment_uc",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 60}],
    "commitment_array": [{"uid": 1, "name": "uc_g1", "generator": "g1"}],
    "user_constraint_array": [)"
      + rows + R"(],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 30, "pmin": 25,
       "pmax": 100, "capacity": 100},
      {"uid": 2, "name": "g2", "bus": 1, "gcost": 10, "pmax": 100,
       "capacity": 100}]
  }
})";
}
}  // namespace

TEST_CASE("skip_commitment skips a user constraint with commitment terms")
{
  PlanningLP plp(parse_planning_json(uc_case(true, true, false)));
  // Truncated, the row would read g1.generation = 0 against
  // Generator.pmin = 25: infeasible.  Skipped whole, the LP is the plain
  // merit order: g1 at its 25 MW floor, g2 the other 35 MW.
  REQUIRE(plp.resolve().has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx((25.0 * 30.0) + (35.0 * 10.0)));

  const auto counts = plp.simulation().skipped_constraint_counts();
  REQUIRE(counts.contains("g1_link"));
  CHECK(counts.at("g1_link").at("skip_commitment") == 1);
}

TEST_CASE("skip_commitment keeps user constraints without commitment terms")
{
  PlanningLP plp(parse_planning_json(uc_case(true, true, true)));
  REQUIRE(plp.resolve().has_value());
  // g2_cap holds: g2 at 30 MW, g1 the other 30 MW.
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx((30.0 * 30.0) + (30.0 * 10.0)));

  const auto counts = plp.simulation().skipped_constraint_counts();
  CHECK(counts.contains("g1_link"));
  CHECK_FALSE(counts.contains("g2_cap"));
}

TEST_CASE("without skip_commitment the commitment user constraint applies")
{
  PlanningLP plp(parse_planning_json(uc_case(false, true, false)));
  REQUIRE(plp.resolve().has_value());
  // g1 = 60·u with Generator.pmin 25 forces u = 1: g1 carries the whole
  // 60 MW load.
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(60.0 * 30.0));
  CHECK(plp.simulation().skipped_constraint_counts().empty());
}

TEST_CASE("skip_commitment skips products of a parameter and a status")
{
  // The commitment reference is the term's element in one order and a
  // product factor in the other; both rows must go.
  for (const std::string_view link :
       {
           "generator('g1').generation"
           " - generator('g1').pmax * commitment('uc_g1').status = 0",
           "generator('g1').generation"
           " - commitment('uc_g1').status * generator('g1').pmax = 0",
       })
  {
    CAPTURE(link);
    PlanningLP plp(parse_planning_json(uc_case(true, true, false, link)));
    REQUIRE(plp.resolve().has_value());
    const auto& li = plp.systems().front().front().linear_interface();
    CHECK(li.get_obj_value() == doctest::Approx((25.0 * 30.0) + (35.0 * 10.0)));
    CHECK(plp.simulation().skipped_constraint_counts().contains("g1_link"));
  }
}
