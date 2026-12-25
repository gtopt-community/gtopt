// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_battery_charge_source.cpp
 * @brief     Battery.charge_source: charge ≤ output of a co-located plant
 * @date      2026-12-19
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Toy system (single bus, two 1 h blocks, scale_objective 1):
 *
 *   pv   : pmax 10, gcost 0            (the co-located plant)
 *   cheap: pmax [[100, 0]], gcost 1    (block 1 only)
 *   exp  : pmax 100, gcost 100
 *   bat  : 50 MW / 100 MWh, η = 1, no standing loss, eini 0
 *   demand 10, 50
 *
 *   free charging   : pv serves b1's demand, b1 charge 40 from `cheap`,
 *                     b2 pv 10 + discharge 40
 *                     → cost 40·1 = 40
 *   charge_source pv: b1 charge ≤ pv = 10 (`cheap` 10 serves b1's
 *                     demand), b2 pv 10 + discharge 10 + `exp` 30
 *                     → cost 10·1 + 30·100 = 3010
 *
 * The plant keeps its bus (no internal bus, unlike source_generator).
 */

#include <algorithm>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/battery_charge_source.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

std::string charge_source_case(std::string_view battery_extra,
                               std::string_view options_extra = {})
{
  return std::string {R"json({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": true,
        "scale_objective": 1,
        "demand_fail_cost": 10000)json"}
  + std::string {options_extra} + R"json(
      }
    },
    "simulation": {
      "block_array": [ { "uid": 1, "duration": 1 },
                       { "uid": 2, "duration": 1 } ],
      "stage_array": [ { "uid": 1, "first_block": 0, "count_block": 2,
                         "chronological": true } ],
      "scenario_array": [ { "uid": 1, "probability_factor": 1 } ]
    },
    "system": {
      "name": "charge_source_test",
      "bus_array": [ { "uid": 1, "name": "b1" } ],
      "generator_array": [
        { "uid": 1, "name": "pv", "bus": "b1", "pmax": 10, "gcost": 0,
          "capacity": 10 },
        { "uid": 2, "name": "cheap", "bus": "b1", "pmax": [[100, 0]],
          "gcost": 1, "capacity": 100 },
        { "uid": 3, "name": "exp", "bus": "b1", "pmax": 100, "gcost": 100,
          "capacity": 100 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d1", "bus": "b1", "lmax": [[10, 50]] }
      ],
      "battery_array": [
        { "uid": 1, "name": "bat", "bus": "b1", "emin": 0, "emax": 100,
          "eini": 0, "capacity": 100, "pmax_charge": 50,
          "pmax_discharge": 50, "input_efficiency": 1,
          "output_efficiency": 1, "annual_standing_loss": 0,
          "use_state_variable": false, "daily_cycle": false)json"
      + std::string {battery_extra} + R"json( }
      ]
    }
  })json";
}

struct ChargeSolved
{
  double obj {0.0};
  std::size_t rows {0};
};

ChargeSolved solve_charge_case(std::string_view battery_extra,
                               std::string_view options_extra = {})
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      charge_source_case(battery_extra, options_extra));
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  const auto& sys_lp = planning_lp.systems().front().front();
  ChargeSolved out {.obj = sys_lp.linear_interface().get_obj_value_raw()};
  for (const auto& bat : sys_lp.elements<BatteryLP>()) {
    for (const auto& [key, rows] : bat.charge_source_rows()) {
      out.rows += rows.size();
    }
  }
  return out;
}

bool has_charge_source_error(const ValidationResult& r)
{
  return std::ranges::any_of(r.errors,
                             [](const std::string& e)
                             { return e.contains("charge_source"); });
}

}  // namespace

TEST_CASE("Battery.charge_source — JSON round-trip")  // NOLINT
{
  constexpr std::string_view input =
      R"({"uid": 1, "name": "bat", "bus": "b1", "charge_source": "pv"})";
  const auto b = daw::json::from_json<Battery>(input, StrictParsePolicy);
  REQUIRE(b.charge_source.has_value());
  CHECK(std::get<Name>(b.charge_source.value_or(SingleId {Uid {0}})) == "pv");
  CHECK_FALSE(b.source_generator.has_value());
  const auto emitted = daw::json::to_json(b);
  CHECK(emitted.contains("\"charge_source\""));
  const auto b2 = daw::json::from_json<Battery>(emitted, StrictParsePolicy);
  CHECK(b2.charge_source == b.charge_source);

  constexpr std::string_view by_uid =
      R"({"uid": 1, "name": "bat", "charge_source": 7})";
  const auto b3 = daw::json::from_json<Battery>(by_uid, StrictParsePolicy);
  CHECK(std::get<Uid>(b3.charge_source.value_or(SingleId {Name {}}))
        == Uid {7});
}

TEST_CASE("Battery.charge_source — free charging baseline")  // NOLINT
{
  const auto s = solve_charge_case("");
  CHECK(s.obj == doctest::Approx(40.0));
  CHECK(s.rows == 0);
}

TEST_CASE("Battery.charge_source — charge capped by the plant output")
{
  const auto s = solve_charge_case(R"(, "charge_source": "pv")");
  CHECK(s.obj == doctest::Approx(3010.0));
  CHECK(s.rows == 2);  // one row per block
}

TEST_CASE("Battery.charge_source — reference by uid")  // NOLINT
{
  const auto s = solve_charge_case(R"(, "charge_source": 1)");
  CHECK(s.obj == doctest::Approx(3010.0));
  CHECK(s.rows == 2);
}

TEST_CASE("Battery.charge_source — lossless signed flow keeps the cap")
{
  // Under model_options.lossless the charge column is folded into the
  // signed discharge flow; the row is rewritten on it, so the cap holds.
  const auto s =
      solve_charge_case(R"(, "charge_source": "pv")", R"(, "lossless": true)");
  CHECK(s.obj == doctest::Approx(3010.0));
}

TEST_CASE("Battery.charge_source — found by find_charge_sources")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      charge_source_case(R"(, "charge_source": "pv")"));
  const auto& sys = planning.system;
  REQUIRE(sys.battery_array.size() == 1);
  const auto sources = find_charge_sources(sys, sys.battery_array.front());
  REQUIRE(sources.size() == 1);
  CHECK(sources.front().generator == "pv");
  CHECK_FALSE(sources.front().blocks.has_value());
}

TEST_CASE("Battery.charge_source — validation")  // NOLINT
{
  SUBCASE("unknown generator is an error")
  {
    auto planning = gtopt::test_json::planning_from_json_strict(
        charge_source_case(R"(, "charge_source": "nope")"));
    const auto result = validate_planning(planning);
    CHECK(has_charge_source_error(result));
  }
  SUBCASE("flow_mode = single rejects it")
  {
    auto planning =
        gtopt::test_json::planning_from_json_strict(charge_source_case(
            R"(, "charge_source": "pv", "flow_mode": "single")"));
    const auto result = validate_planning(planning);
    CHECK(has_charge_source_error(result));
  }
  SUBCASE("a valid reference passes")
  {
    auto planning = gtopt::test_json::planning_from_json_strict(
        charge_source_case(R"(, "charge_source": "pv")"));
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_charge_source_error(result));
  }
}
