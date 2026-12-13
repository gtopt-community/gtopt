// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_tie_cycle.cpp
 * @brief     Cycles of zero-impedance ties (`tie_cycle_mode`, #1035)
 *
 * A zero-impedance tie keeps a free, costless flow column in both bus
 * balances (`tiny_reactance_mode = tie`).  Two parallel ties, or a loop
 * of ties, admit a free circulating flow: the LP is degenerate and the
 * reported flows are arbitrary (Santiago: 9,999 MW each way on the TAP
 * BATUCO double tie).  `tie_cycle_mode = split` (default) adds one row
 * per tie cycle and block, `Σ ε_e f_e / w_e = 0`, which makes the tie
 * flows unique: parallel ties share in proportion to their ratings.
 *
 * Networks (1 block unless stated):
 *
 *   g1 (10 $/MWh) @ b1 ──l12 (x 0.1, 500 MW)── b2 ══ties══ b3 ── d3
 *
 * and a triangle of ties b2–b3–b4 with a cheap unit at b4.
 */

#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/ac_network.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/kirchhoff_tie_cycle.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// Per (stage index, line name): signed a → b flow [MW].
using Flows = std::map<std::pair<std::size_t, std::string>, double>;

struct Solved
{
  double obj {0.0};
  Flows flow {};
  /// Per (stage index, bus name): balance dual of the first block.
  std::map<std::pair<std::size_t, std::string>, double> lmp {};
  std::size_t split_rows {0};  ///< rows named Kirchhoff/tie_split*
  std::size_t rows {0};
};

/// Two-stage planning around @p lines / @p extra (JSON fragments).
[[nodiscard]] std::string case_json(const std::string& model_opts,
                                    const std::string& buses,
                                    const std::string& gens,
                                    const std::string& demands,
                                    const std::string& lines,
                                    int stages = 1)
{
  const std::string stage_array = stages == 1
      ? std::string {R"([{"uid": 1, "first_block": 0, "count_block": 1}])"}
      : std::string {R"([{"uid": 1, "first_block": 0, "count_block": 1},
                         {"uid": 2, "first_block": 1, "count_block": 1}])"};
  const std::string block_array = stages == 1
      ? std::string {R"([{"uid": 1, "duration": 1}])"}
      : std::string {
            R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])"};
  return std::format(
      R"({{"options": {{"annual_discount_rate": 0.0,
           "output_format": "csv", "output_compression": "uncompressed",
           "model_options": {{"use_single_bus": false,
             "use_kirchhoff": true, "use_line_losses": false,
             "scale_objective": 1, "demand_fail_cost": 1000{}}}}},
         "simulation": {{"block_array": {},
           "stage_array": {},
           "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
         "system": {{"name": "tie_cycle", "bus_array": [{}],
           "generator_array": [{}], "demand_array": [{}],
           "line_array": [{}]}}}})",
      model_opts,
      block_array,
      stage_array,
      buses,
      gens,
      demands,
      lines);
}

[[nodiscard]] Solved solve(const std::string& json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.row_with_names = true;
  PlanningLP planning_lp(std::move(planning), flat_opts);
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());

  auto& sys_lp = planning_lp.systems().front().front();
  auto& li = sys_lp.linear_interface();
  const auto& sim = sys_lp.system_context().simulation();
  const auto& scenario = sim.scenarios().front();
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();

  Solved out;
  out.obj = li.get_obj_value();
  out.rows = static_cast<std::size_t>(li.get_numrows());
  li.materialize_labels();
  for (const auto& name : li.row_index_to_name()) {
    if (name.contains("tie_split")) {
      ++out.split_rows;
    }
  }
  for (std::size_t si = 0; si < sim.stages().size(); ++si) {
    const auto& stage = sim.stages()[si];
    const auto buid = stage.blocks().front().uid();
    for (const auto& line : sys_lp.elements<LineLP>()) {
      double f = 0.0;
      const auto add = [&](const auto& m, double sign)
      {
        if (const auto it = m.find(buid); it != m.end()) {
          f += sign * sol[it->second];
        }
      };
      add(line.flowp_cols_at(scenario, stage), +1.0);
      add(line.flown_cols_at(scenario, stage), -1.0);
      add(line.flows_cols_at(scenario, stage), +1.0);
      out.flow[{si, line.line().name}] = f;
    }
    for (const auto& bus : sys_lp.elements<BusLP>()) {
      if (!bus.is_active(stage)) {
        continue;
      }
      out.lmp[{si, bus.bus().name}] =
          dual[bus.balance_rows_at(scenario, stage).at(buid)];
    }
  }
  return out;
}

