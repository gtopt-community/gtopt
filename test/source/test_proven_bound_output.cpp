// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_proven_bound_output.cpp
 * @brief     A monolithic run publishes its proven bound and gap
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_options.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// One bus, one hour, demand 60 MW.  g1 (50 $/MWh) needs a commitment of
/// 100 $; g2 costs 200 $/MWh.  Optimum: 100 + 60 * 50 = 3100 $.
constexpr std::string_view pbo_case = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "output_compression": "uncompressed",
    "model_options": {
      "use_single_bus": true, "scale_objective": 1000,
      "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1,
                     "chronological": true}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "proven_bound",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 50, "pmax": 100,
       "capacity": 100},
      {"uid": 2, "name": "g2", "bus": 1, "gcost": 200, "pmax": 100,
       "capacity": 100}
    ],
    "commitment_array": [
      {"uid": 1, "name": "g1_uc", "generator": 1, "pmin": 30,
       "startup_cost": 100, "initial_status": 0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 60}]
  }
})";

}  // namespace

TEST_CASE("solution.csv and solver_status.json publish the proven bound")
// NOLINT
{
  const auto solver = solver_test::first_mip_solver();
  if (solver.empty()) {
    MESSAGE("No MIP-capable solver plugin available: skipping");
    return;
  }
  CAPTURE(solver);
  const auto dir = gtopt::test::unique_test_dir("proven_bound");
  auto planning = test_json::planning_from_json(pbo_case);
  planning.options.output_directory = dir.string();
  planning.options.lp_matrix_options.solver_name = solver;

  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve(SolverOptions {}).has_value());
  plp.write_out();

  const auto csv = read_csv_strings_file(dir / "solution.csv");
  REQUIRE(csv.has_value());
  REQUIRE(csv->rows.size() == 1);
  const double obj = std::stod(csv->at(0, "obj_value"));
  CHECK(obj == doctest::Approx(3100.0));
  REQUIRE_FALSE(csv->at(0, "best_bound").empty());
  const double bound = std::stod(csv->at(0, "best_bound"));
  // Physical units: the objective scale (1000) does not show.
  CHECK(bound <= obj * (1.0 + 1e-9));
  CHECK(bound >= 3000.0);
  const double gap_abs = std::stod(csv->at(0, "bound_gap_abs"));
  CHECK(gap_abs == doctest::Approx(obj - bound).scale(obj));
  CHECK(std::stod(csv->at(0, "bound_gap"))
        == doctest::Approx(gap_abs / std::abs(obj)).scale(1.0));
  CHECK_FALSE(csv->at(0, "bound_kind").empty());

  std::ifstream in(dir / "solver_status.json");
  REQUIRE(in.good());
  std::ostringstream text;
  text << in.rdbuf();
  const auto status = text.str();
  CAPTURE(status);
  CHECK(status.contains("\"solve_bounds\""));
  CHECK(status.contains("\"best_bound\""));
  CHECK(status.contains("\"gap_abs\""));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
