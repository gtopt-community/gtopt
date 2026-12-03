// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_scenario_in_service.cpp — ``Line.scenario_in_service``, the
// per-(scenario, stage, block) in-service flag: ``0`` opens the line in
// that scenario only (a true open circuit, no flow / KVL / LinDistFlow
// row), while investment columns stay shared across scenarios.
//
// Validation is by equivalence (no literature case is needed): each
// scenario of the stochastic run must reproduce, exactly, the
// deterministic run of the same network with the line removed.
//
// Tests pin:
//   1) JSON round-trip (scalar and 3-level array)
//   2) Unset or all-ones flag leaves the LP unchanged
//   3) Meshed 3-bus ring, both Kirchhoff modes: per-scenario flows,
//      cost and bus prices equal the deterministic runs with the line
//      removed and with ``in_service = 0``
//   4) The zero-rating workaround is NOT an outage: it keeps the KVL row
//      and gives a different dispatch than the true opening
//   5) Shared investment: the stochastic expansion, fixed and re-run
//      scenario by scenario, gives the same per-scenario operation, and
//      capex + Σ p_s·opex_s equals the stochastic objective
//   6) LinDistFlow: per-scenario opening of one of two parallel feeder
//      lines equals the deterministic run without it

#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{

// ── 3-bus ring ──────────────────────────────────────────────────────
//
//   g1 (10 $/MWh, b1) ── l12 ── b2 ── l23 ── b3 (load 90, g3 100 $/MWh)
//        └────────────────── l13 ──────────────┘
//
// All reactances 0.1.  With l13 closed the cheap unit serves the whole
// load (f13 = 60, f12 = f23 = 30).  With l13 open only the l12 → l23
// path is left (50 MW limit): g1 50 MW, g3 40 MW.

struct RingSpec
{
  std::string_view mode {"node_angle"};
  int num_scenarios {1};
  std::string_view l13_extra {};  ///< appended to the l13 object
  bool with_l13 {true};
  std::string_view l12_extra {};  ///< appended to the l12 object
  int l12_tmax {50};
  int l23_tmax {50};
  int l13_tmax {200};
};

[[nodiscard]] std::string tlsi_ring_json(const RingSpec& spec)
{
  std::string out = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "kirchhoff_mode": ")";
  out += spec.mode;
  out += R"(",
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [{ "uid": 1, "first_block": 0, "count_block": 1 }],
      "scenario_array": [)";
  if (spec.num_scenarios == 1) {
    out += R"({ "uid": 1, "probability_factor": 1 })";
  } else {
    out += R"({ "uid": 1, "probability_factor": 0.5 },
              { "uid": 2, "probability_factor": 0.5 })";
  }
  out += R"(]
    },
    "system": {
      "name": "outage_ring",
      "bus_array": [
        { "uid": 1, "name": "b1" },
        { "uid": 2, "name": "b2" },
        { "uid": 3, "name": "b3" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
          "gcost": 10, "capacity": 500 },
        { "uid": 3, "name": "g3", "bus": "b3", "pmin": 0, "pmax": 500,
          "gcost": 100, "capacity": 500 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d3", "bus": "b3", "lmax": [[90.0]] }
      ],
      "line_array": [
        { "uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1)";
  out += std::format(R"(, "tmax_ab": {0}, "tmax_ba": {0})", spec.l12_tmax);
  out += spec.l12_extra;
  out += R"( },
        { "uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0.1)";
  out += std::format(R"(, "tmax_ab": {0}, "tmax_ba": {0} }})", spec.l23_tmax);
  if (spec.with_l13) {
    out += R"(,
        { "uid": 3, "name": "l13", "bus_a": "b1", "bus_b": "b3",
          "reactance": 0.1)";
    out += std::format(R"(, "tmax_ab": {0}, "tmax_ba": {0})", spec.l13_tmax);
    out += spec.l13_extra;
    out += " }";
  }
  out += R"(
      ]
    }
  })";
  return out;
}

struct ScenarioResult
{
  double f12 {0.0};
  double f23 {0.0};
  double f13 {0.0};
  double lmp3 {0.0};  ///< b3 balance dual divided by the probability
  bool l13_has_flow {false};
};

struct RunResult
{
  double obj {0.0};
  std::vector<ScenarioResult> scenarios;
  std::size_t numrows {0};
  std::size_t numcols {0};
};

[[nodiscard]] double tlsi_flow(const LineLP& line,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               BlockUid buid,
                               const auto& sol)
{
  double flow = 0.0;
  const auto& fp = line.flowp_cols_at(scenario, stage);
  if (const auto it = fp.find(buid); it != fp.end()) {
    flow += sol[it->second];
  }
  const auto& fn = line.flown_cols_at(scenario, stage);
  if (const auto it = fn.find(buid); it != fn.end()) {
    flow -= sol[it->second];
  }
  return flow;
}