constexpr auto kBuses3 = R"({"uid": 1, "name": "b1"},
  {"uid": 2, "name": "b2"}, {"uid": 3, "name": "b3"})";
constexpr auto kGen1 = R"({"uid": 1, "name": "g1", "bus": "b1",
  "pmin": 0, "pmax": 1000, "gcost": 10, "capacity": 1000})";

/// b1 –l12– b2 with two ties b2 = b3 (ratings @p w1, @p w2) and a load
/// of @p load MW at b3.
[[nodiscard]] std::string double_tie(const std::string& mode,
                                     double w1,
                                     double w2,
                                     double load,
                                     const std::string& tie_extra = {})
{
  const auto lines = std::format(
      R"({{"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 1000, "tmax_ba": 1000}},
        {{"uid": 2, "name": "t1", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0, "tmax_ab": {}, "tmax_ba": {}{}}},
        {{"uid": 3, "name": "t2", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0, "tmax_ab": {}, "tmax_ba": {}{}}})",
      w1,
      w1,
      tie_extra,
      w2,
      w2,
      tie_extra);
  return case_json(std::format(R"(, "tie_cycle_mode": "{}")", mode),
                   kBuses3,
                   kGen1,
                   std::format(R"({{"uid": 1, "name": "d3", "bus": "b3",
                                   "lmax": [[{}]]}})",
                               load),
                   lines);
}

}  // namespace

TEST_CASE("tie_cycle_mode: option parse and default")  // NOLINT
{
  PlanningOptions po;
  CHECK(PlanningOptionsLP {po}.tie_cycle_mode() == TieCycleMode::split);
  po.model_options.tie_cycle_mode = "keep";
  CHECK(PlanningOptionsLP {po}.tie_cycle_mode() == TieCycleMode::keep);
  po.model_options.tie_cycle_mode = "bogus";
  CHECK(PlanningOptionsLP {po}.tie_cycle_mode() == TieCycleMode::split);
  ModelOptions a;
  ModelOptions b;
  b.tie_cycle_mode = "keep";
  a.merge(b);
  CHECK(a.tie_cycle_mode.value_or("") == "keep");
}

TEST_CASE("tie cycle split: two parallel ties share equally")  // NOLINT
{
  const auto split = solve(double_tie("split", 9999, 9999, 150));
  const auto keep = solve(double_tie("keep", 9999, 9999, 150));

  CHECK(split.split_rows == 1);
  CHECK(keep.split_rows == 0);
  CHECK(split.rows == keep.rows + 1);

  // same optimum and the same LMPs
  CHECK(split.obj == doctest::Approx(keep.obj));
  for (const auto& [key, lmp] : keep.lmp) {
    CHECK(split.lmp.at(key) == doctest::Approx(lmp));
  }
  // the transfer is the same; under split it is shared, no circulation
  CHECK(keep.flow.at({0, "t1"}) + keep.flow.at({0, "t2"})
        == doctest::Approx(150.0));
  CHECK(split.flow.at({0, "t1"}) == doctest::Approx(75.0));
  CHECK(split.flow.at({0, "t2"}) == doctest::Approx(75.0));
  CHECK(split.flow.at({0, "l12"}) == doctest::Approx(150.0));
}

