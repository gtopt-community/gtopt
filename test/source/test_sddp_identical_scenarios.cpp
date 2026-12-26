// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_identical_scenarios.cpp
 * @brief     B1 — refining one scenario into two IDENTICAL scenarios
 *            (p = 0.5 each, same profiles) must not change the SDDP
 *            solution
 *
 * Invariant under test: 1 scenario p = 1.0 vs 2 identical scenarios
 * p = 0.5 each (identical inline per-scenario inflow rows) converge to
 * the same LB/UB within solver tolerance, at d = 0.0 and d = 0.08.
 * Freezes the measured production behaviour (~0.05% spread).
 *
 * Synthetic and inline: 4 phases, single bus, hydro + thermal +
 * reservoir, inflow given as a 2-row per-scenario array (both rows
 * equal).
 */

#include <cmath>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// @p two_scenarios selects the 2-scenario (p = 0.5 + 0.5, 2 scenes)
/// refinement; otherwise 1 scenario p = 1.0 with a single scene.
[[nodiscard]] auto identical_scenarios_planning(bool two_scenarios, double d)
    -> Planning
{
  const auto* const scen_json = two_scenarios ? R"("scenario_array": [
      {"uid": 1, "probability_factor": 0.5},
      {"uid": 2, "probability_factor": 0.5}
    ],
    "scene_array": [
      {"uid": 1, "first_scenario": 0, "count_scenario": 1},
      {"uid": 2, "first_scenario": 1, "count_scenario": 1}
    ])"
                                              : R"("scenario_array": [
      {"uid": 1, "probability_factor": 1.0}
    ],
    "scene_array": [
      {"uid": 1, "first_scenario": 0, "count_scenario": 1}
    ])";
  const auto* const inflow_json = two_scenarios
      ? R"([[[10.0, 10.0], [10.0, 10.0], [10.0, 10.0], [10.0, 10.0]],
           [[10.0, 10.0], [10.0, 10.0], [10.0, 10.0], [10.0, 10.0]]])"
      : R"([[[10.0, 10.0], [10.0, 10.0], [10.0, 10.0], [10.0, 10.0]]])";

  std::string blocks;
  for (int b = 1; b <= 8; ++b) {
    blocks += std::format(
        R"({{"uid": {}, "duration": 3.0}}{})", b, b == 8 ? "" : ", ");
  }
  std::string stages;
  std::string phases;
  for (int s = 0; s < 4; ++s) {
    stages +=
        std::format(R"({{"uid": {}, "first_block": {}, "count_block": 2}}{})",
                    s + 1,
                    2 * s,
                    s == 3 ? "" : ", ");
    phases +=
        std::format(R"({{"uid": {}, "first_stage": {}, "count_stage": 1}}{})",
                    s + 1,
                    s,
                    s == 3 ? "" : ", ");
  }

  return gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1.0
    }}
  }},
  "simulation": {{
    {4}
    "block_array": [{1}],
    "stage_array": [{2}],
    {0},
    "phase_array": [{3}]
  }},
  "system": {{
    "name": "identical_scenarios",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": "b1",
        "gcost": 5.0, "capacity": 40.0}},
      {{"uid": 2, "name": "thermal", "bus": "b1",
        "gcost": 50.0, "capacity": 100.0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": "b1", "capacity": 40.0}}
    ],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_down", "drain": true}}
    ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0.0, "fmax": 200.0}}
    ],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 60.0,
       "efin": 20.0, "efin_cost": 1000.0,
       "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}}
    ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
       "discharge": {5}}}
    ],
    "turbine_array": [
      {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
       "production_factor": 1.0}}
    ]
  }}
}})",
      scen_json,
      blocks,
      stages,
      phases,
      d == 0.0 ? std::string {}
               : std::format("\"annual_discount_rate\": {},", d),
      inflow_json));
}

struct IdenticalScenariosBounds
{
  double lb {};
  double ub {};
};

[[nodiscard]] IdenticalScenariosBounds run_identical_sddp(Planning planning)
{
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 60;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  return IdenticalScenariosBounds {.lb = last.lower_bound,
                                   .ub = last.upper_bound};
}

}  // namespace

TEST_CASE("B1: 1 scenario p=1.0 vs 2 identical scenarios p=0.5 each")  // NOLINT
{
  for (const double d : {0.0, 0.08}) {
    CAPTURE(d);
    const auto one = run_identical_sddp(
        identical_scenarios_planning(/*two_scenarios=*/false, d));
    const auto two = run_identical_sddp(
        identical_scenarios_planning(/*two_scenarios=*/true, d));
    CAPTURE(one.lb);
    CAPTURE(one.ub);
    CAPTURE(two.lb);
    CAPTURE(two.ub);

    CHECK(one.lb <= one.ub * (1.0 + 1e-6));
    CHECK(two.lb <= two.ub * (1.0 + 1e-6));
    // The refinement is a no-op on the solution.
    CHECK(two.ub == doctest::Approx(one.ub).epsilon(1e-3));
    CHECK(two.lb == doctest::Approx(one.lb).epsilon(1e-3));
  }
}
