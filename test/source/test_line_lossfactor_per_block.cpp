// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_lossfactor_per_block.cpp
 * @brief     A per-block `Line.lossfactor` acts in its own block
 *
 * b1 (g1 10 $/MWh) — line, `line_losses_mode = linear` — b2 (100 MW load),
 * two blocks of 1 h.  The receiver gets (1 − λ)·f, so g1 = 100/(1 − λ):
 * 100 MW ($1000) where λ = 0 and 111.11 MW ($1111.11) where λ = 0.1.  The
 * factor of the first block used to serve the whole stage.
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace line_lf_block_test
{
namespace
{

[[nodiscard]] double solve_cost(std::string_view line_extra)
{
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": false,
      "line_losses_mode": "linear", "loss_thermal_cost": 0,
      "scale_objective": 1, "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "lf_block",
    "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500}}
    ],
    "demand_array": [{{"uid": 1, "name": "d2", "bus": 2, "lmax": 100}}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
        "tmax_ab": 500, "tmax_ba": 500, {}}}
    ]
  }}
}})",
      line_extra);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  return lp.get_obj_value();
}

}  // namespace
}  // namespace line_lf_block_test

TEST_CASE("Line.lossfactor per block")  // NOLINT
{
  using line_lf_block_test::solve_cost;
  constexpr double lossless = 1000.0;
  constexpr double lossy = 1000.0 / 0.9;

  CHECK(solve_cost(R"("lossfactor": 0.1)") == doctest::Approx(2.0 * lossy));
  CHECK(solve_cost(R"("lossfactor": [[0.0, 0.1]])")
        == doctest::Approx(lossless + lossy));
  CHECK(solve_cost(R"("lossfactor": [[0.1, 0.0]])")
        == doctest::Approx(lossless + lossy));
  // Two different factors: 100/0.9 + 100/0.8 MW.
  CHECK(solve_cost(R"("lossfactor": [[0.1, 0.2]])")
        == doctest::Approx(lossy + (1000.0 / 0.8)));
}
