// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_plant_ramp.cpp
 * @brief     Plant ramp_up / ramp_down rows on the Σ of member generation
 * @date      2026-12-19
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Toy system (single bus, scale_objective 1, no discount):
 *
 *   U1, U2: plant members, pmax 100 each, gcost 10
 *   G3    : outside the plant, pmax 300, gcost 100 (or cheap, see cases)
 *
 * The plant ramp limits Σ(U1 + U2) between consecutive blocks by
 * ramp·Δ_b.  Each case derives the optimum by hand.
 */

#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_plant.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/plant_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

struct RampCase
{
  std::string blocks {};  ///< block_array body
  std::string stages {};  ///< stage_array body
  std::string u1_extra {};  ///< extra U1 fields (",\"initial_generation\":10")
  std::string g3 {};  ///< full G3 generator object
  std::string lmax {};  ///< demand lmax matrix
  std::string plant {};  ///< extra plant fields
};

std::string ramp_case_json(const RampCase& c)
{
  return std::string {R"json({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": true,
        "scale_objective": 1,
        "demand_fail_cost": 10000
      }
    },
    "simulation": {
      "block_array": [)json"}
  + c.blocks + R"json(],
      "stage_array": [)json"
      + c.stages + R"json(],
      "scenario_array": [ { "uid": 1, "probability_factor": 1 } ]
    },
    "system": {
      "name": "plant_ramp_test",
      "bus_array": [ { "uid": 1, "name": "b1" } ],
      "generator_array": [
        { "uid": 1, "name": "U1", "bus": "b1", "pmax": 100, "gcost": 10,
          "capacity": 100)json"
      + c.u1_extra + R"json( },
        { "uid": 2, "name": "U2", "bus": "b1", "pmax": 100, "gcost": 10,
          "capacity": 100 },
        )json"
      + c.g3 + R"json(
      ],
      "demand_array": [
        { "uid": 1, "name": "d1", "bus": "b1", "lmax": )json"
      + c.lmax + R"json( }
      ],
      "plant_array": [
        { "uid": 1, "name": "PLANT", "generator_names": ["U1", "U2"])json"
      + c.plant + R"json( }
      ]
    }
  })json";
}

constexpr std::string_view three_blocks_1h =
    R"({ "uid": 1, "duration": 1 }, { "uid": 2, "duration": 1 },
       { "uid": 3, "duration": 1 })";
constexpr std::string_view one_stage_chrono =
    R"({ "uid": 1, "first_block": 0, "count_block": 3,
         "chronological": true })";
constexpr std::string_view g3_expensive =
    R"({ "uid": 3, "name": "G3", "bus": "b1", "pmax": 300, "gcost": 100,
         "capacity": 300 })";

struct PlantRampSolved
{
  double obj {0.0};
  std::size_t up_rows {0};
  std::size_t dn_rows {0};
  std::size_t stage_count {0};
};

PlantRampSolved solve_ramp_case(const RampCase& c)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(ramp_case_json(c));
  PlanningLP planning_lp(std::move(planning));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  const auto& sys_lp = planning_lp.systems().front().front();
  const auto& plants = sys_lp.elements<PlantLP>();
  REQUIRE(plants.size() == 1);
  PlantRampSolved out {.obj = sys_lp.linear_interface().get_obj_value_raw()};
  for (const auto& [key, rows] : plants.front().ramp_up_rows()) {
    out.up_rows += rows.size();
  }
  for (const auto& [key, rows] : plants.front().ramp_down_rows()) {
    out.dn_rows += rows.size();
  }
  out.stage_count = plants.front().ramp_up_rows().size();
  return out;
}

}  // namespace