[[nodiscard]] RunResult tlsi_solve(const std::string& json)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  RunResult res {
      .obj = li.get_obj_value(),
      .scenarios = {},
      .numrows = static_cast<std::size_t>(li.get_numrows()),
      .numcols = static_cast<std::size_t>(li.get_numcols()),
  };
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();
  const auto& stage = sys.phase().stages()[0];
  const auto buid = stage.blocks()[0].uid();
  for (const auto& scenario : sys.scene().scenarios()) {
    ScenarioResult sr {};
    for (const auto& line : sys.elements<LineLP>()) {
      const auto f = tlsi_flow(line, scenario, stage, buid, sol);
      const auto& name = line.line().name;
      if (name == "l12") {
        sr.f12 = f;
      } else if (name == "l23") {
        sr.f23 = f;
      } else if (name == "l13") {
        sr.f13 = f;
        sr.l13_has_flow = line.flowp_cols_at(scenario, stage).contains(buid);
      }
    }
    for (const auto& bus : sys.elements<BusLP>()) {
      if (bus.bus().name == "b3") {
        const auto row = bus.balance_rows_at(scenario, stage).at(buid);
        sr.lmp3 = dual[row] / scenario.probability_factor();
      }
    }
    res.scenarios.push_back(sr);
  }
  return res;
}

void tlsi_check_same(const ScenarioResult& a,
                     const ScenarioResult& b,
                     bool with_duals = true)
{
  CHECK(a.f12 == doctest::Approx(b.f12).epsilon(1e-7));
  CHECK(a.f23 == doctest::Approx(b.f23).epsilon(1e-7));
  CHECK(a.f13 == doctest::Approx(b.f13).epsilon(1e-7));
  if (with_duals) {
    CHECK(a.lmp3 == doctest::Approx(b.lmp3).epsilon(1e-7));
  }
}

}  // namespace

// ── (1) JSON round-trip ─────────────────────────────────────────────

TEST_CASE("Line scenario_in_service JSON round-trip")  // NOLINT
{
  SUBCASE("per (scenario, stage, block)")
  {
    constexpr std::string_view json =
        R"({"uid":1,"name":"l1","bus_a":1,"bus_b":2,)"
        R"("scenario_in_service":[[[1,1]],[[0,1]]]})";
    const auto line = daw::json::from_json<Line>(json);
    REQUIRE(line.scenario_in_service.has_value());
    const auto back = daw::json::to_json(line);
    CHECK(back.contains(R"("scenario_in_service":[[[1,1]],[[0,1]]])"));
  }

  SUBCASE("scalar")
  {
    constexpr std::string_view json =
        R"({"uid":1,"name":"l1","bus_a":1,"bus_b":2,)"
        R"("scenario_in_service":0})";
    const auto line = daw::json::from_json<Line>(json);
    REQUIRE(line.scenario_in_service.has_value());
  }

  SUBCASE("absent stays unset")
  {
    constexpr std::string_view json =
        R"({"uid":1,"name":"l1","bus_a":1,"bus_b":2})";
    const auto line = daw::json::from_json<Line>(json);
    CHECK_FALSE(line.scenario_in_service.has_value());
    CHECK_FALSE(daw::json::to_json(line).contains("scenario_in_service"));
  }
}

// ── (2) Opt-in: an all-ones flag is a no-op ─────────────────────────

TEST_CASE(
    "Line scenario_in_service all ones leaves the LP unchanged")  // NOLINT
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto base = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .num_scenarios = 2,
    }));
    const auto ones = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .num_scenarios = 2,
        .l13_extra = R"(, "scenario_in_service": [[[1]], [[1]]])",
    }));
    CHECK(ones.numrows == base.numrows);
    CHECK(ones.numcols == base.numcols);
    CHECK(ones.obj == doctest::Approx(base.obj));
  }
}

// ── (3) Equivalence with the deterministic outage runs ──────────────

