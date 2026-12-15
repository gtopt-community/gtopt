// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// @file test_storage_last_block_floor.cpp
/// @brief The stage-end floor is the LAST block's `emin`, not the first's.
///
/// Under `strict_storage_emin = true` the last-block energy column carries
/// the stage-end floor (`efin_block_lowb`).  It used to be read from the
/// FIRST block of the stage, so a per-block `emin` schedule that rises (or
/// falls) inside the stage bound the stage end with the wrong value.
///
/// Model: one reservoir (flow_conversion_rate 1, so 1 MW of turbine for
/// 1 h moves 1 u of volume), one stage of two 1 h blocks, no `efin`, a
/// hydro unit with production factor 1 and a 100 MW demand priced at
/// demand_fail_cost 1000 USD/MWh, so the LP drains as far as the floors
/// allow.  Volume units are "u" (1 u = 1 MWh of turbine energy).

#include <format>
#include <limits>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

std::string last_block_floor_json(double emin_b1, double emin_b2)
{
  return std::format(R"json({{
  "name": "last_block_floor",
  "bus_array": [{{"uid": 1, "name": "b1"}}],
  "generator_array": [
    {{"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0,
      "capacity": 1000.0}}
  ],
  "demand_array": [
    {{"uid": 1, "name": "d1", "bus": 1, "lmax": 100.0}}
  ],
  "junction_array": [
    {{"uid": 1, "name": "j_up"}},
    {{"uid": 2, "name": "j_dn", "drain": true}}
  ],
  "waterway_array": [
    {{"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
      "fmin": 0.0, "fmax": 1000.0}}
  ],
  "reservoir_array": [
    {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
      "emin": [[{}, {}]], "emax": 100.0, "eini": 100.0,
      "flow_conversion_rate": 1.0}}
  ],
  "turbine_array": [
    {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
      "production_factor": 1.0}}
  ]
}})json",
                     emin_b1,
                     emin_b2);
}

Simulation floor_two_block_simulation()
{
  return Simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 1.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 2,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
  };
}

/// Stage-end volume [u] of the drained reservoir, NaN if not optimal.
double solve_stage_end(double emin_b1, double emin_b2, bool strict)
{
  const auto sys = gtopt::test_json::system_from_json(
      last_block_floor_json(emin_b1, emin_b2));
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  popts.model_options.strict_storage_emin = strict;
  const PlanningOptionsLP options(popts);
  const auto simulation = floor_two_block_simulation();
  SimulationLP sim_lp(simulation, options);
  SystemLP sys_lp(sys, sim_lp);

  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  if (!result.has_value() || result.value() != 0 || !li.is_optimal()) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  const auto& rsv = sys_lp.elements<ReservoirLP>().front();
  return rsv.physical_efin(li,
                           sim_lp.scenarios().front(),
                           sim_lp.stages().front(),
                           /*default_efin=*/0.0);
}

}  // namespace

TEST_CASE("strict stage-end floor is the last block's emin")  // NOLINT
{
  SUBCASE("rising schedule: the last-block floor binds")
  {
    // emin 10 u in block 1, 40 u in block 2.  The stage end must hold
    // 40 u (the old first-block floor let it drain to 10 u).
    CHECK(solve_stage_end(10.0, 40.0, /*strict=*/true)
          == doctest::Approx(40.0));
  }

  SUBCASE("falling schedule: the stage end may go down to the last floor")
  {
    // emin 40 u in block 1, 10 u in block 2.  The stage end is bound by
    // 10 u (the old first-block floor held it at 40 u).
    CHECK(solve_stage_end(40.0, 10.0, /*strict=*/true)
          == doctest::Approx(10.0));
  }

  SUBCASE("lax mode keeps no floor on the stage end")
  {
    CHECK(solve_stage_end(10.0, 40.0, /*strict=*/false)
          == doctest::Approx(0.0));
  }
}
