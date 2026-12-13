// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_user_constraint.cpp
 * @brief     `bus.vsq` and `generator.qgen` in user constraints under
 *            `network_model = "lindistflow"`
 *
 * Three-bus radial feeder s —l1→ m —l2→ b at 10 kV, r = 1 Ω, x = 2 Ω
 * per line, so kr = 2r/V² = 0.02 and kx = 2x/V² = 0.04 [p.u.²/MW].
 * The slack s holds w = 1.  A 1 MW load at b with power factor 0.8
 * (Q = 0.75 MVAr) and no local reactive support gives the closed form
 *   w_m = 1 − kr·P − kx·Q = 1 − 0.02 − 0.03 = 0.95,
 *   w_b = w_m − 0.05 = 0.90,
 * and every expected value below follows from it.
 */

#include <algorithm>
#include <format>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace ldf_user_constraint
{
namespace
{

/// The feeder with optional extra generators and user constraints.
std::string feeder3_json(const std::string& gens, const std::string& ucs)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf3",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "m", "voltage": 10}},
      {{"uid": 3, "name": "b", "voltage": 10}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 3, "lmax": 1.0, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}},
      {{"uid": 2, "name": "l2", "bus_a": 2, "bus_b": 3, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}}
    ]{}
  }}
}})",
      gens,
      ucs);
}

std::string uc_array(const std::string& expression)
{
  return std::format(
      R"(,
    "user_constraint_array": [
      {{"uid": 1, "name": "uc", "expression": "{}"}}
    ])",
      expression);
}

/// A reactive-only compensator at bus m (its P is never dispatched: it
/// costs more than the source).
constexpr auto kComp = R"(,
      {"uid": 2, "name": "comp", "bus": 2, "gcost": 500, "pmax": 1,
        "qmin": -1, "qmax": 1})";

struct Solved
{
  double obj {};
  double w_m {};
  double w_b {};
  double qgen {};
  double served {};
};

Solved solve3(const std::string& json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  auto res = lp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(lp.is_optimal());
  Solved s;
  s.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& bus : system_lp.elements<BusLP>()) {
    if (const auto col = bus.lookup_vsq_col(scenario, stage, buid)) {
      if (bus.uid() == Uid {2}) {
        s.w_m = sol[*col];
      } else if (bus.uid() == Uid {3}) {
        s.w_b = sol[*col];
      }
    }
  }
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    const auto& q = gen.qgen_cols_at(scenario, stage);
    if (const auto it = q.find(buid); gen.uid() == Uid {2} && it != q.end()) {
      s.qgen = sol[it->second];
    }
  }
  // Lossless lines: the served load is the slack's active output.
  for (const auto& gen : system_lp.elements<GeneratorLP>()) {
    if (gen.uid() == Uid {1}) {
      if (const auto col = gen.lookup_generation_col(scenario, stage, buid)) {
        s.served = sol[*col];
      }
    }
  }
  return s;
}

/// One LP row: bounds and sorted (column, coefficient) entries.
using RowKey = std::tuple<double, double, std::vector<std::pair<int, double>>>;

struct LpShape
{
  std::vector<double> col_low;
  std::vector<double> col_upp;
  std::vector<double> col_cost;
  std::vector<RowKey> rows;  ///< sorted
};

LpShape lp_shape(const std::string& json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  LpShape shape;
  const auto lo = lp.get_col_low_raw();
  const auto up = lp.get_col_upp_raw();
  const auto cost = lp.get_col_cost_raw();
  shape.col_low.assign(lo.begin(), lo.end());
  shape.col_upp.assign(up.begin(), up.end());
  shape.col_cost.assign(cost.begin(), cost.end());
  const auto nrows = lp.get_numrows();
  const auto rlo = lp.get_row_low_raw();
  const auto rup = lp.get_row_upp_raw();
  const auto rows = lp.get_rows_raw(0, nrows);
  for (std::size_t r = 0; r < rows.size(); ++r) {
    std::vector<std::pair<int, double>> entries;
    const auto cols = rows.cols(r);
    const auto vals = rows.vals(r);
    entries.reserve(cols.size());
    for (std::size_t k = 0; k < cols.size(); ++k) {
      entries.emplace_back(cols[k], vals[k]);
    }
    std::ranges::sort(entries);
    shape.rows.emplace_back(rlo[r], rup[r], std::move(entries));
  }
  std::ranges::sort(shape.rows);
  return shape;
}

}  // namespace
}  // namespace ldf_user_constraint

