// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_slp_mixed.cpp
 * @brief     LinDistFlow sequential LP behind a DC boundary branch
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: the DC end of a boundary branch has no reactive balance
 * row, so the SLP took the whole reactive flow of the branch as the LP's
 * own (negative) reactive loss and withdrew it again at every iteration.
 * The boundary Q grew by about the feeder's reactive load per re-solve
 * and max |V_LDF − V_AC| with it, until a hard row (the power-factor
 * band, the voltage band or the MVA polygon) made the LP infeasible,
 * although every demand can be curtailed.
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/lindistflow_ac.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace ldf_slp_mixed_test
{

/// hv (110 kV, DC zone) – mv – n1 (12 kV, LinDistFlow), 6 MW at n1.
/// @p hd_ends: the end buses of the boundary branch, in either order.
std::string mixed_json(std::string_view boundary_q,
                       std::string_view hd_ends,
                       std::string_view opts = {})
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "ldf_voltage_max": 50, "ldf_boundary_q": "{}",
      "ldf_ac_check": "slp", "ldf_slp_iterations": 12,
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_slp_mixed",
    "bus_array": [
      {{"uid": 1, "name": "hv", "voltage": 110, "reference_theta": 0,
        "reference_voltage": 1.0}},
      {{"uid": 2, "name": "mv", "voltage": 12, "vmin_pu": 0.9,
        "vmax_pu": 1.075}},
      {{"uid": 3, "name": "n1", "voltage": 12, "vmin_pu": 0.9,
        "vmax_pu": 1.075}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g", "bus": "hv", "gcost": 50, "pmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": "n1", "lmax": 6,
        "power_factor": 0.98}}
    ],
    "line_array": [
      {{"uid": 1, "name": "hd", {}, "voltage": 12,
        "resistance": 0.02, "reactance": 0.5, "tmax_ab": 20,
        "tmax_ba": 20}},
      {{"uid": 2, "name": "l", "bus_a": "mv", "bus_b": "n1",
        "voltage": 12, "resistance": 0.4, "reactance": 0.4,
        "tmax_ab": 20, "tmax_ba": 20}}
    ]
  }}
}})",
      boundary_q,
      opts,
      hd_ends);
}

constexpr std::string_view dc_at_a = R"("bus_a": "hv", "bus_b": "mv")";
constexpr std::string_view dc_at_b = R"("bus_a": "mv", "bus_b": "hv")";

struct Out
{
  LdfAcStats stats {};
  std::string error {};
  double obj {};
};

Out run(const std::string& text)
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  const auto dir = gtopt::test::unique_test_dir("ldf_slp_mixed");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  Out r;
  if (const auto st = ldf_ac_refine(system_lp, SolverOptions {})) {
    r.stats = *st;
    r.obj = lp.get_obj_value();
  } else {
    r.error = st.error().message;
  }
  return r;
}

}  // namespace ldf_slp_mixed_test
}  // namespace

TEST_CASE(  // NOLINT
    "LinDistFlow SLP mixed: the boundary branch books its reactive loss "
    "once")
{
  using namespace ldf_slp_mixed_test;

  // `free`: the error only grew; `pf_band`: the re-solve was infeasible
  for (const std::string_view boundary_q : {"free", "pf_band"}) {
    for (const auto ends : {dc_at_a, dc_at_b}) {
      CAPTURE(boundary_q);
      CAPTURE(ends);
      const auto r = run(mixed_json(boundary_q, ends));
      REQUIRE(r.error.empty());
      CHECK(r.stats.converged);
      CHECK(r.stats.iterations <= 3);
      CHECK(r.stats.max_dv < 1e-6);
      // exact AC losses 0.0054924 + 0.1098475 MW, paid once
      CHECK(r.stats.loss_ac_mwh == doctest::Approx(0.1153399).epsilon(1e-5));
      CHECK(
          r.obj
          == doctest::Approx(50.0 * (6.0 + r.stats.loss_ac_mwh)).epsilon(1e-6));
    }
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow SLP mixed: same point with the reactive-loss secants")
{
  using namespace ldf_slp_mixed_test;

  const auto plain = run(mixed_json("pf_band", dc_at_a));
  const auto secants =
      run(mixed_json("pf_band", dc_at_a, R"(, "ldf_q_loss_segments": 8)"));
  REQUIRE(plain.error.empty());
  REQUIRE(secants.error.empty());
  CHECK(secants.stats.converged);
  CHECK(secants.stats.max_dv < 1e-4);
  CHECK(secants.stats.loss_ac_mwh
        == doctest::Approx(plain.stats.loss_ac_mwh).epsilon(1e-6));
  CHECK(secants.obj == doctest::Approx(plain.obj).epsilon(1e-4));
}
