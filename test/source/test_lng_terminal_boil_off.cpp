// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lng_terminal_boil_off.cpp
 * @brief     LngTerminal boil-off handling cost (`boil_off_handling_cost`):
 *            each m³ of LNG lost by `annual_standing_loss` costs its
 *            handling (recondensed or flared at worst), by default the
 *            flare O&M per m³ of LNG
 * @date      Fri Dec 11 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two 10-h stages, demand 100 MW served by `backup` (50 $/MWh); the
 * tank-fed unit `gas` is too dear to run (gcost 1 000 $/MWh), so the
 * tank only boils off.  Tank 900 m³, `annual_standing_loss` 8.76 p.u./yr
 * = 0.001 /h, i.e. 1 % per 10-h block:
 *
 *   block 1  BOG 0.01 · 900  = 9.00 m³  → 891.00 m³
 *   block 2  BOG 0.01 · 891  = 8.91 m³  → 882.09 m³
 *   total    17.91 m³ boiled off
 *
 * Objective = 50 · 100 · 20 = 100 000 $ plus 17.91 m³ × the handling
 * cost.  Hand-computed expectations.
 */
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

// Named namespace: unity batches share one TU, and `solve_obj` is a
// common helper name in the test suite.
namespace test_lng_terminal_boil_off
{
namespace
{

constexpr double bog_volume = 9.0 + 8.91;  // m³ LNG
constexpr double backup_cost = 50.0 * 100.0 * 20.0;  // $

std::string boil_off_json(std::string_view tank_extra,
                          std::string_view objective_mode = "cost")
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1.0e4,
      "scale_objective": 1.0,
      "objective_mode": "{}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}},
                    {{"uid": 2, "first_block": 1, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "lng_boil_off",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 100}}],
    "generator_array": [
      {{"uid": 1, "name": "gas", "bus": 1, "gcost": 1000, "capacity": 30}},
      {{"uid": 2, "name": "backup", "bus": 1, "gcost": 50, "capacity": 100}}
    ],
    "lng_terminal_array": [{{
      "uid": 1, "name": "gnl", "emin": 0, "emax": 1000, "eini": 900,
      "annual_standing_loss": 8.76, "use_state_variable": true,
      "delivery": [0, 0], "delivery_mode": "arrival",
      "generators": [{{"generator": 1, "heat_rate": 1.0}}]{}
    }}]
  }}
}})",
      objective_mode,
      tank_extra);
}

double solve_obj(const std::string& json)
{
  PlanningLP planning_lp(parse_planning_json(json));
  const auto status = planning_lp.resolve();
  REQUIRE(status.has_value());
  return planning_lp.systems()
      .front()
      .front()
      .linear_interface()
      .get_obj_value();
}

}  // namespace
}  // namespace test_lng_terminal_boil_off

TEST_CASE("LngTerminal boil-off handling cost")  // NOLINT
{
  using namespace test_lng_terminal_boil_off;
  SUBCASE("default: the flare O&M, 1.1 $/m³ of LNG")
  {
    CHECK(solve_obj(boil_off_json(""))
          == doctest::Approx(backup_cost + (1.1 * bog_volume)));
    CHECK(solve_obj(boil_off_json(""))
          == doctest::Approx(100'019.701).epsilon(1e-9));
  }

  SUBCASE("0 restores the free boil-off")
  {
    CHECK(solve_obj(boil_off_json(R"(, "boil_off_handling_cost": 0)"))
          == doctest::Approx(backup_cost));
  }

  SUBCASE("explicit cost: objective change = BOG volume × cost")
  {
    const double base =
        solve_obj(boil_off_json(R"(, "boil_off_handling_cost": 0)"));
    const double priced =
        solve_obj(boil_off_json(R"(, "boil_off_handling_cost": 2)"));
    CHECK(priced - base == doctest::Approx(2.0 * bog_volume));
  }

  SUBCASE("unset follows the terminal's flare_cost [$/km³] × regas_factor")
  {
    // flare_cost 5 $/km³ × 0.6 km³/m³ = 3 $/m³ of LNG boiled off.
    CHECK(solve_obj(boil_off_json(R"(, "flare_cost": 5)"))
          == doctest::Approx(backup_cost + (3.0 * bog_volume)));
  }

  SUBCASE("no boil-off, no cost")
  {
    std::string json = boil_off_json(R"(, "boil_off_handling_cost": 7)");
    const std::string from = R"("annual_standing_loss": 8.76)";
    json.replace(json.find(from), from.size(), R"("annual_standing_loss": 0)");
    CHECK(solve_obj(json) == doctest::Approx(backup_cost));
  }

  SUBCASE("money only: no tCO2-eq in the emissions objective")
  {
    // Nothing emits (the backup has no emission data, the tank-fed unit
    // does not run, nothing is vaporized): the BOG handling adds 0.
    CHECK(solve_obj(boil_off_json("", "emissions"))
          == doctest::Approx(0.0).epsilon(1e-9));
  }
}

TEST_CASE(  // NOLINT
    "LngTerminal boil-off: the cost reads the stock at the block start")
{
  using namespace test_lng_terminal_boil_off;
  // Same tank, but the tank unit is cheap (gcost 10 $/MWh < backup 50)
  // and capped at 30 MW: it burns 300 m³ in each stage.  The boil-off
  // term (and its handling cost) reads the stock at the start of each
  // block, before the block's burn:
  //   10·300·2 + 50·70·20 + 1.1 · BOG, with BOG =
  //   0.01·900 = 9 (block 1, stock before the burn), then
  //   0.01·(900 − 9 − 300) = 5.91 (block 2).
  std::string json = boil_off_json("");
  const std::string from = R"("gcost": 1000)";
  json.replace(json.find(from), from.size(), R"("gcost": 10)");
  const double expected =
      (10.0 * 300.0 * 2.0) + (50.0 * 70.0 * 20.0) + (1.1 * (9.0 + 5.91));
  CHECK(solve_obj(json) == doctest::Approx(expected));
}

TEST_CASE("LngTerminal boil-off: off under model_options.lossless")  // NOLINT
{
  using namespace test_lng_terminal_boil_off;
  // The lossless mode removes the boil-off (no fictitious gas loss): no
  // handling cost, and the cheap tank unit burns the full 900 m³ budget
  // it would otherwise share with the BOG.
  const auto lossless = [](std::string json)
  {
    const std::string from = R"("scale_objective": 1.0,)";
    json.replace(json.find(from),
                 from.size(),
                 R"("scale_objective": 1.0, "lossless": true,)");
    return json;
  };
  CHECK(solve_obj(lossless(boil_off_json(R"(, "boil_off_handling_cost": 7)")))
        == doctest::Approx(backup_cost));

  std::string cheap = boil_off_json("");
  const std::string from = R"("gcost": 1000)";
  cheap.replace(cheap.find(from), from.size(), R"("gcost": 10)");
  CHECK(solve_obj(lossless(cheap))
        == doctest::Approx((10.0 * 300.0 * 2.0) + (50.0 * 70.0 * 20.0)));
  // Without it the BOG and its handling stay.
  CHECK(solve_obj(cheap)
        == doctest::Approx((10.0 * 300.0 * 2.0) + (50.0 * 70.0 * 20.0)
                           + (1.1 * (9.0 + 5.91))));
}
