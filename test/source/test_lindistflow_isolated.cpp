// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_isolated.cpp
 * @brief     LinDistFlow buses without a voltage source
 *            (`model_options.ldf_isolated_bus_mode`)
 *
 * Four-bus radial feeder s — b2 — b3 — b4 (slack `s` at 1 p.u.) plus a
 * bus `i5` that no line reaches, with a voltage band, a shunt and a
 * load.  Under `keep` its reactive balance `shunt_q · w = 0` with
 * `w ≥ 0.95²` is infeasible; under `drop` (default) it gets no voltage
 * rows, its load is unserved through demand_fail and the voltages of
 * the connected feeder are those of the feeder without `i5`.
 */

#include <cstddef>
#include <format>
#include <map>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_island.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// @p mode: `ldf_isolated_bus_mode` JSON fragment; @p isolated: add i5.
std::string isolated_json(const std::string& mode, bool isolated)
{
  const std::string bus5 = isolated ? R"(,
      {"uid": 5, "name": "i5", "voltage": 12.47, "vmin_pu": 0.95,
       "vmax_pu": 1.05, "shunt_q": 0.5})"
                                    : "";
  const std::string dem5 = isolated ? R"(,
      {"uid": 5, "name": "d5", "bus": 5, "lmax": 0.2,
       "power_factor": 0.9})"
                                    : "";
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_isolated",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 12.47, "reference_theta": 0}},
      {{"uid": 2, "name": "b2", "voltage": 12.47, "vmin_pu": 0.95,
        "vmax_pu": 1.05}},
      {{"uid": 3, "name": "b3", "voltage": 12.47, "vmin_pu": 0.95,
        "vmax_pu": 1.05}},
      {{"uid": 4, "name": "b4", "voltage": 12.47, "vmin_pu": 0.95,
        "vmax_pu": 1.05}}{}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 2, "name": "d2", "bus": 2, "lmax": 1.0,
        "power_factor": 0.9}},
      {{"uid": 3, "name": "d3", "bus": 3, "lmax": 1.5,
        "power_factor": 0.9}},
      {{"uid": 4, "name": "d4", "bus": 4, "lmax": 0.8,
        "power_factor": 0.9}}{}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 12.47,
        "resistance": 0.3, "reactance": 0.6, "tmax_ab": 20, "tmax_ba": 20}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "voltage": 12.47,
        "resistance": 0.4, "reactance": 0.7, "tmax_ab": 20, "tmax_ba": 20}},
      {{"uid": 3, "name": "l34", "bus_a": 3, "bus_b": 4, "voltage": 12.47,
        "resistance": 0.5, "reactance": 0.8, "tmax_ab": 20, "tmax_ba": 20}}
    ]
  }}
}})",
      mode,
      bus5,
      dem5);
}

struct IsolatedResult
{
  bool optimal {};
  double obj {};
  std::map<std::string, double> w;  ///< bus name → w = |V|²
  std::map<std::string, double> served;  ///< demand name → served load
};

IsolatedResult solve_isolated(const std::string& mode, bool isolated)
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      isolated_json(mode, isolated));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  IsolatedResult r;
  auto res = lp.resolve();
  r.optimal = res.has_value() && lp.is_optimal();
  if (!r.optimal) {
    return r;
  }
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& bus : system_lp.elements<BusLP>()) {
    const auto& wc = bus.vsq_cols_at(scenario, stage);
    if (const auto it = wc.find(buid); it != wc.end()) {
      r.w[bus.bus().name] = sol[static_cast<std::size_t>(it->second)];
    }
  }
  for (const auto& dem : system_lp.elements<DemandLP>()) {
    const auto& lc = dem.load_cols_at(scenario, stage);
    if (const auto it = lc.find(buid); it != lc.end()) {
      r.served[dem.demand().name] = sol[static_cast<std::size_t>(it->second)];
    }
  }
  return r;
}

}  // namespace

TEST_CASE("LinDistFlow isolated bus - keep is infeasible")  // NOLINT
{
  const auto r =
      solve_isolated(R"(, "ldf_isolated_bus_mode": "keep")", /*isolated=*/true);
  CHECK_FALSE(r.optimal);
}

