// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_validate_candidate_line_kvl.cpp
 * @brief     validate_planning warns when candidate lines keep the plain
 *            KVL equality (candidate_line_kvl_disjunctive off)
 * @date      2026-12-17
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An unbuilt candidate line under the plain KVL equality ties the angles
 * of its end buses and blocks a parallel existing circuit (García-Cerezo
 * IEEE-118 expansion case: the MIP incumbent served no load).  The
 * warning is report-only.  Helpers carry a `vckvl_` prefix so unity
 * builds do not collide.
 */

#include <algorithm>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/validate_planning.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view vckvl_needle =
    "candidate_line_kvl_disjunctive is unset (default false) with "
    "Kirchhoff on";

/// 3 buses: b1–b2 existing, b1–b2 candidate in parallel, b2–b3 existing.
/// @p options goes inside `model_options`; @p cand_capacity is the
/// JSON `capacity` member of the candidate (empty: unset).
[[nodiscard]] std::string vckvl_case(std::string_view options,
                                     std::string_view cand_capacity = "")
{
  std::string json = R"js({ "options": { "model_options": {
    "use_kirchhoff": true, "use_single_bus": false)js";
  if (!options.empty()) {
    json += ", ";
    json += options;
  }
  json += R"js( } },
  "simulation": {
    "block_array": [ { "uid": 1, "duration": 1 },
                     { "uid": 2, "duration": 1 } ],
    "stage_array": [ { "uid": 1, "first_block": 0, "count_block": 1 },
                     { "uid": 2, "first_block": 1, "count_block": 1 } ],
    "scenario_array": [ { "uid": 1 } ]
  },
  "system": {
    "name": "vckvl",
    "bus_array": [ { "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" },
                   { "uid": 3, "name": "b3" } ],
    "generator_array": [ { "uid": 1, "name": "g1", "bus": 1, "gcost": 10,
                           "capacity": 200 } ],
    "demand_array": [ { "uid": 1, "name": "d3", "bus": 3, "lmax": 80 } ],
    "line_array": [
      { "uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 0.1,
        "tmax_ab": 100, "tmax_ba": 100, "capacity": 100 },
      { "uid": 2, "name": "l12_cand", "bus_a": 1, "bus_b": 2,
        "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100,
        "expcap": 100, "expmod": 1, "annual_capcost": 1000)js";
  if (!cand_capacity.empty()) {
    json += R"js(, "capacity": )js";
    json += cand_capacity;
  }
  json += R"js( },
      { "uid": 3, "name": "l23", "bus_a": 2, "bus_b": 3, "reactance": 0.1,
        "tmax_ab": 100, "tmax_ba": 100, "capacity": 100 } ]
  }
})js";
  return json;
}

}  // namespace

TEST_CASE(  // NOLINT
    "validate_planning - candidate line under plain KVL warns")
{
  test::LogCapture logs;
  const auto r = validate_planning_bytes(vckvl_case(""));
  CHECK(r.ok());
  CHECK(logs.contains(vckvl_needle));
  CHECK(logs.contains("1 candidate line(s)"));
  CHECK(logs.contains("'l12_cand'"));
  CHECK(logs.contains("candidate_line_kvl_disjunctive = true"));
  // Only the candidate is named: the existing circuits are not.
  const auto it = std::ranges::find_if(r.warnings,
                                       [](const std::string& w)
                                       { return w.contains(vckvl_needle); });
  REQUIRE(it != r.warnings.end());
  CHECK_FALSE(it->contains("'l12'"));
  CHECK_FALSE(it->contains("'l23'"));

  SUBCASE("zero installed capacity in one stage warns")
  {
    logs.clear();
    (void)validate_planning_bytes(vckvl_case("", "[0, 100]"));
    CHECK(logs.contains(vckvl_needle));
  }
}

TEST_CASE(  // NOLINT
    "validate_planning - candidate line KVL warning absent when not needed")
{
  SUBCASE("explicit false: a deliberate choice")
  {
    test::LogCapture logs;
    (void)validate_planning_bytes(
        vckvl_case(R"js("candidate_line_kvl_disjunctive": false)js"));
    CHECK_FALSE(logs.contains(vckvl_needle));
  }
  SUBCASE("disjunctive KVL on")
  {
    test::LogCapture logs;
    (void)validate_planning_bytes(
        vckvl_case(R"js("candidate_line_kvl_disjunctive": true)js"));
    CHECK_FALSE(logs.contains(vckvl_needle));
  }
  SUBCASE("single bus")
  {
    test::LogCapture logs;
    std::string json = vckvl_case("");
    const std::string from = R"js("use_single_bus": false)js";
    json.replace(json.find(from), from.size(), R"js("use_single_bus": true)js");
    (void)validate_planning_bytes(json);
    CHECK_FALSE(logs.contains(vckvl_needle));
  }
  SUBCASE("transport model (no Kirchhoff)")
  {
    test::LogCapture logs;
    std::string json = vckvl_case("");
    const std::string from = R"js("use_kirchhoff": true)js";
    json.replace(json.find(from), from.size(), R"js("use_kirchhoff": false)js");
    (void)validate_planning_bytes(json);
    CHECK_FALSE(logs.contains(vckvl_needle));
  }
  SUBCASE("expandable line with installed capacity in every stage")
  {
    test::LogCapture logs;
    (void)validate_planning_bytes(vckvl_case("", "[50, 100]"));
    CHECK_FALSE(logs.contains(vckvl_needle));
  }
}