TEST_CASE("Plant ramp — JSON round-trip of ramp_up / ramp_down")  // NOLINT
{
  constexpr std::string_view input = R"({
    "uid": 7, "name": "ANGOSTURA",
    "generator_names": ["U1", "U2", "U3"],
    "ramp_up": 330, "ramp_down": [[60, 0, 60]]
  })";
  const auto p = daw::json::from_json<Plant>(input, StrictParsePolicy);
  CHECK(p.ramp_up.has_value());
  CHECK(p.ramp_down.has_value());
  CHECK_FALSE(p.pmax.has_value());

  const auto emitted = daw::json::to_json(p);
  const auto p2 = daw::json::from_json<Plant>(emitted, StrictParsePolicy);
  CHECK(p2.ramp_up.has_value());
  CHECK(p2.ramp_down.has_value());
  CHECK(emitted.contains("\"ramp_up\""));
  CHECK(emitted.contains("\"ramp_down\""));

  const Plant empty;
  CHECK_FALSE(empty.ramp_up.has_value());
  CHECK_FALSE(empty.ramp_down.has_value());
}

TEST_CASE("Plant ramp — no ramp: plant serves the whole demand")  // NOLINT
{
  // Demand 20, 120, 120; the plant (10 $/MWh) covers all of it.
  const auto s = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 120, 120]]",
  });
  CHECK(s.obj == doctest::Approx(260.0 * 10.0));
  CHECK(s.up_rows == 0);
  CHECK(s.dn_rows == 0);
}

TEST_CASE("Plant ramp — ramp_up binds on the member sum")  // NOLINT
{
  // ramp_up 30 MW/h, Δ = 1 h, no initial_generation: no first-block row.
  //   b1: Σ = 20;  b2: Σ ≤ 50 → G3 70;  b3: Σ ≤ 80 → G3 40
  //   cost = (20 + 50 + 80)·10 + (70 + 40)·100 = 1500 + 11000 = 12500
  // Each unit alone could ramp 100: the limit is on the SUM.
  const auto s = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 120, 120]]",
      .plant = R"(, "ramp_up": 30)",
  });
  CHECK(s.obj == doctest::Approx(12500.0));
  CHECK(s.up_rows == 2);  // blocks 2 and 3
  CHECK(s.dn_rows == 0);
}

TEST_CASE("Plant ramp — block duration scales the limit")  // NOLINT
{
  // Same ramp 30 MW/h on 2 h blocks: 60 MW per step.
  //   b1: 20;  b2: ≤ 80 → G3 40;  b3: 120 (≤ 140)
  //   cost = 2·[(20 + 80 + 120)·10 + 40·100] = 2·(2200 + 4000) = 12400
  const auto s = solve_ramp_case({
      .blocks = R"({ "uid": 1, "duration": 2 }, { "uid": 2, "duration": 2 },
                   { "uid": 3, "duration": 2 })",
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 120, 120]]",
      .plant = R"(, "ramp_up": 30)",
  });
  CHECK(s.obj == doctest::Approx(12400.0));
  CHECK(s.up_rows == 2);
}

TEST_CASE("Plant ramp — first block uses the members' initial_generation")
{
  // U1 starts at 10 MW: b1 Σ ≤ 40, b2 ≤ 70, b3 ≤ 100 (demand 100 each).
  //   cost = (40 + 70 + 100)·10 + (60 + 30)·100 = 2100 + 9000 = 11100
  const auto s = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .u1_extra = R"(, "initial_generation": 10)",
      .g3 = std::string {g3_expensive},
      .lmax = "[[100, 100, 100]]",
      .plant = R"(, "ramp_up": 30)",
  });
  CHECK(s.obj == doctest::Approx(11100.0));
  CHECK(s.up_rows == 3);  // the first block has a row too
}

TEST_CASE("Plant ramp — ramp_down keeps the plant up")  // NOLINT
{
  // Cheap G3 (5 $/MWh) available from block 2 only; demand 120 flat.
  // No ramp: b1 plant 120, b2/b3 G3 100 + plant 20 → 1200 + 1400 = 2600.
  // ramp_down 30: plant ≥ 90 at b2, ≥ 60 at b3:
  //   cost = (120 + 90 + 60)·10 + (30 + 60)·5 = 2700 + 450 = 3150
  constexpr std::string_view g3_cheap_late =
      R"({ "uid": 3, "name": "G3", "bus": "b1", "pmax": [[0, 100, 100]],
           "gcost": 5, "capacity": 100 })";
  const auto free = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_cheap_late},
      .lmax = "[[120, 120, 120]]",
  });
  CHECK(free.obj == doctest::Approx(2600.0));
  const auto s = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_cheap_late},
      .lmax = "[[120, 120, 120]]",
      .plant = R"(, "ramp_down": 30)",
  });
  CHECK(s.obj == doctest::Approx(3150.0));
  CHECK(s.up_rows == 0);
  CHECK(s.dn_rows == 2);
}

