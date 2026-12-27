// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_stage_kind.cpp
 * @brief     `stage in chronological`, `typical_period` or `load_blocks` in the
 *            domain and in the conditions of a constraint
 */

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/constraint_expr.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace pampl_stage_kind_test
{
namespace
{

/// Stage 1, two hours; stage 2, two plain blocks of 12 hours; stage 3, a
/// typical day of two blocks of 12 hours that repeats twice; 100 MW of demand;
/// `cheap` 10 USD/MWh and `dear` 50 USD/MWh.
constexpr std::string_view three_kinds = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {"use_single_bus": true, "scale_objective": 1,
                      "demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
      {"uid": 3, "duration": 12}, {"uid": 4, "duration": 12},
      {"uid": 5, "duration": 24}, {"uid": 6, "duration": 24}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 2, "chronological": true},
      {"uid": 2, "first_block": 2, "count_block": 2},
      {"uid": 3, "first_block": 4, "count_block": 2, "chronological": true,
       "period_hours": 24}
    ],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "three_kinds",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 100.0}],
    "generator_array": [
      {"uid": 1, "name": "cheap", "bus": "b1", "pmax": 200, "gcost": 10},
      {"uid": 2, "name": "dear", "bus": "b1", "pmax": 200, "gcost": 50}
    ]
  }
})";

/// Total cost [USD] with one constraint.
[[nodiscard]] double cost(std::string_view expression)
{
  auto planning = parse_planning_json(three_kinds);
  planning.system.user_constraint_array.push_back(UserConstraint {
      .uid = Uid {1},
      .name = "limit",
      .expression = std::string {expression},
  });
  PlanningLP planning_lp(std::move(planning));
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  const auto& systems = planning_lp.systems();
  return systems.front().front().linear_interface().get_obj_value_raw();
}

}  // namespace
}  // namespace pampl_stage_kind_test

TEST_CASE("stage_kind_of - a periodic stage is a typical period")  // NOLINT
{
  CHECK((stage_kind_of(true, false) == StageKind::Chronological));
  CHECK((stage_kind_of(true, true) == StageKind::TypicalPeriod));
  CHECK((stage_kind_of(false, true) == StageKind::TypicalPeriod));
  CHECK((stage_kind_of(false, false) == StageKind::LoadBlocks));
}

TEST_CASE("constraint domain - kind of stage")  // NOLINT
{
  constexpr std::string_view row = "generator('cheap').generation <= 40";
  const auto domain = [&](std::string_view clause)
  {
    return ConstraintParser::parse(std::string {row} + std::string {clause})
        .domain;
  };
  CHECK_FALSE(domain("").stage_kind.has_value());
  CHECK((domain(", for(stage in chronological)").stage_kind
         == StageKind::Chronological));
  CHECK((domain(", for(stage in typical_period)").stage_kind
         == StageKind::TypicalPeriod));
  const auto blocks = domain(", for(stage in load_blocks, block in {3})");
  CHECK((blocks.stage_kind == StageKind::LoadBlocks));
  CHECK(blocks.stages.is_all);
  CHECK_FALSE(blocks.blocks.is_all);
  // the names belong to `stage` only, and are not members of a list
  CHECK_THROWS_AS((void)domain(", for(block in chronological)"),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)domain(", for(stage in {chronological})"),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)domain(", for(stage in chrono)"), ConstraintParseError);
}

TEST_CASE("constraint domain - one limit for each kind of stage")  // NOLINT
{
  using namespace pampl_stage_kind_test;
  // 74 h x 100 MW x 10 USD/MWh, and 40 USD/MWh more for what moves to `dear`
  constexpr double free_cost = 74 * 100 * 10.0;
  constexpr double hours = 2 * 60 * 40.0;
  constexpr double blocks = 24 * 60 * 40.0;
  CHECK(cost("generator('cheap').generation <= 200")
        == doctest::Approx(free_cost));
  CHECK(cost("generator('cheap').generation <= 40, for(stage in chronological)")
        == doctest::Approx(free_cost + hours));
  CHECK(cost("generator('cheap').generation <= 40, for(stage in load_blocks)")
        == doctest::Approx(free_cost + blocks));
  CHECK(
      cost("generator('cheap').generation <= 40, for(stage in typical_period)")
      == doctest::Approx(free_cost + (48 * 60 * 40.0)));
  CHECK(cost("generator('cheap').generation <= 40, for(stage = 1)")
        == doctest::Approx(free_cost + hours));
}

TEST_CASE("if condition - kind of stage")  // NOLINT
{
  using namespace pampl_stage_kind_test;
  constexpr double free_cost = 74 * 100 * 10.0;
  // twice the power counts in the hours: 20 MW there, 40 MW elsewhere
  CHECK(cost("if stage in chronological "
             "then (2 * generator('cheap').generation) "
             "else (generator('cheap').generation) <= 40")
        == doctest::Approx(free_cost + (2 * 80 * 40.0) + (72 * 60 * 40.0)));
  CHECK(cost("if stage in load_blocks and block in {3} "
             "then (generator('cheap').generation) <= 40")
        == doctest::Approx(free_cost + (12 * 60 * 40.0)));
}
