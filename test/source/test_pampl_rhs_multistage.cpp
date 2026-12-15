// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_rhs_multistage.cpp
 * @brief     PAMPL `rhs` clause: nested [stage][block] matrix and field
 *            reference forms (multi-stage scheduled RHS)
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `rhs [v0, ...]` is one row of the [stage][block] schedule, so an hourly
 * RHS over several daily stages could not be written in PAMPL.  The
 * nested `rhs [[stage 1 blocks], [stage 2 blocks], ...]` is the JSON TB
 * matrix verbatim and `rhs "field"` the JSON FileSched string.
 */

#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

// clang-format off

/// 2 stages x 3 blocks, 80 MW demand, cheap g1 ($20) and dear g2 ($100).
constexpr std::string_view two_by_three_json = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "model_options": {
        "use_single_bus": true,
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [
        {"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
        {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1},
        {"uid": 5, "duration": 1}, {"uid": 6, "duration": 1}
      ],
      "stage_array": [
        {"uid": 1, "first_block": 0, "count_block": 3},
        {"uid": 2, "first_block": 3, "count_block": 3}
      ],
      "scenario_array": [ {"uid": 1, "probability_factor": 1} ]
    },
    "system": {
      "name": "pampl_rhs_multistage",
      "bus_array": [ {"uid": 1, "name": "b1"} ],
      "demand_array": [
        {"uid": 1, "name": "d1", "bus": "b1", "lmax": 80.0}
      ],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 20, "capacity": 500},
        {"uid": 2, "name": "g2", "bus": "b1", "gcost": 100, "capacity": 500}
      ]
    }
  }
)json";

// clang-format on

/// Solve the 2x3 case with the PAMPL constraints added; returns g1's
/// dispatch per block in global block order.
[[nodiscard]] std::vector<double> g1_dispatch(std::string_view pampl)
{
  auto planning = parse_planning_json(two_by_three_json);
  auto parsed = PamplParser::parse(pampl);
  for (auto& uc : parsed.constraints) {
    planning.system.user_constraint_array.push_back(std::move(uc));
  }
  for (auto& p : parsed.params) {
    planning.system.user_param_array.push_back(std::move(p));
  }
  PlanningLP planning_lp(std::move(planning));
  auto result = planning_lp.resolve();
  if (!result.has_value()) {
    throw std::runtime_error(result.error().message);
  }
  auto& sys = planning_lp.systems().front().front();
  const auto sol = sys.linear_interface().get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& g1 = sys.elements<GeneratorLP>().front();
  std::vector<double> out;
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& block : stage.blocks()) {
      const auto col = g1.lookup_generation_col(scenario, stage, block.uid());
      REQUIRE(col.has_value());
      out.push_back(col ? sol[*col] : -1.0);
    }
  }
  return out;
}

void check_dispatch(const std::vector<double>& got,
                    const std::vector<double>& want)
{
  REQUIRE(got.size() == want.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    CAPTURE(i);
    CHECK(got[i] == doctest::Approx(want[i]));
  }
}

}  // namespace

TEST_SUITE("PamplRhsMultiStage")
{
  TEST_CASE("nested rhs parses to the [stage][block] matrix")  // NOLINT
  {
    const auto r = PamplParser::parse(R"(
      param base = 10;
      constraint cap rhs [[base, 2*base, 30], [40, 50]]:
        generator('g1').generation <= 0;
    )");
    REQUIRE(r.constraints.size() == 1);
    const auto& rhs = r.constraints.front().rhs;
    REQUIRE(rhs.has_value());
    using Matrix = std::vector<std::vector<double>>;
    const auto value = rhs.value_or(0.0);
    REQUIRE(std::holds_alternative<Matrix>(value));
    const auto& m = std::get<Matrix>(value);
    REQUIRE(m.size() == 2);
    CHECK(m[0] == std::vector<double> {10.0, 20.0, 30.0});
    CHECK(m[1] == std::vector<double> {40.0, 50.0});
  }

  TEST_CASE("string rhs is a field reference")  // NOLINT
  {
    const auto r = PamplParser::parse(R"(
      constraint cap rhs "cap_profile": generator('g1').generation <= 0;
    )");
    REQUIRE(r.constraints.size() == 1);
    const auto& rhs = r.constraints.front().rhs;
    REQUIRE(rhs.has_value());
    const auto value = rhs.value_or(0.0);
    REQUIRE(std::holds_alternative<FileSched>(value));
    CHECK(std::get<FileSched>(value) == "cap_profile");
  }

  TEST_CASE("nested rhs guard rails")  // NOLINT
  {
    SUBCASE("empty row")
    {
      CHECK_THROWS_WITH_AS(
          (void)PamplParser::parse(
              "constraint c rhs [[1, 2], []]: generator('g').generation "
              "<= 0;"),
          doctest::Contains("row 2"),
          std::invalid_argument);
    }
    SUBCASE("a scalar mixed into the matrix")
    {
      CHECK_THROWS_AS(
          (void)PamplParser::parse(
              "constraint c rhs [[1, 2], 3]: generator('g').generation "
              "<= 0;"),
          std::invalid_argument);
    }
    SUBCASE("missing comma between rows")
    {
      CHECK_THROWS_AS(
          (void)PamplParser::parse(
              "constraint c rhs [[1, 2] [3]]: generator('g').generation "
              "<= 0;"),
          std::invalid_argument);
    }
    SUBCASE("empty field name")
    {
      CHECK_THROWS_AS(
          (void)PamplParser::parse(
              "constraint c rhs \"\": generator('g').generation <= 0;"),
          std::invalid_argument);
    }
    SUBCASE("duplicate rhs across forms")
    {
      CHECK_THROWS_WITH_AS(
          (void)PamplParser::parse(
              "constraint c rhs [[1]] rhs [2]: generator('g').generation "
              "<= 0;"),
          doctest::Contains("duplicate 'rhs'"),
          std::invalid_argument);
    }
  }

  TEST_CASE(  // NOLINT
      "nested rhs reaches the right LP rows (2 stages x 3 blocks)")
  {
    // Demand 80 per block; g1 <= rhs(stage, block) binds in every block.
    check_dispatch(g1_dispatch(R"(
      constraint g1_cap rhs [[10, 20, 30], [40, 50, 60]]:
        generator('g1').generation <= 0;
    )"),
                   {10.0, 20.0, 30.0, 40.0, 50.0, 60.0});
  }

  TEST_CASE("nested rhs with a short row names the gap")  // NOLINT
  {
    std::string msg;
    try {
      (void)g1_dispatch(R"(
        constraint g1_cap rhs [[10, 20, 30], [40, 50]]:
          generator('g1').generation <= 0;
      )");
    } catch (const std::exception& e) {
      msg = e.what();
    }
    INFO(msg);
    CHECK(msg.find("user_constraint 'g1_cap'") != std::string::npos);
  }

  TEST_CASE("flat single-row rhs keeps its single-stage meaning")  // NOLINT
  {
    // Restricted to stage 1, the flat list is that stage's blocks.
    check_dispatch(g1_dispatch(R"(
      constraint g1_cap rhs [10, 20, 30]: generator('g1').generation <= 0,
        for(stage in {1});
    )"),
                   {10.0, 20.0, 30.0, 80.0, 80.0, 80.0});
  }
}