TEST_CASE("Plant ramp — per-block schedule (0 = frozen output)")  // NOLINT
{
  // ramp_up [[30, 0, 30]]: no rise at b2.
  //   b1: 20;  b2: ≤ 20 → G3 100;  b3: ≤ 50 → G3 70
  //   cost = (20 + 20 + 50)·10 + 170·100 = 900 + 17000 = 17900
  const auto s = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 120, 120]]",
      .plant = R"(, "ramp_up": [[30, 0, 30]])",
  });
  CHECK(s.obj == doctest::Approx(17900.0));
}

TEST_CASE("Plant ramp — previous stage's last block in the same phase")
{
  // Two stages of two 1 h blocks; demand 20, 20 | 120, 120; ramp_up 30.
  // Stage 2 block 1 ramps from stage 1's last block (20 MW):
  //   s2b1 ≤ 50 → G3 70;  s2b2 ≤ 80 → G3 40
  //   cost = (20 + 20 + 50 + 80)·10 + 110·100 = 1700 + 11000 = 12700
  // (unlinked, s2b1 could jump to 120 and the cost would drop).
  const auto s = solve_ramp_case({
      .blocks = R"({ "uid": 1, "duration": 1 }, { "uid": 2, "duration": 1 },
                   { "uid": 3, "duration": 1 }, { "uid": 4, "duration": 1 })",
      .stages = R"({ "uid": 1, "first_block": 0, "count_block": 2,
                     "chronological": true },
                   { "uid": 2, "first_block": 2, "count_block": 2,
                     "chronological": true })",
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 20], [120, 120]]",
      .plant = R"(, "ramp_up": 30)",
  });
  CHECK(s.obj == doctest::Approx(12700.0));
  CHECK(s.up_rows == 3);  // s1b2, s2b1 (linked), s2b2
  CHECK(s.stage_count == 2);
}

TEST_CASE("Plant ramp — non-chronological stage emits no ramp rows")
{
  const auto s = solve_ramp_case({
      .blocks = std::string {three_blocks_1h},
      .stages = R"({ "uid": 1, "first_block": 0, "count_block": 3,
                     "chronological": false })",
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 120, 120]]",
      .plant = R"(, "ramp_up": 30, "ramp_down": 30)",
  });
  CHECK(s.obj == doctest::Approx(2600.0));
  CHECK(s.up_rows == 0);
  CHECK(s.dn_rows == 0);
}

TEST_CASE("Plant ramp — single-member plant is allowed")  // NOLINT
{
  // Only U1 in the plant; U2 is free: ramp_up 30 on U1 alone changes
  // nothing because U2 covers the jump (both cost 10).
  auto c = RampCase {
      .blocks = std::string {three_blocks_1h},
      .stages = std::string {one_stage_chrono},
      .g3 = std::string {g3_expensive},
      .lmax = "[[20, 120, 120]]",
      .plant = R"(, "ramp_up": 30)",
  };
  auto json = ramp_case_json(c);
  const std::string two = R"("generator_names": ["U1", "U2"])";
  const auto pos = json.find(two);
  REQUIRE(pos != std::string::npos);
  json.replace(pos, two.size(), R"("generator_names": ["U1"])");
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  const auto& sys_lp = planning_lp.systems().front().front();
  CHECK(sys_lp.linear_interface().get_obj_value_raw()
        == doctest::Approx(2600.0));
  CHECK_FALSE(sys_lp.elements<PlantLP>().front().ramp_up_rows().empty());
}
