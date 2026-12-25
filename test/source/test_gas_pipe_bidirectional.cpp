// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_gas_pipe_bidirectional.cpp
 * @brief     GasPipe.bidirectional: signed flow without a reverse arc
 *            (#1157)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `weymouth_mode: none` pipe carries a → b only unless
 * `bidirectional: true`, which makes its flow one signed column in
 * [−fmax, fmax].  Checks, on a three-node line fed in the middle
 * (A ← B → C, the LNG-station pattern of the issue):
 *
 *   * reverse flow: the one-way A → B arc leaves A unserved, the
 *     bidirectional one carries −30 (hand values: 34 000 vs 7 000 USD);
 *   * cost symmetry: declaring the pipe B → A, or one bidirectional pipe
 *     vs a manual forward / reverse pair, gives the same objective;
 *   * parity: `bidirectional` unset and the mode's default spelled out
 *     build the same LP (bounds, costs, row bounds) for none, radial and
 *     linearized;
 *   * linearized + `bidirectional: false` is one-way, radial + `true`
 *     is an LP build error (and a validate_planning error).
 */

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gas_demand_lp.hpp>
#include <gtopt/gas_pipe_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// A ← B → C: the supply sits at B (100 USD/km³), loads at A (30) and
/// C (40), shed at 1000 USD/km³.  Both pipes capacity-only.
constexpr std::string_view kGpbLine = R"({
 "name":"gpb_line","bus_array":[{"uid":1,"name":"B0"}],
 "gas_node_array":[
  {"uid":1,"name":"A","pmin":30,"pmax":60},
  {"uid":2,"name":"B","pmin":30,"pmax":60},
  {"uid":3,"name":"C","pmin":30,"pmax":60}],
 "gas_supply_array":[{"uid":1,"name":"SUP","gas_node":"B","fmax":1000,
   "cost":100}],
 "gas_demand_array":[
  {"uid":1,"name":"DA","gas_node":"A","load":30,"fail_cost":1000},
  {"uid":2,"name":"DC","gas_node":"C","load":40,"fail_cost":1000}],
 "gas_pipe_array":[
  {"uid":1,"name":"P_AB","gas_node_a":"A","gas_node_b":"B",
   "weymouth_mode":"none","fmax":300},
  {"uid":2,"name":"P_BC","gas_node_a":"B","gas_node_b":"C",
   "weymouth_mode":"none","fmax":300}]})";

/// Two-node pressure-coupled pipe S → T (radial or linearized variants).
constexpr std::string_view kGpbPressure = R"({
 "name":"gpb_pressure","bus_array":[{"uid":1,"name":"B0"}],
 "gas_node_array":[
  {"uid":1,"name":"S","pmin":30,"pmax":60,"pressure_cost":-0.0001},
  {"uid":2,"name":"T","pmin":30,"pmax":60,"pressure_cost":-0.0001}],
 "gas_supply_array":[{"uid":1,"name":"SUP","gas_node":"S","fmax":1000,
   "cost":100}],
 "gas_demand_array":[
  {"uid":1,"name":"DT","gas_node":"T","load":50,"fail_cost":1000}],
 "gas_pipe_array":[
  {"uid":1,"name":"S_T","gas_node_a":"S","gas_node_b":"T","length":50,
   "diameter":406,"fmax":300,"segments":8,"reference_flow":50}]})";

[[nodiscard]] Simulation gpb_simulation()
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
  };
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 1,
      },
  };
  sim.scenario_array = {
      {.uid = Uid {1}},
  };
  return sim;
}

[[nodiscard]] PlanningOptions gpb_options()
{
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1000.0;
  return popts;
}

/// The LP as built: column bounds and costs, row bounds.
struct GpbSnapshot
{
  std::vector<double> col_low;
  std::vector<double> col_upp;
  std::vector<double> col_cost;
  std::vector<double> row_low;
  std::vector<double> row_upp;
};

struct GpbSolution
{
  bool optimal {false};
  double obj {0.0};
  double unserved {0.0};
  std::map<std::string, double> flow;
  /// Lower bound of each pipe's flow column.
  std::map<std::string, double> flow_low;
  GpbSnapshot lp;
};

[[nodiscard]] std::vector<double> gpb_copy(const auto& view)
{
  std::vector<double> out;
  out.reserve(view.size());
  for (std::size_t i = 0; i < view.size(); ++i) {
    out.push_back(view[i]);
  }
  return out;
}

