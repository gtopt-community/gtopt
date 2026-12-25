// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_ac_islands.cpp
 * @brief     LinDistFlow AC check on two radial islands, each with its own
 *            reference bus (#910)
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression (#910): the AC check runs one power flow from one slack, so
 * on a case with several disconnected feeders it reached one island; the
 * others had NaN voltages, and `ldf_ac_check = slp` fed them into the LP
 * rows (an "LP_VALIDATION NaN rhs" re-solve that still exited 0).  Now
 * `slp` refuses such a case with a clear error and `report` counts the
 * unchecked buses.  Two copies of the feeder of
 * test_lindistflow_ac_check.cpp: s1 → b1 and s2 → b2, no line between.
 */

#include <expected>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/error.hpp>
#include <gtopt/lindistflow_ac.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace ldf_ac_islands_test
{

/// @p joined: a line s1 – s2 joins the two feeders into one island (then
/// s2 carries no second reference).
std::string islands_json(std::string_view mode, bool joined)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ldf_ac_check": "{}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_ac_islands",
    "bus_array": [
      {{"uid": 1, "name": "s1", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b1", "voltage": 10}},
      {{"uid": 3, "name": "s2", "voltage": 10{}}},
      {{"uid": 4, "name": "b2", "voltage": 10}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src1", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "src2", "bus": 3, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 2, "lmax": 1, "power_factor": 0.8}},
      {{"uid": 2, "name": "d2", "bus": 4, "lmax": 1, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}},
      {{"uid": 2, "name": "l2", "bus_a": 3, "bus_b": 4, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}}{}
    ]
  }}
}})",
      mode,
      joined ? "" : R"(, "reference_theta": 0)",
      joined ? R"(,
      {"uid": 3, "name": "l12", "bus_a": 1, "bus_b": 3, "voltage": 10,
        "resistance": 0.1, "reactance": 0.2})"
             : "");
}

struct IslandsRun
{
  std::expected<LdfAcStats, Error> stats;
};

IslandsRun islands_run(std::string_view mode, bool joined)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(islands_json(mode, joined));
  const auto dir = gtopt::test::unique_test_dir("ldf_ac_islands");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  return {.stats = ldf_ac_refine(system_lp, SolverOptions {})};
}

}  // namespace ldf_ac_islands_test
}  // namespace

TEST_CASE("LinDistFlow AC check: two radial islands")  // NOLINT
{
  using namespace ldf_ac_islands_test;

  SUBCASE("slp refuses buses off the slack's island (never rc 0)")
  {
    const auto r = islands_run("slp", /*joined=*/false);
    REQUIRE_FALSE(r.stats.has_value());
    CHECK(r.stats.error().code == ErrorCode::InvalidInput);
    const auto& msg = r.stats.error().message;
    CHECK(msg.contains("not connected to the AC slack bus 's1'"));
    CHECK(msg.contains("2 LinDistFlow bus(es)"));
    CHECK(msg.contains("#910"));
  }

  SUBCASE("report checks the slack's island and counts the others")
  {
    const auto r = islands_run("report", /*joined=*/false);
    REQUIRE(r.stats.has_value());
    CHECK(r.stats->blocks == 1);
    CHECK(r.stats->unreached_buses == 2);
  }

  SUBCASE("one island: slp runs, nothing unreached")
  {
    const auto r = islands_run("slp", /*joined=*/true);
    REQUIRE(r.stats.has_value());
    CHECK(r.stats->unreached_buses == 0);
    CHECK(r.stats->blocks == 1);
  }
}
