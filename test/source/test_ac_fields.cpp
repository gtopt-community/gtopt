// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_fields.cpp
 * @brief     Optional AC input fields: JSON, and their LinDistFlow rows
 *            (Line shunt_q / smax, Generator vset / smax / vmin_pu /
 *            vmax_pu, Demand qload, Capacitor reactors and band)
 *
 * Two-bus feeder (as test_lindistflow.cpp): slack `s` —1 + j2 Ω at
 * 10 kV→ `b` with a 1 MW load at power factor 0.8 (0.75 MVAr).
 * LinDistFlow: w_b = 1 − 2(r·P + x·Q)/V² with P, Q the line flows.
 */

#include <cmath>
#include <format>
#include <numbers>
#include <string>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_capacitor.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_generator.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace ac_fields_test
{
namespace
{

struct Feeder
{
  std::string opts {R"(, "network_model": "lindistflow")"};
  std::string line {};
  std::string demand {R"(, "power_factor": 0.8)"};
  std::string src {R"(, "pmax": 100, "qmin": -100, "qmax": 100)"};
  std::string gens {};
  std::string arrays {};
};

std::string feeder_json(const Feeder& f)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false,
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "acf",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50{}}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": 1{}}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0{}}}
    ]{}
  }}
}})",
      f.opts,
      f.src,
      f.gens,
      f.demand,
      f.line,
      f.arrays);
}

struct Result
{
  double obj {};
  int ncols {};
  int nrows {};
  double w_b {};
  double qflow {};
  double pflow {};
  double qsrc {};
};

Result solve(const Feeder& f)
{
  auto planning = gtopt::test_json::planning_from_json_strict(feeder_json(f));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  Result r;
  r.ncols = static_cast<int>(lp.get_numcols());
  r.nrows = static_cast<int>(lp.get_numrows());
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  r.obj = lp.get_obj_value();
  const auto sol = lp.get_col_sol();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto bu = stage.blocks().front().uid();
  for (const auto& bus : system_lp.elements<BusLP>()) {
    const auto& w = bus.vsq_cols_at(scenario, stage);
    if (const auto it = w.find(bu); it != w.end() && bus.uid() == Uid {2}) {
      r.w_b = sol[it->second];
    }
  }
  for (const auto& line : system_lp.elements<LineLP>()) {
    const auto& q = line.qflow_cols_at(scenario, stage);
    if (const auto it = q.find(bu); it != q.end()) {
      r.qflow = sol[it->second];
    }
    if (const auto it = line.flowp_cols_at(scenario, stage).find(bu);
        it != line.flowp_cols_at(scenario, stage).end())
    {
      r.pflow += sol[it->second];
    }
    if (const auto it = line.flown_cols_at(scenario, stage).find(bu);
        it != line.flown_cols_at(scenario, stage).end())
    {
      r.pflow -= sol[it->second];
    }
  }
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    const auto& q = gen.qgen_cols_at(scenario, stage);
    if (const auto it = q.find(bu); it != q.end() && gen.uid() == Uid {1}) {
      r.qsrc = sol[it->second];
    }
  }
  return r;
}

}  // namespace
}  // namespace ac_fields_test

using namespace ac_fields_test;