[[nodiscard]] GpbSolution gpb_solve(const System& sys)
{
  const auto simulation = gpb_simulation();
  const PlanningOptionsLP options(gpb_options());
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(sys, simulation_lp);
  auto&& li = system_lp.linear_interface();
  GpbSolution out;
  out.lp = GpbSnapshot {
      .col_low = gpb_copy(li.get_col_low()),
      .col_upp = gpb_copy(li.get_col_upp()),
      .col_cost = gpb_copy(li.get_col_cost()),
      .row_low = gpb_copy(li.get_row_low()),
      .row_upp = gpb_copy(li.get_row_upp()),
  };
  const auto& scenario = system_lp.scene().scenarios()[0];
  const auto& stage = system_lp.phase().stages()[0];
  for (const auto& pipe : system_lp.elements<GasPipeLP>()) {
    for (const auto& [buid, col] : pipe.flow_cols_at(scenario, stage)) {
      out.flow_low[pipe.gas_pipe().name] = out.lp.col_low[to_size(col)];
    }
  }
  const auto result = li.resolve();
  if (!result.has_value() || result.value() != 0) {
    return out;
  }
  out.optimal = true;
  out.obj = li.get_obj_value();
  const auto sol = li.get_col_sol();
  for (const auto& pipe : system_lp.elements<GasPipeLP>()) {
    for (const auto& [buid, col] : pipe.flow_cols_at(scenario, stage)) {
      out.flow[pipe.gas_pipe().name] = sol[col];
    }
  }
  for (const auto& gd : system_lp.elements<GasDemandLP>()) {
    for (const auto& [buid, col] : gd.fail_cols_at(scenario, stage)) {
      out.unserved += sol[col];
    }
  }
  return out;
}

void gpb_check_same_lp(const GpbSnapshot& a, const GpbSnapshot& b)
{
  const auto same =
      [](const std::vector<double>& x, const std::vector<double>& y)
  {
    REQUIRE(x.size() == y.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
      CAPTURE(i);
      CAPTURE(x[i]);
      CAPTURE(y[i]);
      // Unbounded sides are ±inf: Approx(inf) never matches inf
      // (|inf − inf| is NaN), so equal values pass first.
      CHECK((x[i] == y[i] || x[i] == doctest::Approx(y[i])));
    }
  };
  same(a.col_low, b.col_low);
  same(a.col_upp, b.col_upp);
  same(a.col_cost, b.col_cost);
  same(a.row_low, b.row_low);
  same(a.row_upp, b.row_upp);
}

[[nodiscard]] LpBuildErrorInfo gpb_build_error(const System& sys)
{
  const auto simulation = gpb_simulation();
  const PlanningOptionsLP options(gpb_options());
  SimulationLP simulation_lp(simulation, options);
  try {
    const SystemLP system_lp(sys, simulation_lp);
  } catch (const LpBuildError& err) {
    return err.info();
  }
  FAIL("expected an LpBuildError");
  return LpBuildErrorInfo {};
}

}  // namespace

TEST_CASE("GasPipe bidirectional - none pipe carries reverse flow")  // NOLINT
{
  auto sys = test_json::system_from_json(kGpbLine);

  SUBCASE("one-way (unset): A is cut off behind the A -> B arc")
  {
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.flow.at("P_AB") == doctest::Approx(0.0));
    CHECK(s.flow.at("P_BC") == doctest::Approx(40.0));
    CHECK(s.unserved == doctest::Approx(30.0));
    // 30 shed at 1000 + 40 bought at 100.
    CHECK(s.obj == doctest::Approx(34000.0));
    CHECK(s.flow_low.at("P_AB") == doctest::Approx(0.0));
  }

  SUBCASE("bidirectional: B -> A as a negative flow")
  {
    sys.gas_pipe_array[0].bidirectional = true;
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.flow_low.at("P_AB") == doctest::Approx(-300.0));
    CHECK(s.flow.at("P_AB") == doctest::Approx(-30.0));
    CHECK(s.flow.at("P_BC") == doctest::Approx(40.0));
    CHECK(s.unserved == doctest::Approx(0.0));
    CHECK(s.obj == doctest::Approx(7000.0));
  }

  SUBCASE("bidirectional forward flow stays positive")
  {
    sys.gas_pipe_array[1].bidirectional = true;
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.flow.at("P_BC") == doctest::Approx(40.0));
  }

  SUBCASE("the capacity binds in both directions")
  {
    sys.gas_pipe_array[0].bidirectional = true;
    sys.gas_pipe_array[0].fmax = 10.0;
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.flow.at("P_AB") == doctest::Approx(-10.0));
    CHECK(s.unserved == doctest::Approx(20.0));
  }
}