TEST_CASE("tie cycle split: shares by rating, summed capacity")  // NOLINT
{
  // 100 + 300 MW ties: 25 % / 75 %
  const auto part = solve(double_tie("split", 100, 300, 200));
  CHECK(part.flow.at({0, "t1"}) == doctest::Approx(50.0));
  CHECK(part.flow.at({0, "t2"}) == doctest::Approx(150.0));

  // the full 400 MW still passes (no capacity lost), same objective
  const auto full = solve(double_tie("split", 100, 300, 400));
  const auto full_keep = solve(double_tie("keep", 100, 300, 400));
  CHECK(full.obj == doctest::Approx(full_keep.obj));
  CHECK(full.obj == doctest::Approx(400.0 * 10.0));
  CHECK(full.flow.at({0, "t1"}) == doctest::Approx(100.0));
  CHECK(full.flow.at({0, "t2"}) == doctest::Approx(300.0));
}

TEST_CASE("tie cycle split: ties with a common phase shift")  // NOLINT
{
  // φ ≠ 0 does not change the free circulation (the flow has no KVL
  // term), so such ties are split as well; equal shifts are consistent.
  const auto split =
      solve(double_tie("split", 9999, 9999, 120, R"(, "phase_shift_deg": 5)"));
  const auto keep =
      solve(double_tie("keep", 9999, 9999, 120, R"(, "phase_shift_deg": 5)"));
  CHECK(split.split_rows == 1);
  CHECK(split.obj == doctest::Approx(keep.obj));
  CHECK(split.flow.at({0, "t1"}) == doctest::Approx(60.0));
  CHECK(split.flow.at({0, "t2"}) == doctest::Approx(60.0));
}

TEST_CASE("tie cycle split: triangle with load and unit on members")  // NOLINT
{
  // ties b2-b3, b3-b4, b4-b2 (equal ratings); b2 receives 90 MW over
  // l12, the 5 $/MWh unit at b4 gives 30 MW, the 120 MW load is at b3.
  // Equal-impedance network: potentials p3 = 0, p2 = 70, p4 = 50 →
  // f(b2→b3) = 70, f(b3→b4) = −50, f(b4→b2) = −20.
  const auto buses = std::string {kBuses3} + R"(, {"uid": 4, "name": "b4"})";
  const auto gens = std::string {kGen1} + R"(, {"uid": 2, "name": "g4",
      "bus": "b4", "pmin": 0, "pmax": 30, "gcost": 5, "capacity": 30})";
  const auto lines =
      std::string {R"({"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 1000, "tmax_ba": 1000},
        {"uid": 2, "name": "t23", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0, "tmax_ab": 500, "tmax_ba": 500},
        {"uid": 3, "name": "t34", "bus_a": "b3", "bus_b": "b4",
          "reactance": 0, "tmax_ab": 500, "tmax_ba": 500},
        {"uid": 4, "name": "t42", "bus_a": "b4", "bus_b": "b2",
          "reactance": 0, "tmax_ab": 500, "tmax_ba": 500})"};
  const auto demands =
      std::string {R"({"uid": 1, "name": "d3", "bus": "b3", "lmax": [[120]]})"};
  for (const auto* kmode : {"node_angle", "cycle_basis"}) {
    CAPTURE(kmode);
    const auto opts = std::format(R"(, "kirchhoff_mode": "{}")", kmode);
    const auto split = solve(case_json(opts, buses, gens, demands, lines));
    const auto keep = solve(case_json(
        opts + R"(, "tie_cycle_mode": "keep")", buses, gens, demands, lines));
    CHECK(split.split_rows == 1);
    CHECK(split.obj == doctest::Approx(keep.obj));
    for (const auto& [key, lmp] : keep.lmp) {
      CHECK(split.lmp.at(key) == doctest::Approx(lmp));
    }
    CHECK(split.flow.at({0, "t23"}) == doctest::Approx(70.0));
    CHECK(split.flow.at({0, "t34"}) == doctest::Approx(-50.0));
    CHECK(split.flow.at({0, "t42"}) == doctest::Approx(-20.0));
  }
}