using namespace ldf_user_constraint;

TEST_CASE("LinDistFlow user constraint over bus.vsq")  // NOLINT
{
  SUBCASE("without the constraint: closed-form voltages")
  {
    const auto s = solve3(feeder3_json("", ""));
    CHECK(s.w_m == doctest::Approx(0.95));
    CHECK(s.w_b == doctest::Approx(0.90));
    CHECK(s.served == doctest::Approx(1.0));
    CHECK(s.obj == doctest::Approx(50.0));
  }

  SUBCASE("bus('b').vsq >= 0.95 binds: the load is curtailed to 0.5 MW")
  {
    // w_b = 1 − 0.1·served ≥ 0.95 → served ≤ 0.5; the other 0.5 MW is
    // unserved at 1000 $/MWh: obj = 0.5·50 + 0.5·1000 = 525.
    const auto s = solve3(feeder3_json("", uc_array("bus('b').vsq >= 0.95")));
    CHECK(s.w_b == doctest::Approx(0.95));
    CHECK(s.w_m == doctest::Approx(0.975));
    CHECK(s.served == doctest::Approx(0.5));
    CHECK(s.obj == doctest::Approx(525.0));
  }

  SUBCASE("a row over vsq of two buses (the drop of line l2)")
  {
    // w_m − w_b ≤ 0.025 → 0.05·served ≤ 0.025 → served ≤ 0.5.
    const auto s = solve3(
        feeder3_json("", uc_array("bus('m').vsq - bus('b').vsq <= 0.025")));
    CHECK(s.served == doctest::Approx(0.5));
    CHECK(s.w_m - s.w_b == doctest::Approx(0.025));
  }
}

TEST_CASE("LinDistFlow user constraint over generator.qgen")  // NOLINT
{
  // qgen fixed at 0.5 MVAr at m: l1 carries Q = 0.25, l2 Q = 0.75, so
  // w_m = 1 − 0.02 − 0.04·0.25 = 0.97, w_b = 0.97 − 0.05 = 0.92.
  const auto s =
      solve3(feeder3_json(kComp, uc_array("generator('comp').qgen = 0.5")));
  CHECK(s.qgen == doctest::Approx(0.5));
  CHECK(s.w_m == doctest::Approx(0.97));
  CHECK(s.w_b == doctest::Approx(0.92));
  CHECK(s.obj == doctest::Approx(50.0));

  SUBCASE("a voltage floor served by the compensator's qgen")
  {
    // w_b = 0.90 + 0.04·qgen ≥ 0.93 → qgen ≥ 0.75 MVAr; no curtailment.
    const auto t =
        solve3(feeder3_json(kComp, uc_array("bus('b').vsq >= 0.93")));
    CHECK(t.served == doctest::Approx(1.0));
    CHECK(t.obj == doctest::Approx(50.0));
    CHECK(t.qgen >= 0.75 - 1e-9);
    CHECK(t.w_b == doctest::Approx(0.90 + (0.04 * t.qgen)));
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow bus.vsq / qgen registration leaves the LP unchanged")
{
  // The registration adds no column and no row: the LP with a user
  // constraint over vsq / qgen is the LP without it plus that one row.
  const auto base = lp_shape(feeder3_json(kComp, ""));
  const auto with_uc = lp_shape(feeder3_json(
      kComp, uc_array("bus('b').vsq + generator('comp').qgen >= 0")));
  CHECK(with_uc.col_low == base.col_low);
  CHECK(with_uc.col_upp == base.col_upp);
  CHECK(with_uc.col_cost == base.col_cost);
  REQUIRE(with_uc.rows.size() == base.rows.size() + 1);
  CHECK(std::ranges::includes(with_uc.rows, base.rows));

  // Building the same LP twice is deterministic (the identity the
  // byte-identical LP comparison across builds relies on).
  const auto again = lp_shape(feeder3_json(kComp, ""));
  CHECK(again.rows == base.rows);
  CHECK(again.col_cost == base.col_cost);
}
