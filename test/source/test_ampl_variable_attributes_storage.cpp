// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ampl_variable_attributes_storage.cpp
 * @brief     register_ampl_variable_attributes reads a table with static
 * storage
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The catalogue was a `std::initializer_list` of pairs holding nested
 * `std::initializer_list`s: the inner backing arrays died at the end of
 * the initialisation, so the registration loop read dead stack (ASan
 * stack-use-after-scope on every LP build).  The rows now live in a
 * `static constexpr` array.  Under ASan this test fails on the old code;
 * without ASan it pins that the first and the last attribute of the
 * widest rows, and no empty name, reach the catalogue.
 */

#include <algorithm>

#include <doctest/doctest.h>
#include <gtopt/ampl_dispatch_registry.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>

using namespace gtopt;

TEST_CASE(  // NOLINT
    "register_ampl_variable_attributes registers every catalogued row")
{
  Simulation simulation;
  simulation.block_array = {{.uid = Uid {1}, .duration = 1.0}};
  simulation.stage_array = {{
      .uid = Uid {1},
      .first_block = 0,
      .count_block = 1,
  }};
  simulation.scenario_array = {{.uid = Uid {1}}};
  const PlanningOptionsLP options {PlanningOptions {}};
  SimulationLP sim {simulation, options};

  register_ampl_variable_attributes(sim);

  // the widest row (12) and the multi-line row, first and last entries
  CHECK(sim.is_ampl_variable_attribute("battery", "energy"));
  CHECK(sim.is_ampl_variable_attribute("battery", "expmod"));
  CHECK(sim.is_ampl_variable_attribute("carrier_process", "activity"));
  CHECK(sim.is_ampl_variable_attribute("carrier_process", "activity_8"));
  CHECK(sim.is_ampl_variable_attribute("carrier_process", "expmod"));
  CHECK(sim.is_ampl_variable_attribute("allowance_pool", "auction"));
  CHECK(sim.is_ampl_variable_attribute("waterway", "flow"));
  CHECK_FALSE(sim.is_ampl_variable_attribute("bus", "flow"));
  // the LinDistFlow squared voltage and the reactive generation
  CHECK(sim.is_ampl_variable_attribute("bus", "vsq"));
  CHECK(sim.is_ampl_variable_attribute("generator", "qgen"));

  const auto& all = sim.ampl_variable_attributes();
  // the rows of the table, no duplicates (160 since the LNG work added a
  // row for the gas_node attachment, bfb873797; 161 with the rerouted
  // cargo share `lng_terminal.diversion`; 164 with the reliability
  // indices `reliability_zone.eens/saidi/saifi`; the gas-side
  // `lng_terminal.flare` replaced the liquid `drain`; 168 with
  // `flowgate.flow/slack_pos/slack_neg` and `fuel_group.offtake`)
  CHECK(all.size() == 168);
  CHECK(sim.is_ampl_variable_attribute("flowgate", "flow"));
  CHECK(sim.is_ampl_variable_attribute("fuel_group", "offtake"));
  CHECK(sim.is_ampl_variable_attribute("lng_terminal", "diversion"));
  CHECK(sim.is_ampl_variable_attribute("reliability_zone", "saidi"));
  CHECK(std::ranges::none_of(
      all, [](const auto& key) { return key.attribute.empty(); }));
}