TEST_CASE("tie cycle split: line activity per stage")  // NOLINT
{
  // stage 1: both ties in service (split row); stage 2: t2 out, t1
  // alone carries the load (a path: no cycle, no row)
  const auto lines =
      std::string {R"({"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 1000, "tmax_ba": 1000},
        {"uid": 2, "name": "t1", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0, "tmax_ab": 9999, "tmax_ba": 9999},
        {"uid": 3, "name": "t2", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0, "tmax_ab": 9999, "tmax_ba": 9999,
          "active": [1, 0]})"};
  const auto s = solve(case_json(
      {},
      kBuses3,
      kGen1,
      R"({"uid": 1, "name": "d3", "bus": "b3", "lmax": [[80], [80]]})",
      lines,
      2));
  CHECK(s.split_rows == 1);
  CHECK(s.flow.at({0, "t1"}) == doctest::Approx(40.0));
  CHECK(s.flow.at({0, "t2"}) == doctest::Approx(40.0));
  CHECK(s.flow.at({1, "t1"}) == doctest::Approx(80.0));
  CHECK(s.flow.at({1, "t2"}) == doctest::Approx(0.0));
}

TEST_CASE("tie cycle split: not under tiny_reactance_mode = dc")  // NOLINT
{
  // dc: X = 0 lines are DC links, not ties: no row (legacy LP)
  auto json = double_tie("split", 9999, 9999, 150);
  const auto pos = json.find(R"("tie_cycle_mode")");
  REQUIRE(pos != std::string::npos);
  json.insert(pos, R"("tiny_reactance_mode": "dc", )");
  const auto s = solve(json);
  CHECK(s.split_rows == 0);
  CHECK(s.flow.at({0, "t1"}) + s.flow.at({0, "t2"}) == doctest::Approx(150.0));
}

TEST_CASE("acpf merged_tie_flows: weighted loop split")  // NOLINT
{
  SUBCASE("parallel ties share by weight")
  {
    // buses 0 = 1 merged by two parallel ties 0-1 (weights 100, 300);
    // bus 1 sends 200 into the ties, bus 0 takes it
    const std::vector<int> bus_map {0, 0};
    const std::vector<acpf::LineBranch> ties {
        {.line = 0, .orig_from = 0, .orig_to = 1},
        {.line = 1, .orig_from = 0, .orig_to = 1},
    };
    const std::vector<double> net_out {-200.0, 200.0};
    const std::vector<double> w {100.0, 300.0};
    const auto f = acpf::merged_tie_flows(bus_map, ties, net_out, nullptr, w);
    REQUIRE(f.size() == 2);
    CHECK(f[0] == doctest::Approx(-50.0));
    CHECK(f[1] == doctest::Approx(-150.0));
    // without weights the loop tie carries 0 (unchanged legacy rule)
    const auto f0 = acpf::merged_tie_flows(bus_map, ties, net_out);
    CHECK(f0[0] + f0[1] == doctest::Approx(-200.0));
    CHECK((f0[0] == doctest::Approx(0.0) || f0[1] == doctest::Approx(0.0)));
  }
  SUBCASE("triangle, the LP split flows")
  {
    // the LP triangle above: bus 0 = b2 (sends 90), 1 = b3 (takes 120),
    // 2 = b4 (sends 30)
    const std::vector<int> bus_map {0, 0, 0};
    const std::vector<acpf::LineBranch> ties {
        {.line = 0, .orig_from = 0, .orig_to = 1},
        {.line = 1, .orig_from = 1, .orig_to = 2},
        {.line = 2, .orig_from = 2, .orig_to = 0},
    };
    const std::vector<double> net_out {90.0, -120.0, 30.0};
    const std::vector<double> w {500.0, 500.0, 500.0};
    const auto f = acpf::merged_tie_flows(bus_map, ties, net_out, nullptr, w);
    CHECK(f[0] == doctest::Approx(70.0));
    CHECK(f[1] == doctest::Approx(-50.0));
    CHECK(f[2] == doctest::Approx(-20.0));
    // unbounded ratings: equal weights, same flows
    const std::vector<double> winf(3, std::numeric_limits<double>::infinity());
    const auto g =
        acpf::merged_tie_flows(bus_map, ties, net_out, nullptr, winf);
    CHECK(g[0] == doctest::Approx(70.0));
  }
}