TEST_CASE(  // NOLINT
    "Line scenario_in_service equals deterministic runs without the line")
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto stoch = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .num_scenarios = 2,
        .l13_extra = R"(, "scenario_in_service": [[[1]], [[0]]])",
    }));
    REQUIRE(stoch.scenarios.size() == 2);

    const auto closed = tlsi_solve(tlsi_ring_json({.mode = mode}));
    const auto removed =
        tlsi_solve(tlsi_ring_json({.mode = mode, .with_l13 = false}));
    const auto opened = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .l13_extra = R"(, "in_service": 0)",
    }));

    // Analytic values: closed 90 MW from g1, open 50 from g1 + 40 from g3.
    CHECK(closed.obj == doctest::Approx(900.0));
    CHECK(removed.obj == doctest::Approx(4'500.0));
    CHECK(opened.obj == doctest::Approx(4'500.0));
    CHECK(closed.scenarios[0].f13 == doctest::Approx(60.0));
    CHECK(removed.scenarios[0].f12 == doctest::Approx(50.0));

    // Scenario 1 = all lines closed, scenario 2 = l13 removed.
    tlsi_check_same(stoch.scenarios[0], closed.scenarios[0]);
    tlsi_check_same(stoch.scenarios[1], removed.scenarios[0]);
    tlsi_check_same(stoch.scenarios[1], opened.scenarios[0]);
    CHECK(stoch.scenarios[0].l13_has_flow);
    CHECK_FALSE(stoch.scenarios[1].l13_has_flow);
    CHECK(stoch.obj
          == doctest::Approx((0.5 * closed.obj) + (0.5 * removed.obj)));
    // Bus 3 prices: g1 marginal when closed, g3 marginal when open.
    CHECK(stoch.scenarios[0].lmp3 == doctest::Approx(10.0));
    CHECK(stoch.scenarios[1].lmp3 == doctest::Approx(100.0));
  }
}

// ── (4) Zero rating is not an opening ───────────────────────────────

TEST_CASE("Line zero rating differs from scenario_in_service")  // NOLINT
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto opened = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .l13_extra = R"(, "scenario_in_service": 0)",
    }));
    // tmax = 0 keeps the KVL row: f13 = 0 forces θ1 = θ3, so the loop
    // also blocks the l12 → l23 path and g3 serves the whole load.
    const auto derated = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .l13_tmax = 0,
    }));
    CHECK(derated.scenarios[0].f13 == doctest::Approx(0.0));
    CHECK(derated.scenarios[0].f12 == doctest::Approx(0.0));
    CHECK(derated.obj == doctest::Approx(9'000.0));
    CHECK(opened.scenarios[0].f12 == doctest::Approx(50.0));
    CHECK(opened.obj == doctest::Approx(4'500.0));
  }
}

// ── (5) Shared investment: fix and re-run per scenario ──────────────
//
// l12 (50 MW installed) may expand continuously at 20 $/MW per hour of
// the stage (annual_capcost 20·8760).  In scenario 2 (l13 open) each
// extra MW over l12 → l23 displaces a 100 $ unit by a 10 $ one: 90 $
// with probability 0.5 = 45 $ > 20 $, so l12 grows by 40 MW (until the
// 90 MW load is served from b1).  Scenario 1 does not use it.
//
// l12 is an existing line (capacity > 0), so continuous expansion keeps
// its KVL row exact and fixing the build is an equivalent model.  A
// candidate line (no installed capacity) under
// candidate_line_kvl_disjunctive would not be: a fractional build relaxes
// its KVL row (|θa − θb − x·f| ≤ M·(1 − C/C_max)), which a fixed plain
// line cannot reproduce; tools/outage_equivalence.py therefore checks
// candidate expansion on the integer-module Garver case.

TEST_CASE(  // NOLINT
    "Line scenario_in_service with shared investment equals fixed runs")
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto stoch = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .num_scenarios = 2,
        .l13_extra = R"(, "scenario_in_service": [[[1]], [[0]]])",
        .l12_extra = R"(, "capacity": 50, "expcap": 1, "expmod": 100, )"
                     R"("annual_capcost": 175200)",
        .l12_tmax = 500,
        .l23_tmax = 500,
    }));
    REQUIRE(stoch.scenarios.size() == 2);
    CHECK(stoch.scenarios[1].f12 == doctest::Approx(90.0).epsilon(1e-7));
    constexpr double capex = 20.0 * 40.0;

    // Investment fixed at 50 + 40 MW, one deterministic run per scenario.
    const auto run1 = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .l12_extra = R"(, "capacity": 90)",
        .l12_tmax = 500,
        .l23_tmax = 500,
    }));
    const auto run2 = tlsi_solve(tlsi_ring_json({
        .mode = mode,
        .l13_extra = R"(, "in_service": 0)",
        .l12_extra = R"(, "capacity": 90)",
        .l12_tmax = 500,
        .l23_tmax = 500,
    }));
    // Same operation.  Prices are not compared: with the investment free,
    // one more MW at b3 in scenario 2 costs 10 $ of g1 plus 20 $ of l12
    // capacity per scenario-2 probability (0.5) = 50 $/MWh, while with
    // the investment fixed at the l12 limit the price is degenerate.
    tlsi_check_same(
        stoch.scenarios[0], run1.scenarios[0], /*with_duals=*/false);
    tlsi_check_same(
        stoch.scenarios[1], run2.scenarios[0], /*with_duals=*/false);
    CHECK(stoch.scenarios[1].lmp3 == doctest::Approx(50.0));
    CHECK(run2.obj == doctest::Approx(900.0));
    CHECK(stoch.obj
          == doctest::Approx(capex + (0.5 * run1.obj) + (0.5 * run2.obj)));
  }
}