TEST_CASE("AC fields: JSON round trip")  // NOLINT
{
  SUBCASE("Line shunt_q / smax")
  {
    const auto l = daw::json::from_json<Line>(
        R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
            "shunt_q": 12.5, "smax": 250})");
    CHECK(l.shunt_q.value_or(0.0) == doctest::Approx(12.5));
    CHECK(l.smax.value_or(0.0) == doctest::Approx(250.0));
    const auto back = daw::json::from_json<Line>(daw::json::to_json(l));
    CHECK(back.shunt_q.value_or(0.0) == doctest::Approx(12.5));
    CHECK(back.smax.value_or(0.0) == doctest::Approx(250.0));
    const auto none = daw::json::from_json<Line>(
        R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2})");
    CHECK_FALSE(none.shunt_q.has_value());
    CHECK_FALSE(none.smax.has_value());
  }
  SUBCASE("Generator vset / smax / vmin_pu / vmax_pu")
  {
    const auto g = daw::json::from_json<Generator>(
        R"({"uid": 1, "name": "g", "bus": 1, "vset": 1.03, "smax": 120,
            "vmin_pu": 0.95, "vmax_pu": 1.08})");
    CHECK(g.vset.value_or(0.0) == doctest::Approx(1.03));
    CHECK(g.smax.value_or(0.0) == doctest::Approx(120.0));
    CHECK(g.vmin_pu.value_or(0.0) == doctest::Approx(0.95));
    CHECK(g.vmax_pu.value_or(0.0) == doctest::Approx(1.08));
    const auto back = daw::json::from_json<Generator>(daw::json::to_json(g));
    CHECK(back.vset.value_or(0.0) == doctest::Approx(1.03));
    CHECK(back.vmax_pu.value_or(0.0) == doctest::Approx(1.08));
  }
  SUBCASE("Demand qload (scalar and schedule)")
  {
    const auto d = daw::json::from_json<Demand>(
        R"({"uid": 1, "name": "d", "bus": 1, "lmax": 10, "qload": 3})");
    CHECK(d.qload.has_value());
    const auto s = daw::json::from_json<Demand>(
        R"({"uid": 1, "name": "d", "bus": 1, "lmax": 10,
            "qload": [[3, 4]]})");
    CHECK(s.qload.has_value());
    const auto back = daw::json::from_json<Demand>(daw::json::to_json(s));
    CHECK(back.qload.has_value());
  }
  SUBCASE("Capacitor reactor step and voltage band")
  {
    const auto c = daw::json::from_json<Capacitor>(
        R"({"uid": 1, "name": "r", "bus": 1, "q_step": -5,
            "capacity": 20, "switched": true, "vmin_pu": 0.97,
            "vmax_pu": 1.03})");
    CHECK(c.q_step.value_or(0.0) == doctest::Approx(-5.0));
    CHECK(c.vmin_pu.value_or(0.0) == doctest::Approx(0.97));
    CHECK(c.vmax_pu.value_or(0.0) == doctest::Approx(1.03));
    const auto back = daw::json::from_json<Capacitor>(daw::json::to_json(c));
    CHECK(back.vmax_pu.value_or(0.0) == doctest::Approx(1.03));
  }
  SUBCASE("model options")
  {
    const auto mo = daw::json::from_json<ModelOptions>(
        R"({"ac_check": "derate", "ac_check_slack": "pmax",
            "ac_check_q_limits": false, "ac_check_shunt_control": false,
            "ac_check_tolerance": 1e-9, "ac_check_threads": 2,
            "ac_check_base_mva": 50, "ac_check_iterations": 3,
            "ac_check_derate_tolerance": 0.5, "ldf_use_smax": true,
            "ldf_use_vset": true})");
    CHECK(mo.ac_check.value_or("") == "derate");
    CHECK(mo.ac_check_slack.value_or("") == "pmax");
    CHECK_FALSE(mo.ac_check_q_limits.value_or(true));
    CHECK_FALSE(mo.ac_check_shunt_control.value_or(true));
    CHECK(mo.ac_check_tolerance.value_or(0.0) == doctest::Approx(1e-9));
    CHECK(mo.ac_check_threads.value_or(0) == 2);
    CHECK(mo.ac_check_base_mva.value_or(0.0) == doctest::Approx(50.0));
    CHECK(mo.ac_check_iterations.value_or(0) == 3);
    CHECK(mo.ac_check_derate_tolerance.value_or(0.0) == doctest::Approx(0.5));
    CHECK(mo.ldf_use_smax.value_or(false));
    CHECK(mo.ldf_use_vset.value_or(false));
    ModelOptions merged;
    merged.merge(mo);
    CHECK(merged.ac_check.value_or("") == "derate");
    CHECK(merged.ldf_use_vset.value_or(false));
  }
}

TEST_CASE("AC fields: unset or unused leaves the LP unchanged")  // NOLINT
{
  const auto plain = solve({});
  // AC-only fields under LinDistFlow without the options: same LP
  const auto with = solve({
      .line = R"(, "smax": 0.5)",
      .src = R"(, "pmax": 100, "qmin": -100, "qmax": 100, "vset": 0.97,
                 "smax": 0.5, "vmin_pu": 0.9, "vmax_pu": 1.1)",
  });
  CHECK(with.ncols == plain.ncols);
  CHECK(with.nrows == plain.nrows);
  CHECK(with.obj == doctest::Approx(plain.obj));
  CHECK(with.w_b == doctest::Approx(plain.w_b));
  // the DC model ignores every AC field
  const std::string dc = R"(, "network_model": "dc")";
  const auto dc_plain = solve({.opts = dc});
  const auto dc_with = solve({
      .opts = dc,
      .line = R"(, "smax": 0.5, "shunt_q": 3)",
      .demand = R"(, "power_factor": 0.8, "qload": 2)",
      .src = R"(, "pmax": 100, "vset": 0.97, "smax": 0.5)",
  });
  CHECK(dc_with.ncols == dc_plain.ncols);
  CHECK(dc_with.nrows == dc_plain.nrows);
  CHECK(dc_with.obj == doctest::Approx(dc_plain.obj));
}

