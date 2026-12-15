// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_q_loss_warn_once.cpp
 * @brief     The unrated-line reactive-loss warning is logged once per line
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `ldf_q_loss_segments` needs a finite line rating.  An unrated line used
 * to log "needs a finite rating" once per (stage, block); it is now
 * logged once per line.
 */

#include <cstddef>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"

using namespace gtopt;

namespace
{

// Radial feeder s - b - c, two unrated lines and one rated line (b - d),
// two stages of two blocks each.
constexpr std::string_view unrated_feeder_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "network_model": "lindistflow", "ldf_q_loss_segments": 4
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                    {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2},
                    {"uid": 2, "first_block": 2, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ldf_warn_once",
    "bus_array": [
      {"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0},
      {"uid": 2, "name": "b", "voltage": 10},
      {"uid": 3, "name": "c", "voltage": 10},
      {"uid": 4, "name": "d", "voltage": 10}
    ],
    "generator_array": [
      {"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
       "qmin": -100, "qmax": 100}
    ],
    "demand_array": [
      {"uid": 1, "name": "dc", "bus": 3, "lmax": 1, "power_factor": 0.8},
      {"uid": 2, "name": "dd", "bus": 4, "lmax": 1, "power_factor": 0.8}
    ],
    "line_array": [
      {"uid": 1, "name": "unrated_sb", "bus_a": 1, "bus_b": 2,
       "voltage": 10, "resistance": 1.0, "reactance": 2.0},
      {"uid": 2, "name": "unrated_bc", "bus_a": 2, "bus_b": 3,
       "voltage": 10, "resistance": 1.0, "reactance": 2.0},
      {"uid": 3, "name": "rated_bd", "bus_a": 2, "bus_b": 4,
       "voltage": 10, "resistance": 1.0, "reactance": 2.0,
       "tmax_ab": 5, "tmax_ba": 5}
    ]
  }
})";

[[nodiscard]] std::size_t count_containing(const gtopt::test::LogCapture& logs,
                                           std::string_view a,
                                           std::string_view b)
{
  std::size_t n = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains(a) && m.contains(b)) {
      ++n;
    }
  }
  return n;
}

}  // namespace

TEST_CASE(  // NOLINT
    "LinDistFlow ldf_q_loss_segments: unrated-line warning once per line")
{
  constexpr std::string_view needle =
      "ldf_q_loss_segments needs a finite rating";

  const gtopt::test::LogCapture logs(1024);
  auto planning =
      gtopt::test_json::planning_from_json_strict(unrated_feeder_json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().get_numcols() > 0);

  // Each unrated line warns exactly once over 2 stages x 2 blocks.
  CHECK(count_containing(logs, needle, "'unrated_sb'") == 1);
  CHECK(count_containing(logs, needle, "'unrated_bc'") == 1);
  // The rated line builds its reactive-loss secants: no warning.
  CHECK(count_containing(logs, needle, "'rated_bd'") == 0);
  CHECK(count_containing(logs, needle, "Line '") == 2);
}