// ── (6) LinDistFlow: parallel feeder lines ──────────────────────────

namespace
{

[[nodiscard]] std::string tlsi_ldf_json(int num_scenarios,
                                        std::string_view la_extra,
                                        bool with_la)
{
  std::string out = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "network_model": "lindistflow",
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [{ "uid": 1, "first_block": 0, "count_block": 1 }],
      "scenario_array": [)";
  if (num_scenarios == 1) {
    out += R"({ "uid": 1, "probability_factor": 1 })";
  } else {
    out += R"({ "uid": 1, "probability_factor": 0.5 },
              { "uid": 2, "probability_factor": 0.5 })";
  }
  out += R"(]
    },
    "system": {
      "name": "outage_ldf",
      "bus_array": [
        { "uid": 1, "name": "src", "voltage": 12.47,
          "reference_theta": 0.0, "reference_voltage": 1.0 },
        { "uid": 2, "name": "b2", "voltage": 12.47,
          "vmin_pu": 0.95, "vmax_pu": 1.05 }
      ],
      "generator_array": [
        { "uid": 1, "name": "grid", "bus": "src", "pmin": 0, "pmax": 100,
          "gcost": 50, "qmin": -100, "qmax": 100 },
        { "uid": 2, "name": "dg", "bus": "b2", "pmin": 0, "pmax": 5,
          "gcost": 200, "capacity": 5, "qmin": -5, "qmax": 5 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d2", "bus": "b2", "lmax": [[4.0]],
          "power_factor": 0.95 }
      ],
      "line_array": [)";
  if (with_la) {
    out += R"(
        { "uid": 1, "name": "la", "bus_a": "src", "bus_b": "b2",
          "voltage": 12.47, "resistance": 0.5, "reactance": 1.0,
          "tmax_ab": 3, "tmax_ba": 3)";
    out += la_extra;
    out += " },";
  }
  out += R"(
        { "uid": 2, "name": "lb", "bus_a": "src", "bus_b": "b2",
          "voltage": 12.47, "resistance": 0.5, "reactance": 1.0,
          "tmax_ab": 3, "tmax_ba": 3 }
      ]
    }
  })";
  return out;
}

struct LdfResult
{
  double obj {0.0};
  std::vector<double> flow_lb;
  std::vector<double> flow_total;  ///< la + lb (the split is degenerate)
};

[[nodiscard]] LdfResult tlsi_ldf_solve(const std::string& json)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  LdfResult res {.obj = li.get_obj_value(), .flow_lb = {}, .flow_total = {}};
  const auto sol = li.get_col_sol();
  const auto& stage = sys.phase().stages()[0];
  const auto buid = stage.blocks()[0].uid();
  for (const auto& scenario : sys.scene().scenarios()) {
    double total = 0.0;
    for (const auto& line : sys.elements<LineLP>()) {
      const auto f = tlsi_flow(line, scenario, stage, buid, sol);
      total += f;
      if (line.line().name == "lb") {
        res.flow_lb.push_back(f);
      }
    }
    res.flow_total.push_back(total);
  }
  return res;
}

}  // namespace

TEST_CASE("Line scenario_in_service under LinDistFlow")  // NOLINT
{
  const auto stoch = tlsi_ldf_solve(tlsi_ldf_json(
      2, R"(, "scenario_in_service": [[[1]], [[0]]])", /*with_la=*/true));
  const auto both = tlsi_ldf_solve(tlsi_ldf_json(1, "", /*with_la=*/true));
  const auto one = tlsi_ldf_solve(tlsi_ldf_json(1, "", /*with_la=*/false));
  REQUIRE(stoch.flow_lb.size() == 2);
  // Two lines carry the 4 MW; one line (3 MW limit) forces the DG on.
  CHECK(one.obj > both.obj);
  // Two identical parallel lines split the flow arbitrarily (the drop
  // rows only tie r·P + x·Q of each line), so compare the total.
  CHECK(stoch.flow_total[0]
        == doctest::Approx(both.flow_total[0]).epsilon(1e-7));
  CHECK(stoch.flow_lb[1] == doctest::Approx(one.flow_lb[0]).epsilon(1e-7));
  CHECK(stoch.flow_total[1] == doctest::Approx(stoch.flow_lb[1]));
  CHECK(stoch.obj
        == doctest::Approx((0.5 * both.obj) + (0.5 * one.obj)).epsilon(1e-9));
}
