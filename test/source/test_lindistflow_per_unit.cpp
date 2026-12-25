// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_per_unit.cpp
 * @brief     LinDistFlow with R / X in p.u. on the system base
 *            (`model_options.line_impedance_units = "pu"`)
 *
 * Feeder: slack `s` (w = 1) — line 1 + j2 Ω at 10 kV → bus `b`, load
 * 1 MW + 0.75 MVAr.  The drop is 2·(r·P + x·Q)/V², so
 *   w_b = 1 − 2·(1·1 + 2·0.75)/100 = 0.95.
 * On S_base = 10 MVA the base impedance is 10²/10 = 10 Ω: the same line is
 * 0.1 + j0.2 p.u., and its drop 2·(0.1·1 + 0.2·0.75)/S_base is 0.05 again,
 * whatever the bus voltages say.
 */

#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace ldf_per_unit_test
{
namespace
{

struct LdfPuResult
{
  double obj {};
  double w_b {};
};

/// Solve the feeder; @p units: extra model_options, @p bus: extra fields
/// of both buses, @p line: impedance (and voltage) of the line.
[[nodiscard]] LdfPuResult solve_ldf_pu(std::string_view units,
                                       std::string_view bus,
                                       std::string_view line)
{
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000 {0}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_pu",
    "bus_array": [
      {{"uid": 1, "name": "s", "reference_theta": 0 {1}}},
      {{"uid": 2, "name": "b", "vmin_pu": 0.9, "vmax_pu": 1.1 {1}}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": 1.0, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, {2}}}
    ]
  }}
}})",
      units,
      bus,
      line);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());

  LdfPuResult r {.obj = lp.get_obj_value()};
  const auto sol = lp.get_col_sol();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& bus_lp : system_lp.elements<BusLP>()) {
    if (bus_lp.uid() == Uid {2}) {
      r.w_b = sol[bus_lp.vsq_cols_at(scenario, stage).at(buid)];
    }
  }
  return r;
}

}  // namespace
}  // namespace ldf_per_unit_test

TEST_CASE("LinDistFlow: a p.u. line drops as the same line in ohm")  // NOLINT
{
  using ldf_per_unit_test::solve_ldf_pu;
  constexpr std::string_view k_pu =
      R"(, "line_impedance_units": "pu", "ac_check_base_mva": 10)";
  constexpr std::string_view k_z_pu = R"("resistance": 0.1, "reactance": 0.2)";

  const auto ohm =
      solve_ldf_pu("",
                   R"(, "voltage": 10)",
                   R"("voltage": 10, "resistance": 1.0, "reactance": 2.0)");
  CHECK(ohm.w_b == doctest::Approx(0.95));
  CHECK(ohm.obj == doctest::Approx(50.0));  // 1 MW at 50 USD/MWh

  // Without bus voltages the drop used to be 0.5 (V² = 1): load shed.
  const auto pu = solve_ldf_pu(k_pu, "", k_z_pu);
  CHECK(pu.w_b == doctest::Approx(0.95));
  CHECK(pu.obj == doctest::Approx(50.0));

  // With 10 kV buses it was 0.005 (V² = 100 instead of S_base = 10).
  const auto pu_kv = solve_ldf_pu(k_pu, R"(, "voltage": 10)", k_z_pu);
  CHECK(pu_kv.w_b == doctest::Approx(0.95));
  CHECK(pu_kv.obj == doctest::Approx(50.0));
}

TEST_CASE("LinDistFlow tie floor reads a p.u. line in p.u.")  // NOLINT
{
  // 0.005 p.u. is a real line.  Over a 110 kV bus voltage it used to read
  // 0.005/110² = 4.1e-7 < 1e-6, a zero-impedance tie.
  PlanningOptions po;
  po.model_options.network_model = "lindistflow";
  po.model_options.use_single_bus = false;
  po.model_options.tiny_reactance_mode = "tie";
  CHECK(PlanningOptionsLP(po).ldf_tie(0.005, 0.005, std::nullopt, 110.0));

  po.model_options.line_impedance_units = "pu";
  const PlanningOptionsLP pu(po);
  CHECK_FALSE(pu.ldf_tie(0.005, 0.005, std::nullopt, 110.0));
  CHECK(pu.ldf_tie(1e-7, 1e-7, std::nullopt, 110.0));
  CHECK(pu.ldf_class_voltage(std::nullopt, 110.0) == doctest::Approx(1.0));
  CHECK(pu.ldf_class_voltage(23.0, 110.0) == doctest::Approx(23.0));
}
