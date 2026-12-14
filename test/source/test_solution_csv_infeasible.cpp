// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solution_csv_infeasible.cpp
 * @brief     An infeasible monolithic solve writes status 1 / infeasible
 *            and obj_value NaN to solution.csv
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solution_csv.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// One bus: the generator must run at >= 100 MW, the demand takes at most
/// 50 MW, and nothing absorbs the surplus: primal infeasible.
constexpr auto sci_infeasible_json = R"(
  {
    "options": {
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": true,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "sci_infeasible",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0,
         "pmin": 100.0, "pmax": 200.0, "capacity": 200.0}
      ],
      "demand_array": [
        {"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}
      ]
    }
  }
)";

}  // namespace

TEST_CASE(  // NOLINT
    "solution.csv: infeasible monolithic solve reports infeasible + NaN")
{
  const auto out_dir = gtopt::test::unique_test_dir("sci_infeasible");
  auto planning = test_json::planning_from_json(sci_infeasible_json);
  planning.options.output_directory = out_dir.string();

  PlanningLP plp(std::move(planning));
  CHECK_FALSE(plp.resolve().has_value());
  plp.write_out();

  std::ifstream csv(out_dir / "solution.csv");
  REQUIRE(csv.good());
  std::string header;
  std::string row;
  REQUIRE(std::getline(csv, header));
  REQUIRE(std::getline(csv, row));
  CAPTURE(row);
  // scene, phase, status, status_name, obj_value, ...: was
  // "-1,unknown,<number>" before.
  CHECK(row.contains(",1,infeasible,nan,"));

  std::error_code ec;
  std::filesystem::remove_all(out_dir, ec);
}

TEST_CASE("solution.csv cells: a NaN objective is written as nan")  // NOLINT
{
  SolutionRow row {};
  row.status = solution_status_infeasible;
  row.obj_value = std::numeric_limits<double>::quiet_NaN();
  const auto cells = solution_csv_cells(row);
  REQUIRE(cells.size() >= 5);
  CHECK(cells[2] == "1");
  CHECK(cells[3] == "infeasible");
  CHECK(cells[4] == "nan");
  CHECK(solution_status_name(solution_status_unbounded) == "unbounded");
}