TEST_CASE(  // NOLINT
    "LinDistFlow isolated bus - drop (default) solves, feeder unchanged")
{
  const auto base = solve_isolated("", /*isolated=*/false);
  REQUIRE(base.optimal);
  REQUIRE(base.w.size() == 4);

  for (const auto* mode : {"", R"(, "ldf_isolated_bus_mode": "drop")"}) {
    CAPTURE(mode);
    const auto r = solve_isolated(mode, /*isolated=*/true);
    REQUIRE(r.optimal);

    // No voltage column at the isolated bus; the connected feeder keeps
    // exactly the voltages of the case without it.
    CHECK_FALSE(r.w.contains("i5"));
    REQUIRE(r.w.size() == 4);
    for (const auto& [name, w] : base.w) {
      CAPTURE(name);
      CHECK(r.w.at(name) == doctest::Approx(w).epsilon(1e-9));
    }
    CHECK(r.w.at("b4") < 1.0);  // a real voltage drop along the feeder

    // The isolated load is unserved (demand_fail, as in the DC model);
    // the rest is served as before.
    CHECK(r.served.at("d5") == doctest::Approx(0.0));
    CHECK(r.served.at("d2") == doctest::Approx(1.0));
    CHECK(r.served.at("d3") == doctest::Approx(1.5));
    CHECK(r.served.at("d4") == doctest::Approx(0.8));
    CHECK(r.obj == doctest::Approx(base.obj + (1000.0 * 0.2)));
  }
}

TEST_CASE("detect_ldf_isolated_buses - sources and islands")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      isolated_json("", /*isolated=*/true));
  const PlanningOptionsLP options(planning.options);
  auto& sys = planning.system;

  SUBCASE("one isolated bus")
  {
    const auto iso = detect_ldf_isolated_buses(
        sys.bus_array, sys.line_array, sys.generator_array, options);
    REQUIRE(iso.size() == 1);
    CHECK(sys.bus_array[iso.front()].name == "i5");
  }

  SUBCASE("a line to the feeder connects it")
  {
    sys.line_array.push_back(Line {
        .uid = Uid {9},
        .name = "l45",
        .bus_a = Uid {4},
        .bus_b = Uid {5},
        .reactance = 0.5,
    });
    CHECK(detect_ldf_isolated_buses(
              sys.bus_array, sys.line_array, sys.generator_array, options)
              .empty());
  }

  SUBCASE("an out-of-service line does not")
  {
    sys.line_array.push_back(Line {
        .uid = Uid {9},
        .name = "l45",
        .active = IntBool {0},
        .bus_a = Uid {4},
        .bus_b = Uid {5},
        .reactance = 0.5,
    });
    CHECK(detect_ldf_isolated_buses(
              sys.bus_array, sys.line_array, sys.generator_array, options)
              .size()
          == 1);
  }

  SUBCASE("a generator or a reference makes the island a source")
  {
    SUBCASE("generator")
    {
      sys.generator_array.push_back(Generator {
          .uid = Uid {5},
          .name = "g5",
          .bus = Uid {5},
      });
    }
    SUBCASE("reference_voltage")
    {
      sys.bus_array.back().reference_voltage = 1.0;
    }
    CHECK(detect_ldf_isolated_buses(
              sys.bus_array, sys.line_array, sys.generator_array, options)
              .empty());
  }

  SUBCASE("the whole feeder without its slack generator and reference")
  {
    sys.generator_array.clear();
    sys.bus_array.front().reference_theta.reset();
    CHECK(detect_ldf_isolated_buses(
              sys.bus_array, sys.line_array, sys.generator_array, options)
              .size()
          == 5);
  }

  SUBCASE("DC network model: no detection")
  {
    planning.options.model_options.network_model = "dc";
    const PlanningOptionsLP dc_options(planning.options);
    CHECK(detect_ldf_isolated_buses(
              sys.bus_array, sys.line_array, sys.generator_array, dc_options)
              .empty());
  }
}
