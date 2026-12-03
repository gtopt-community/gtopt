// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_stage_params.cpp
 * @brief     PAMPL stage sets + stage-indexed params
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `set S within stage := uid ...;` and `param p{S} [default v] := uid v
 * ...;` — parse, guard rails, JSON round trip and per-stage resolution in
 * the LP (the laja template emits them for the plplajam.dat overrides).
 */

#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_user_param.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] const UserParam& find_param(const PamplParseResult& r,
                                          std::string_view name)
{
  for (const auto& p : r.params) {
    if (p.name == name) {
      return p;
    }
  }
  throw std::runtime_error("param not found");
}

// clang-format off

/// 3 stages x 1 block, 80 MW demand, cheap g1 ($20) and dear g2 ($100).
/// A constraint ``g1 <= cap`` with a stage-indexed cap moves the split.
constexpr std::string_view stage_param_case_json = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": true,
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [
        {"uid": 1, "duration": 1},
        {"uid": 2, "duration": 1},
        {"uid": 3, "duration": 1}
      ],
      "stage_array": [
        {"uid": 1, "first_block": 0, "count_block": 1},
        {"uid": 2, "first_block": 1, "count_block": 1},
        {"uid": 3, "first_block": 2, "count_block": 1}
      ],
      "scenario_array": [
        {"uid": 1, "probability_factor": 1}
      ]
    },
    "system": {
      "name": "pampl_stage_params",
      "bus_array": [
        {"uid": 1, "name": "b1"}
      ],
      "demand_array": [
        {"uid": 1, "name": "d1", "bus": "b1", "lmax": 80.0}
      ],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
         "gcost": 20, "capacity": 500},
        {"uid": 2, "name": "g2", "bus": "b1", "pmin": 0, "pmax": 500,
         "gcost": 100, "capacity": 500}
      ]
    }
  }
)json";

// clang-format on

/// Merge a PAMPL source into the case and solve; returns the raw objective.
[[nodiscard]] double solve_with_pampl(std::string_view pampl)
{
  auto planning = parse_planning_json(stage_param_case_json);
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
  return planning_lp.systems()
      .front()
      .front()
      .linear_interface()
      .get_obj_value_raw();
}

}  // namespace

