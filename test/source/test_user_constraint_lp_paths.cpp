// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_lp_paths.cpp
 * @brief     UserConstraintLP lowering errors (monthly / stage-indexed
 *            parameter defects, non-convex min/max use) and the
 *            `constraint_mode = debug` trace of a resolved constraint.
 * @date      2026-12-01 (ported 2026-12-10)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

/// One-bus, one-block, two-generator case.  @p stage_extra is spliced into
/// the stage object, @p params is the `user_param_array` body and @p ucs
/// the `user_constraint_array` body.
auto ucp_case(std::string_view stage_extra,
              std::string_view params,
              std::string_view ucs,
              std::string_view mode = "strict") -> std::string
{
  return std::format(
      R"json({{
  "options": {{
    "output_compression": "uncompressed",
    "constraint_mode": "{}",
    "model_options": {{
      "use_single_bus": true,
      "scale_objective": 1,
      "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1{}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "uc_paths",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "capacity": 80}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 20, "capacity": 500}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 30, "capacity": 500}}
    ],
    "user_param_array": [{}],
    "user_constraint_array": [{}]
  }}
}})json",
      mode,
      stage_extra,
      params,
      ucs);
}

/// Build the PlanningLP and return the lowering error message ("" when the
/// build succeeded).
auto ucp_build_error(const std::string& json) -> std::string
{
  auto planning = parse_planning_json(json);
  try {
    const PlanningLP plp(std::move(planning));
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  return {};
}

constexpr std::string_view kUcpMonthlyUc =
    R"({"uid": 1, "name": "uc_m", )"
    R"("expression": "generator('g1').generation <= irr + 150"})";

}  // namespace

TEST_CASE("UserConstraint monthly parameter defects")  // NOLINT
{
  SUBCASE("stage without a calendar month")
  {
    const auto msg = ucp_build_error(
        ucp_case("",
                 R"({"name": "irr", "monthly": [1,2,3,4,5,6,7,8,9,10,11,12]})",
                 kUcpMonthlyUc));
    CHECK(msg.find("monthly parameter 'irr' requires stage.month")
          != std::string::npos);
    CHECK(msg.find("stage uid=1") != std::string::npos);
  }

  SUBCASE("monthly array shorter than the stage month")
  {
    const auto msg =
        ucp_build_error(ucp_case(R"(, "month": "april")",
                                 R"({"name": "irr", "monthly": [1,2,3]})",
                                 kUcpMonthlyUc));
    CHECK(msg.find("'irr' has 3 entries") != std::string::npos);
    CHECK(msg.find("index 3") != std::string::npos);
  }

  SUBCASE("a full year resolves")
  {
    CHECK(ucp_build_error(
              ucp_case(
                  R"(, "month": "april")",
                  R"({"name": "irr", "monthly": [1,2,3,4,5,6,7,8,9,10,11,12]})",
                  kUcpMonthlyUc))
              .empty());
  }
}

TEST_CASE("UserConstraint stage-indexed parameter defects")  // NOLINT
{
  SUBCASE("fewer stage_values than stage_uids")
  {
    const auto msg = ucp_build_error(
        ucp_case("",
                 R"({"name": "irr", "stage_uids": [1], "stage_values": []})",
                 kUcpMonthlyUc));
    CHECK(msg.find("stage-indexed parameter 'irr' has 1 stage_uids but 0 "
                   "stage_values")
          != std::string::npos);
  }

  SUBCASE("matching values resolve")
  {
    CHECK(ucp_build_error(
              ucp_case(
                  "",
                  R"({"name": "irr", "stage_uids": [1], "stage_values": [10]})",
                  kUcpMonthlyUc))
              .empty());
  }
}

TEST_CASE("UserConstraint non-convex min/max use is rejected")  // NOLINT
{
  const auto uc = [](std::string_view expr)
  {
    return std::format(R"({{"uid": 1, "name": "uc_mm", "expression": "{}"}})",
                       expr);
  };

  SUBCASE("max(...) >= rhs")
  {
    const auto msg = ucp_build_error(ucp_case(
        "",
        R"({"name": "unused", "value": 0})",
        uc("max(generator('g1').generation, generator('g2').generation) "
           ">= 10")));
    CHECK(msg.find("non-convex use of max(...)") != std::string::npos);
    CHECK(msg.find("constraint='>='") != std::string::npos);
  }

  SUBCASE("min(...) <= rhs")
  {
    const auto msg = ucp_build_error(ucp_case(
        "",
        R"({"name": "unused", "value": 0})",
        uc("min(generator('g1').generation, generator('g2').generation) "
           "<= 10")));
    CHECK(msg.find("non-convex use of min(...)") != std::string::npos);
    CHECK(msg.find("constraint='<='") != std::string::npos);
  }

  SUBCASE("max(...) = rhs")
  {
    const auto msg = ucp_build_error(ucp_case(
        "",
        R"({"name": "unused", "value": 0})",
        uc("max(generator('g1').generation, generator('g2').generation) "
           "= 10")));
    CHECK(msg.find("non-convex use of max(...)") != std::string::npos);
    CHECK(msg.find("constraint='='") != std::string::npos);
  }

  SUBCASE("convex max(...) <= rhs is accepted")
  {
    CHECK(ucp_build_error(ucp_case("",
                                   R"({"name": "unused", "value": 0})",
                                   uc("max(generator('g1').generation, "
                                      "generator('g2').generation) <= 80")))
              .empty());
  }
}

TEST_CASE("UserConstraint constraint_mode=debug traces the lowering")  // NOLINT
{
  gtopt::test::LogCapture logs;
  auto planning = parse_planning_json(ucp_case(
      R"(, "month": "april")",
      R"({"name": "cap", "value": 35})",
      R"({"uid": 1, "name": "uc_dbg", )"
      R"("expression": "generator('g1').generation <= cap + 150"}, )"
      R"({"uid": 2, "name": "uc_env", "expression": )"
      R"("max(generator('g1').generation, generator('g2').generation) )"
      R"(<= 400"})",
      "debug"));
  PlanningLP plp(std::move(planning));
  auto r = plp.resolve();
  REQUIRE(r.has_value());

  CHECK(logs.contains("user_constraint 'uc_dbg'"));
  // The column term, the named parameter and the envelope lowering are
  // each traced.
  CHECK(logs.contains("added 1 col(s)"));
  CHECK(logs.contains("param 'cap' = 35"));
  CHECK(logs.contains("user_constraint 'uc_env'"));
  CHECK(logs.contains("(...) lowered"));
  // One row per constraint for the single (scenario, stage).
  CHECK(logs.contains("1 rows for s1_t1"));
}
