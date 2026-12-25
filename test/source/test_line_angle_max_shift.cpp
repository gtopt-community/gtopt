// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_angle_max_shift.cpp
 * @brief     `Line.angle_max_deg` on a line with a phase shift
 *
 * The limit is on the bus angles, |θ_a − θ_b| ≤ δ, and the DC line has
 * θ_a − θ_b = x·f + φ, so −δ − φ ≤ x·f ≤ δ − φ.
 *
 * Fixture: b1 (g1 10 $/MWh, load 50 MW) — line, |x| = 0.0005 rad/MW —
 * b2 (g2 100 $/MWh, load 100 MW), δ = 2°.  One degree is
 *   u = (π/180)/0.0005 = 34.9066 MW of flow.
 * With f from b1 to b2: g1 = 50 + f, g2 = 100 − f, cost = 10500 − 90·f;
 * without a binding limit f = 100 MW.
 */

#include <format>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace angle_max_shift_test
{
namespace
{

constexpr double k_deg_mw = std::numbers::pi / 180.0 / 0.0005;

/// Flow b1 → b2 [MW] read back from the cost of the solved case.
[[nodiscard]] double solve_flow(std::string_view kirchhoff_mode,
                                double reactance,
                                std::string_view line_extra,
                                std::string_view arrays_extra = {})
{
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "kirchhoff_mode": "{}", "line_losses_mode": "none",
      "scale_objective": 1, "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1,
                      "chronological": true}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "angle_shift",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 100, "pmax": 500}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": 50}},
      {{"uid": 2, "name": "d2", "bus": 2, "lmax": 100}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
        "reactance": {}, "angle_max_deg": 2,
        "tmax_ab": 1000, "tmax_ba": 1000{}}}
    ]{}
  }}
}})",
      kirchhoff_mode,
      reactance,
      line_extra,
      arrays_extra);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  return (10500.0 - lp.get_obj_value()) / 90.0;
}

}  // namespace
}  // namespace angle_max_shift_test

TEST_CASE("angle_max_deg counts the fixed phase shift")  // NOLINT
{
  using angle_max_shift_test::k_deg_mw;
  using angle_max_shift_test::solve_flow;
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    // No shift: f ≤ 2 u = 69.8 MW.
    CHECK(solve_flow(mode, 0.0005, "") == doctest::Approx(2.0 * k_deg_mw));
    // φ = +1°: x·f ≤ 2° − 1°.
    CHECK(solve_flow(mode, 0.0005, R"(, "phase_shift_deg": 1)")
          == doctest::Approx(k_deg_mw));
    // φ = −1°: x·f ≤ 3° (104.7 MW), the 100 MW load binds first.
    CHECK(solve_flow(mode, 0.0005, R"(, "phase_shift_deg": -1)")
          == doctest::Approx(100.0));
    // x < 0: the flow turns the angle the other way, φ = −1° closes in:
    // −0.0005·f − 1° ≥ −2°.
    CHECK(solve_flow(mode, -0.0005, R"(, "phase_shift_deg": -1)")
          == doctest::Approx(k_deg_mw));
    CHECK(solve_flow(mode, -0.0005, R"(, "phase_shift_deg": 1)")
          == doctest::Approx(100.0));
    // φ = 3° > δ: x·f ≤ −1°, the line must carry 34.9 MW from b2 to b1.
    CHECK(solve_flow(mode, 0.0005, R"(, "phase_shift_deg": 3)")
          == doctest::Approx(-k_deg_mw));
  }
}

TEST_CASE("angle_max_deg couples flow and angle of a PST")  // NOLINT
{
  using angle_max_shift_test::k_deg_mw;
  using angle_max_shift_test::solve_flow;
  const auto pst = [](double lo, double hi)
  {
    return std::format(
        R"(, "phase_shift_mode": "controllable",
             "phase_shift_min_deg": {}, "phase_shift_max_deg": {})",
        lo,
        hi);
  };
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    // 100 MW turn 2.86°; α = −0.86° brings θ_a − θ_b back to 2°.
    CHECK(solve_flow(mode, 0.0005, pst(-5.0, 5.0)) == doctest::Approx(100.0));
    // α ≥ 0 cannot help: 2°; α ≥ 1 leaves 1°.
    CHECK(solve_flow(mode, 0.0005, pst(0.0, 5.0))
          == doctest::Approx(2.0 * k_deg_mw));
    CHECK(solve_flow(mode, 0.0005, pst(1.0, 5.0)) == doctest::Approx(k_deg_mw));
  }
}

TEST_CASE("angle_max_deg below the shift of a switchable line")  // NOLINT
{
  // An open line carries no flow, and its 3° shift alone breaks the 2°
  // limit: the input is refused instead of forcing a flow through it.
  constexpr std::string_view breaker = R"(,
    "line_commitment_array": [
      {"uid": 1, "name": "brk", "line": 1, "relax": true}])";
  CHECK_THROWS_AS(
      std::ignore = angle_max_shift_test::solve_flow(
          "node_angle", 0.0005, R"(, "phase_shift_deg": 3)", breaker),
      std::runtime_error);
}