namespace
{

/// Solve @p json, then force tie @p tie's flow to at least @p forced MW
/// and solve again.  Returns {first objective, second objective or NaN
/// when the forced LP is not optimal}.
[[nodiscard]] std::pair<double, double> forced_circulation(
    const std::string& json, const std::string& tie, double forced)
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  PlanningLP planning_lp(std::move(planning), LpMatrixOptions {});
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto& sys_lp = planning_lp.systems().front().front();
  auto& li = sys_lp.linear_interface();
  const double obj0 = li.get_obj_value();
  const auto& sim = sys_lp.system_context().simulation();
  const auto& scenario = sim.scenarios().front();
  const auto& stage = sim.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& line : sys_lp.elements<LineLP>()) {
    if (line.line().name != tie) {
      continue;
    }
    const auto& m = line.flowp_cols_at(scenario, stage);
    REQUIRE(m.contains(buid));
    li.set_col_low(m.at(buid), forced);
  }
  const auto again = li.resolve();
  const bool ok = again.has_value() && li.is_optimal();
  return {obj0,
          ok ? li.get_obj_value() : std::numeric_limits<double>::quiet_NaN()};
}

/// LinDistFlow feeder: slack s –l1– m, two parallel 23 kV segments of
/// 0.000171 + j0.0003 Ω (LinDistFlow ties) m = b, 5 MW load at b.
[[nodiscard]] std::string ldf_double_tie(const std::string& mode)
{
  return std::format(
      R"({{"options": {{"annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": false,
      "network_model": "lindistflow", "use_line_losses": false,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "tie_cycle_mode": "{}"}}}},
  "simulation": {{"block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{"name": "ldf_double_tie",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 23, "reference_theta": 0}},
      {{"uid": 2, "name": "m", "voltage": 23}},
      {{"uid": 3, "name": "b", "voltage": 23}}],
    "generator_array": [{{"uid": 1, "name": "src", "bus": 1, "gcost": 50,
      "pmax": 100, "qmin": -100, "qmax": 100}}],
    "demand_array": [{{"uid": 1, "name": "d", "bus": 3, "lmax": 5,
      "power_factor": 0.8}}],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "resistance": 1.0,
        "reactance": 2.0, "tmax_ab": 100, "tmax_ba": 100}},
      {{"uid": 2, "name": "t1", "bus_a": 2, "bus_b": 3,
        "resistance": 0.000171, "reactance": 0.0003, "tmax_ab": 100,
        "tmax_ba": 100}},
      {{"uid": 3, "name": "t2", "bus_a": 2, "bus_b": 3,
        "resistance": 0.000171, "reactance": 0.0003, "tmax_ab": 100,
        "tmax_ba": 100}}]}}}})",
      mode);
}

}  // namespace

TEST_CASE(
    "tie cycle: circulation is free under keep, closed by split")  // NOLINT
{
  // The root cause (#1035), on both LP paths: forcing a 5,000 MW
  // circulation onto one tie of a parallel pair costs nothing under
  // `keep` (degenerate LP), and is impossible under `split`.
  SUBCASE("Kirchhoff tie (node_angle)")
  {
    const auto [k0, k1] =
        forced_circulation(double_tie("keep", 9999, 9999, 150), "t1", 5000);
    CHECK(k1 == doctest::Approx(k0));
    const auto [s0, s1] =
        forced_circulation(double_tie("split", 9999, 9999, 150), "t1", 5000);
    CHECK(s0 == doctest::Approx(k0));
    CHECK(std::isnan(s1));
  }
  SUBCASE("LinDistFlow tie")
  {
    const auto [k0, k1] = forced_circulation(ldf_double_tie("keep"), "t1", 50);
    CHECK(k1 == doctest::Approx(k0));
    const auto [s0, s1] = forced_circulation(ldf_double_tie("split"), "t1", 50);
    CHECK(s0 == doctest::Approx(k0));
    CHECK(std::isnan(s1));
    // and the split flows: 2.5 MW on each segment
    const auto s = solve(ldf_double_tie("split"));
    CHECK(s.split_rows == 2);  // P and Q
    CHECK(s.flow.at({0, "t1"}) == doctest::Approx(2.5));
    CHECK(s.flow.at({0, "t2"}) == doctest::Approx(2.5));
  }
}