TEST_CASE("GasPipe bidirectional - cost symmetry")  // NOLINT
{
  const auto base = test_json::system_from_json(kGpbLine);

  // Reference: the pipe declared in the direction the gas flows.
  auto forward = base;
  forward.gas_pipe_array[0].gas_node_a = Name {"B"};
  forward.gas_pipe_array[0].gas_node_b = Name {"A"};
  const auto f = gpb_solve(forward);
  REQUIRE(f.optimal);
  CHECK(f.flow.at("P_AB") == doctest::Approx(30.0));

  SUBCASE("declared against the flow, bidirectional: mirrored flow")
  {
    auto sys = base;
    sys.gas_pipe_array[0].bidirectional = true;
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.obj == doctest::Approx(f.obj));
    CHECK(s.flow.at("P_AB") == doctest::Approx(-f.flow.at("P_AB")));
  }

  SUBCASE("declared with the flow, bidirectional: same as one-way")
  {
    auto sys = forward;
    sys.gas_pipe_array[0].bidirectional = true;
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.obj == doctest::Approx(f.obj));
    CHECK(s.flow.at("P_AB") == doctest::Approx(f.flow.at("P_AB")));
  }

  SUBCASE("one bidirectional pipe = a manual forward / reverse pair")
  {
    auto pair = base;
    auto rev = pair.gas_pipe_array[0];
    rev.uid = Uid {3};
    rev.name = "P_BA";
    rev.gas_node_a = Name {"B"};
    rev.gas_node_b = Name {"A"};
    pair.gas_pipe_array.push_back(rev);
    const auto p = gpb_solve(pair);
    REQUIRE(p.optimal);

    auto one = base;
    one.gas_pipe_array[0].bidirectional = true;
    const auto s = gpb_solve(one);
    REQUIRE(s.optimal);
    CHECK(s.obj == doctest::Approx(p.obj));
    CHECK(s.flow.at("P_AB")
          == doctest::Approx(p.flow.at("P_AB") - p.flow.at("P_BA")));
    // One column per block instead of two.
    CHECK(s.lp.col_low.size() + 1 == p.lp.col_low.size());
  }
}

TEST_CASE("GasPipe bidirectional - unset keeps the LP")  // NOLINT
{
  SUBCASE("none: unset = false")
  {
    const auto sys = test_json::system_from_json(kGpbLine);
    auto spelled = sys;
    for (auto& p : spelled.gas_pipe_array) {
      p.bidirectional = false;
    }
    const auto a = gpb_solve(sys);
    const auto b = gpb_solve(spelled);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    gpb_check_same_lp(a.lp, b.lp);
    CHECK(a.obj == doctest::Approx(b.obj));
  }

  SUBCASE("radial: unset = false")
  {
    const auto sys = test_json::system_from_json(kGpbPressure);
    auto spelled = sys;
    spelled.gas_pipe_array[0].bidirectional = false;
    const auto a = gpb_solve(sys);
    const auto b = gpb_solve(spelled);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    gpb_check_same_lp(a.lp, b.lp);
    CHECK(a.flow_low.at("S_T") == doctest::Approx(0.0));
    CHECK(a.obj == doctest::Approx(b.obj));
  }

  SUBCASE("linearized: unset = true")
  {
    auto sys = test_json::system_from_json(kGpbPressure);
    sys.gas_pipe_array[0].weymouth_mode = Name {"linearized"};
    auto spelled = sys;
    spelled.gas_pipe_array[0].bidirectional = true;
    const auto a = gpb_solve(sys);
    const auto b = gpb_solve(spelled);
    REQUIRE(a.optimal);
    REQUIRE(b.optimal);
    gpb_check_same_lp(a.lp, b.lp);
    CHECK(a.flow_low.at("S_T") == doctest::Approx(-300.0));
    CHECK(a.obj == doctest::Approx(b.obj));
  }
}

TEST_CASE("GasPipe bidirectional - pressure modes")  // NOLINT
{
  SUBCASE("linearized + false: one-way [0, fmax]")
  {
    auto sys = test_json::system_from_json(kGpbPressure);
    sys.gas_pipe_array[0].weymouth_mode = Name {"linearized"};
    sys.gas_pipe_array[0].bidirectional = false;
    const auto s = gpb_solve(sys);
    REQUIRE(s.optimal);
    CHECK(s.flow_low.at("S_T") == doctest::Approx(0.0));
    CHECK(s.flow.at("S_T") >= -1e-9);
  }

  SUBCASE("radial + true: LP build error names the field")
  {
    auto sys = test_json::system_from_json(kGpbPressure);
    sys.gas_pipe_array[0].bidirectional = true;
    const auto info = gpb_build_error(sys);
    CHECK(info.class_name == "GasPipe");
    CHECK(info.field == "bidirectional");
  }
}

TEST_CASE("GasPipe bidirectional - JSON round trip")  // NOLINT
{
  const auto sys = test_json::system_from_json(R"({
 "name":"gpb_json","gas_node_array":[{"uid":1,"name":"A"},
  {"uid":2,"name":"B"}],
 "gas_pipe_array":[{"uid":1,"name":"P","gas_node_a":"A",
  "gas_node_b":"B","weymouth_mode":"none","fmax":10,
  "bidirectional":true}]})");
  REQUIRE(sys.gas_pipe_array.size() == 1);
  CHECK(sys.gas_pipe_array[0].bidirectional.value_or(false));
  CHECK(sys.gas_pipe_array[0].is_bidirectional(GasWeymouthMode::none));
  GasPipe unset;
  CHECK_FALSE(unset.is_bidirectional(GasWeymouthMode::none));
  CHECK_FALSE(unset.is_bidirectional(GasWeymouthMode::radial));
  CHECK(unset.is_bidirectional(GasWeymouthMode::linearized));
}