TEST_CASE("AC fields: LinDistFlow rows")  // NOLINT
{
  const auto plain = solve({});
  REQUIRE(plain.qflow == doctest::Approx(0.75));
  SUBCASE("Line.shunt_q: (b/2)·w at each end of the reactive balance")
  {
    const auto r = solve({.line = R"(, "shunt_q": 0.2)"});
    // bus b: Q_in + 0.1·w_b = 0.75; bus s: Q_src + 0.1·1 = Q_in
    CHECK(r.qflow == doctest::Approx(0.75 - (0.1 * r.w_b)).epsilon(1e-9));
    CHECK(r.qsrc == doctest::Approx(r.qflow - 0.1).epsilon(1e-9));
    CHECK(r.w_b > plain.w_b);  // less Q through the line
  }
  SUBCASE("Demand.qload overrides the power factor")
  {
    const auto r = solve({.demand = R"(, "power_factor": 0.8, "qload": 0.3)"});
    CHECK(r.qflow == doctest::Approx(0.3));
    CHECK(
        r.w_b
        == doctest::Approx(1.0 - (2.0 * ((1.0 * 1.0) + (2.0 * 0.3)) / 100.0)));
  }
  SUBCASE("Demand.qload scales with the served share")
  {
    // a 0.4 MW source cap: 40 % served, Q = 0.3 · 0.4
    const auto r = solve({
        .demand = R"(, "qload": 0.3)",
        .src = R"(, "pmax": 0.4, "qmin": -100, "qmax": 100)",
    });
    CHECK(r.pflow == doctest::Approx(0.4));
    CHECK(r.qflow == doctest::Approx(0.12));
  }
  SUBCASE("ldf_use_vset fixes w = vset²")
  {
    // a second (zero-P) unit at b holding 0.97 p.u. with free Q
    const std::string gb = R"(,
      {"uid": 2, "name": "gb", "bus": 2, "gcost": 0, "pmax": 0,
       "qmin": -100, "qmax": 100, "vset": 0.97})";
    const auto off = solve({.gens = gb});
    const auto on = solve({
        .opts = R"(, "network_model": "lindistflow", "ldf_use_vset": true)",
        .gens = gb,
    });
    CHECK(off.w_b != doctest::Approx(0.97 * 0.97));
    CHECK(on.w_b == doctest::Approx(0.97 * 0.97));
  }
  SUBCASE("ldf_use_smax: the line polygon radius is smax")
  {
    // S = 1.25 MVA demanded; a 1.0 MVA polygon serves less (curtailed)
    const std::string opts =
        R"(, "network_model": "lindistflow", "ldf_use_smax": true)";
    const auto r = solve({.opts = opts, .line = R"(, "smax": 1.0)"});
    CHECK(r.pflow < 1.0 - 1e-3);
    CHECK(r.obj > plain.obj);
    // the polygon circumscribes the circle (8 sides: ≤ 1/cos(π/8))
    CHECK(std::hypot(r.pflow, r.qflow)
          <= (1.0 / std::cos(std::numbers::pi / 8)) + 1e-9);
  }
  SUBCASE("ldf_use_smax: the generator capability polygon")
  {
    const std::string opts =
        R"(, "network_model": "lindistflow", "ldf_use_smax": true)";
    const auto r = solve({
        .opts = opts,
        .src = R"(, "pmax": 100, "qmin": -100, "qmax": 100, "smax": 1.0)",
    });
    CHECK(r.pflow < 1.0 - 1e-3);
    const auto fixed_pf = solve({
        .opts = opts,
        .src = R"(, "pmax": 100, "power_factor": 0.8, "smax": 1.0)",
    });
    // a fixed pf 0.8 source (Q = 0.75·P): P·(cos θ + 0.75·sin θ) ≤ 1
    // caps P near 0.8 (the polygon circumscribes the circle)
    CHECK(fixed_pf.pflow < 0.85);
    CHECK(fixed_pf.pflow > 0.75);
  }
  SUBCASE("ldf_use_smax + mva_polygon_inscribed: S stays within smax")
  {
    const std::string opts = R"(, "network_model": "lindistflow",
        "ldf_use_smax": true, "mva_polygon_inscribed": true)";
    const auto r = solve({.opts = opts, .line = R"(, "smax": 1.0)"});
    CHECK(std::hypot(r.pflow, r.qflow) <= 1.0 + 1e-9);
    const auto g = solve({
        .opts = opts,
        .src = R"(, "pmax": 100, "power_factor": 0.8, "smax": 1.0)",
    });
    // P·(cos θ + 0.75·sin θ) ≤ cos(π/8) binds at θ = 45°
    const double c8 = std::cos(std::numbers::pi / 8.0);
    CHECK(g.pflow == doctest::Approx(c8 * std::numbers::sqrt2 / 1.75));
    CHECK(std::hypot(g.pflow, 0.75 * g.pflow) <= 1.0 + 1e-9);
  }
  SUBCASE("a reactor bank: negative q_step absorbs")
  {
    const auto r = solve({.arrays = R"(,
    "capacitor_array": [
      {"uid": 1, "name": "r", "bus": 2, "capacity": 0.5, "q_step": -0.5}
    ])"});
    // the reactor absorbs 0.5·vmin² (vmin unset → 1) at b
    CHECK(r.qflow == doctest::Approx(0.75 + 0.5));
    const auto c = solve({.arrays = R"(,
    "capacitor_array": [
      {"uid": 1, "name": "c", "bus": 2, "capacity": 0.5, "q_step": 0.5}
    ])"});
    CHECK(c.qflow == doctest::Approx(0.75 - 0.5));
  }
}
