// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_penalty_mode.cpp
 * @brief     UserConstraint penalty_mode hard | soft (#1104, 0 means 0)
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One bus, one generator (gcost 20, pmax 100), 90 MW of demand
 * (demand_fail_cost 1000) and the cap `g1 <= 50`:
 *   hard           -> 50·20 + 40·1000 = 41000
 *   soft at 5      -> 90·20 + 40·5    =  2000
 *   soft at 0      -> 90·20           =  1800 (free slack)
 * A bare `penalty: 0` used to give the hard result; it is now an input
 * error that asks for the mode.
 */

#include <algorithm>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// The case with @p uc_fields spliced into the user constraint.
[[nodiscard]] std::string ucpm_case(std::string_view uc_fields)
{
  return std::format(R"json({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": true,
      "scale_objective": 1,
      "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ucpm",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": "b1",
                          "pmax": 100, "gcost": 20, "capacity": 100}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                       "lmax": [[90.0]]}}],
    "user_constraint_array": [{{
      "uid": 1,
      "name": "cap",
      "expression": "generator('g1').generation <= 50",
      "constraint_type": "raw"{}
    }}]
  }}
}})json",
                     uc_fields);
}

/// Build and solve; returns the objective.
[[nodiscard]] double ucpm_solve(std::string_view uc_fields)
{
  auto planning = test_json::planning_from_json_strict(ucpm_case(uc_fields));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  return lp.get_obj_value();
}

/// Build only; the construction must reject the fields.
void ucpm_build_throws(std::string_view uc_fields)
{
  auto planning = test_json::planning_from_json_strict(ucpm_case(uc_fields));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  CHECK_THROWS_AS(SystemLP(planning.system, simulation_lp), std::exception);
}

[[nodiscard]] bool ucpm_validation_mentions(std::string_view uc_fields,
                                            std::string_view needle)
{
  auto planning = test_json::planning_from_json_strict(ucpm_case(uc_fields));
  const auto result = validate_planning(planning);
  return std::ranges::any_of(result.errors,
                             [needle](const std::string& e)
                             { return e.contains(needle); });
}

}  // namespace

TEST_CASE("UserConstraint penalty_mode round-trips through JSON")  // NOLINT
{
  const auto planning = test_json::planning_from_json_strict(
      ucpm_case(R"(, "penalty_mode": "soft", "penalty": 0)"));
  REQUIRE(planning.system.user_constraint_array.size() == 1);
  const auto& uc = planning.system.user_constraint_array.front();
  CHECK(uc.penalty_mode.value_or("") == "soft");
  CHECK(uc.penalty.value_or(-1.0) == doctest::Approx(0.0));
}

TEST_CASE("UserConstraint penalty_mode: LP objective per mode")  // NOLINT
{
  SUBCASE("no penalty -> hard")
  {
    CHECK(ucpm_solve("") == doctest::Approx(41000.0));
  }
  SUBCASE("explicit hard")
  {
    CHECK(ucpm_solve(R"(, "penalty_mode": "hard")")
          == doctest::Approx(41000.0));
  }
  SUBCASE("positive penalty without mode -> soft (existing cases)")
  {
    CHECK(ucpm_solve(R"(, "penalty": 5)") == doctest::Approx(2000.0));
  }
  SUBCASE("explicit soft at 5")
  {
    CHECK(ucpm_solve(R"(, "penalty_mode": "soft", "penalty": 5)")
          == doctest::Approx(2000.0));
  }
  SUBCASE("soft at 0 is a free slack: 0 means 0")
  {
    CHECK(ucpm_solve(R"(, "penalty_mode": "soft", "penalty": 0)")
          == doctest::Approx(1800.0));
  }
}

TEST_CASE("UserConstraint penalty_mode: invalid combinations")  // NOLINT
{
  SUBCASE("bare penalty 0 is ambiguous")
  {
    ucpm_build_throws(R"(, "penalty": 0)");
    CHECK(ucpm_validation_mentions(R"(, "penalty": 0)", "penalty_mode"));
  }
  SUBCASE("hard with a cost")
  {
    ucpm_build_throws(R"(, "penalty_mode": "hard", "penalty": 5)");
    CHECK(ucpm_validation_mentions(R"(, "penalty_mode": "hard", "penalty": 5)",
                                   "UserConstraint 'cap'"));
  }
  SUBCASE("soft without a cost")
  {
    ucpm_build_throws(R"(, "penalty_mode": "soft")");
    CHECK(ucpm_validation_mentions(R"(, "penalty_mode": "soft")", "penalty"));
  }
  SUBCASE("negative cost")
  {
    ucpm_build_throws(R"(, "penalty": -1)");
    CHECK(ucpm_validation_mentions(R"(, "penalty": -1)", "negative"));
  }
  SUBCASE("unknown mode word")
  {
    ucpm_build_throws(R"(, "penalty_mode": "inf")");
    CHECK(ucpm_validation_mentions(R"(, "penalty_mode": "inf")", "inf"));
  }
}

TEST_CASE("UserConstraint penalty_mode: valid cases pass validation")  // NOLINT
{
  for (const auto* fields : {"",
                             R"(, "penalty": 5)",
                             R"(, "penalty_mode": "hard")",
                             R"(, "penalty_mode": "soft", "penalty": 0)"})
  {
    CAPTURE(fields);
    CHECK_FALSE(ucpm_validation_mentions(fields, "penalty"));
  }
}
