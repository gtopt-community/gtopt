// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_gas_slp_mip.cpp
 * @brief     The gas SLP must re-decide the commitment of a MIP
 *
 * One pipe S -> T with K = 1, S at 70 bar and T at least sqrt(4500) bar:
 * the exact Weymouth limit is f = sqrt((4900 - 4500) / 1) = 20.  The secant
 * row at f0 allows f <= 400 / |f0|, so the first pass at f0 = 2 allows the
 * 200 of `fmax`.  One hour, 100 MW of load:
 *   g1  gas unit at T, 1 unit of gas per MWh at 1 $, start-up 5 000 $;
 *   g2  100 $/MWh.
 */

#include <format>
#include <string>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// The case with a firm gas load `city` at T (no load when 0).
[[nodiscard]] Planning gas_slp_mip_case(int city, int passes)
{
  return solver_test::with_mip_solver(parse_planning_json(std::format(
      R"js({{
  "options": {{
    "annual_discount_rate": 0.0,
    "gas_options": {{ "slp_iterations": {} }},
    "model_options": {{ "use_single_bus": true, "scale_objective": 1,
                        "demand_fail_cost": 1000 }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }} ],
    "stage_array": [ {{ "uid": 1, "first_block": 0, "count_block": 1,
                       "chronological": true }} ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "gas_slp_mip",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 100 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 0, "pmax": 100,
         "capacity": 100 }},
      {{ "uid": 2, "name": "g2", "bus": 1, "gcost": 100, "capacity": 500 }}
    ],
    "commitment_array": [ {{ "uid": 1, "name": "uc", "generator": "g1",
                             "pmin": 1, "startup_cost": 5000,
                             "initial_status": 0 }} ],
    "gas_node_array": [
      {{ "uid": 1, "name": "S", "pmin": 70, "pmax": 70 }},
      {{ "uid": 2, "name": "T", "pmin": 67.08203932499369, "pmax": 100 }}
    ],
    "gas_supply_array": [ {{ "uid": 1, "name": "sup", "gas_node": "S",
                             "fmax": 1000, "cost": 1 }} ],
    "gas_demand_array": [ {{ "uid": 1, "name": "city", "gas_node": "T",
                             "load": {}, "fail_cost": 10000 }} ],
    "gas_pipe_array": [ {{ "uid": 1, "name": "p", "gas_node_a": "S",
                           "gas_node_b": "T", "weymouth_k": 1, "fmax": 200,
                           "weymouth_mode": "linearized",
                           "reference_flow": 2 }} ],
    "gas_turbine_array": [ {{ "uid": 1, "name": "gt", "generator": "g1",
                              "gas_node": "T", "heat_rate": 1 }} ]
  }}
}})js",
      passes,
      city)));
}

}  // namespace

TEST_CASE("Gas SLP on a MIP re-decides the commitment")  // NOLINT
{
  // Firm gas load 16.  First pass: g1 runs at 100 MW, 5 000 + 116 =
  // 5 116 $.  At the real limit only 4 units are left for g1:
  //   on:  5 000 + 20 + 96 x 100 = 14 620 $;
  //   off: 16 + 100 x 100        = 10 016 $.
  // At the flow of the "off" plan (f0 = 16, limit 25) g1 would get 9 units
  // and save 9 x 99 $, less than its start: the plan is confirmed.
  // The SLP used to keep g1 on and report 14 620 $ as optimal.
  {
    PlanningLP first(gas_slp_mip_case(16, 0));
    REQUIRE(first.resolve().has_value());
    CHECK(first.systems().front().front().linear_interface().get_obj_value()
          == doctest::Approx(5116.0));
  }
  PlanningLP plp(gas_slp_mip_case(16, 100));
  REQUIRE(plp.resolve().has_value());
  CHECK(plp.systems().front().front().linear_interface().get_obj_value()
        == doctest::Approx(10016.0));
}

TEST_CASE("Gas SLP on a MIP without a fixed point is not optimal")  // NOLINT
{
  // No firm gas load.  At f0 = 20 g1 is not worth its start (20 x 99 $), but
  // with g1 off the pipe is empty, f0 falls to its floor and the row allows
  // 200 again: g1 comes back.  No plan confirms its own flows, so the last
  // dispatch is kept and must not be reported as optimal.
  auto planning = gas_slp_mip_case(0, 40);
  const auto dir = gtopt::test::unique_test_dir("gas_slp_mip");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  const auto res = plp.resolve();
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().message.contains("did not settle"));
  CHECK(plp.systems().front().front().linear_interface().has_usable_solution());
  // and `solution.csv` says so
  plp.write_out();
  const auto csv = read_csv_strings_file(dir / "solution.csv");
  REQUIRE(csv.has_value());
  REQUIRE(csv->rows.size() == 1);
  CHECK(csv->at(0, "status_name") == "limit_polished");
}
