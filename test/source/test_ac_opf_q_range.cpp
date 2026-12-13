// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_opf_q_range.cpp
 * @brief AC-OPF: qmin / qmax of a unit without vset 
 *
 * A Generator with `qmin` / `qmax` but no `vset` was a PQ unit held at
 * Q = 0 by the AC-OPF, its Q range silently ignored (PGLib case14
 * converted without vset: Q-infeasible, 47.8 MVAr of slack).  As in
 * MATPOWER / PowerModels it now dispatches Q in its range with the bus
 * voltage free in the band.
 *
 * Two buses at 220 kV: g1 (slack, vset 1.0, |Q| ≤ 10 MVAr) feeds a
 * 100 MW / 60 MVAr load at b2, where g2 (no vset, Q in [−100, 100]
 * MVAr) sits.  Without g2's Q the load's 60 MVAr cannot be met.
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/ac_opf_system.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

AcOpfStats solve_q_range(std::string_view g2_q)
{
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ac_opf_mode": "cost", "ac_opf_blocks": "all"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "q_range",
    "bus_array": [
      {{"uid": 1, "name": "b1", "voltage": 220, "reference_theta": 0}},
      {{"uid": 2, "name": "b2", "voltage": 220}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500,
        "vset": 1.0, "qmin": -10, "qmax": 10}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 50, "pmax": 50{}}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d2", "bus": 2, "lmax": 100, "qload": 60}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 220,
        "resistance": 2.0, "reactance": 20.0,
        "tmax_ab": 300, "tmax_ba": 300}}
    ]
  }}
}})",
      g2_q);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const auto dir = gtopt::test::unique_test_dir("ac_opf_q_range");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_opf_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());
  return st.value_or(AcOpfStats {});
}

}  // namespace

TEST_CASE("AC-OPF dispatches Q of a unit with qmin/qmax but no vset")  // NOLINT
{
  // the Q range alone (no vset): feasible, as MATPOWER / PowerModels
  const auto ranged = solve_q_range(R"(, "qmin": -100, "qmax": 100)");
  CHECK(ranged.blocks == 1);
  CHECK(ranged.optimal == 1);
  CHECK(ranged.infeasible == 0);
  CHECK(ranged.slack_mwh == doctest::Approx(0.0).epsilon(1e-6));
  // no load shed: the AC cost stays near the DC dispatch cost (losses)
  CHECK(ranged.cost_ac < 1.2 * ranged.cost_dc);

  // one side given: the other is 0, Q in [0, 100] still covers the load
  const auto upper = solve_q_range(R"(, "qmax": 100)");
  CHECK(upper.optimal == 1);
  CHECK(upper.infeasible == 0);

  // contrast: a zero Q range is the old Q = 0 unit -> Q-infeasible, or
  // served only by shedding load at demand_fail_cost
  const auto zero = solve_q_range(R"(, "qmin": 0, "qmax": 0)");
  CHECK(zero.blocks == 1);
  CHECK((zero.optimal == 0 || zero.cost_ac > 1.2 * zero.cost_dc));
}