TEST_SUITE("PamplStageParams")
{
  TEST_CASE("set within stage + indexed param parse")  // NOLINT
  {
    const auto r = PamplParser::parse(R"(
      # forced flows
      set FF within stage := 2 5, 6;
      param fflow{FF} := 2 40.0
                        5 -1.5   # comment inside the data
                        6 1e-3 ;
      param cap{FF} default 10 / 2 := 5 80;
      param none{FF} := ;
      set EMPTY within stage := ;
    )");

    REQUIRE(r.sets.size() == 2);
    CHECK(r.sets[0].name == "FF");
    CHECK(r.sets[0].within == "stage");
    CHECK(r.sets[0].elements == std::vector<Uid> {2, 5, 6});
    CHECK(r.sets[1].elements.empty());

    const auto& flow = find_param(r, "fflow");
    CHECK_FALSE(flow.value.has_value());
    CHECK(flow.stage_uids.value_or(std::vector<Uid> {})
          == std::vector<Uid> {2, 5, 6});
    const auto vals = flow.stage_values.value_or(std::vector<Real> {});
    REQUIRE(vals.size() == 3);
    CHECK(vals[0] == doctest::Approx(40.0));
    CHECK(vals[1] == doctest::Approx(-1.5));
    CHECK(vals[2] == doctest::Approx(1e-3));

    const auto& cap = find_param(r, "cap");
    CHECK(cap.value.value_or(-1.0) == doctest::Approx(5.0));
    CHECK(cap.stage_uids.value_or(std::vector<Uid> {}) == std::vector<Uid> {5});

    const auto& none = find_param(r, "none");
    CHECK((none.stage_uids && none.stage_uids->empty()));
  }

  TEST_CASE("scalar params accept exponent literals")  // NOLINT
  {
    const auto r = PamplParser::parse(
        "param a = 1e-05; param b = 2.5E+2; param c = a * 1e5;");
    CHECK(find_param(r, "a").value.value_or(0.0) == doctest::Approx(1e-5));
    CHECK(find_param(r, "b").value.value_or(0.0) == doctest::Approx(250.0));
    CHECK(find_param(r, "c").value.value_or(0.0) == doctest::Approx(1.0));
    // A bare `e` without digits is not an exponent.
    CHECK_THROWS_AS((void)PamplParser::parse("param d = 2e;"),
                    std::invalid_argument);
  }

  TEST_CASE("set / indexed param guard rails")  // NOLINT
  {
    const auto rejects = [](std::string_view src, std::string_view needle)
    {
      try {
        (void)PamplParser::parse(src);
      } catch (const std::invalid_argument& e) {
        const std::string msg = e.what();
        INFO(msg);
        CHECK(msg.find(needle) != std::string::npos);
        return;
      }
      FAIL("expected std::invalid_argument for: " << src);
    };

    rejects("set S := 1 2;", "within stage");
    rejects("set S within block := 1;", "unsupported axis 'block'");
    rejects("set S within stage 1;", "':='");
    rejects("set S within stage := 1 x;", "expected a number");
    rejects("set S within stage := 1.5;", "not a stage uid");
    rejects("set S within stage := -1;", "not a stage uid");
    rejects("set S within stage := 1 1;", "twice");
    rejects("set S within stage := 1", "expected ';'");
    rejects("set S within stage := 1; set S within stage := 2;",
            "duplicate set 'S'");
    rejects("param S = 1; set S within stage := 1;", "same name as a param");
    rejects("set S within stage := 1; param S = 2;", "same name as a set");
    rejects("param p{S} := 1 2;", "undeclared set 'S'");
    rejects("set S within stage := 1; param p{month} := 1 2;", "[month]");
    rejects("set S within stage := 1; param p{S := 1 2;", "'}'");
    rejects("set S within stage := 1; param p{S} = 1;", "':='");
    rejects("set S within stage := 1; param p{S} dflt 0 := 1 2;",
            "expected 'default' or ':='");
    rejects("set S within stage := 1; param p{S} := 3 2;",
            "stage 3 is not a member of set 'S'");
    rejects("set S within stage := 1; param p{S} := 1 2 1 3;", "given twice");
    rejects("set S within stage := 1; param p{S} := 1;", "has no value");
    rejects("set S within stage := 1; param p{S} := 1 2", "expected ';'");
    rejects("param p = 1; set S within stage := 1; param p{S} := 1 2;",
            "duplicate param 'p'");
    // A stage-indexed param has no single value for a value expression.
    rejects(
        "set S within stage := 1; param p{S} default 3 := 1 2;"
        " param q = p * 2;",
        "non-scalar param 'p'");
  }

  TEST_CASE("stage-indexed param JSON round trip")  // NOLINT
  {
    const UserParam p {
        .name = "cap",
        .value = 60.0,
        .stage_uids = std::vector<Uid> {1, 3},
        .stage_values = std::vector<Real> {30.0, 50.0},
    };
    const auto json = daw::json::to_json(p);
    const auto back = daw::json::from_json<UserParam>(json);
    CHECK(back.name == "cap");
    CHECK(back.value.value_or(0.0) == doctest::Approx(60.0));
    CHECK(back.stage_uids.value_or(std::vector<Uid> {})
          == std::vector<Uid> {1, 3});
    CHECK(back.stage_values.value_or(std::vector<Real> {}).size() == 2);
    CHECK_FALSE(back.monthly.has_value());
  }

  TEST_CASE("stage-indexed param resolves per stage in the LP")  // NOLINT
  {
    // Without the cap g1 serves all 3 x 80 MW at $20.
    CHECK(solve_with_pampl("") == doctest::Approx(3 * 80 * 20.0));

    // cap = 30 (stage 1), default 60 (stage 2), 50 (stage 3):
    // g1 = 30 + 60 + 50 = 140 MWh @ $20, g2 = 240 - 140 = 100 MWh @ $100.
    const double obj = solve_with_pampl(R"(
      set CAP_STAGES within stage := 1 3;
      param cap{CAP_STAGES} default 60 := 1 30  3 50;
      constraint g1_cap: generator('g1').generation <= cap;
    )");
    CHECK(obj == doctest::Approx((140 * 20.0) + (100 * 100.0)));
  }

  TEST_CASE("stage-indexed param without default fails on a missing stage")
  // NOLINT
  {
    const std::string_view pampl = R"(
      set CAP_STAGES within stage := 1 3;
      param cap{CAP_STAGES} := 1 30  3 50;
      constraint g1_cap: generator('g1').generation <= cap;
    )";
    std::string msg;
    try {
      (void)solve_with_pampl(pampl);
    } catch (const std::exception& e) {
      msg = e.what();
    }
    INFO(msg);
    CHECK(msg.find("cap") != std::string::npos);
    CHECK(msg.find("stage uid=2") != std::string::npos);

    // Restricting the constraint to the covered stages is valid.
    const double obj = solve_with_pampl(R"(
      set CAP_STAGES within stage := 1 3;
      param cap{CAP_STAGES} := 1 30  3 50;
      constraint g1_cap: generator('g1').generation <= cap,
        for(stage in {1, 3});
    )");
    // g1 = 30 + 80 + 50 = 160 @ $20, g2 = 80 @ $100.
    CHECK(obj == doctest::Approx((160 * 20.0) + (80 * 100.0)));
  }
}
