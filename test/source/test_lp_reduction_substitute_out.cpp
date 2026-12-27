// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_reduction_substitute_out.cpp
 * @brief     LP-shape audit: the `lp_reduction`
 *            substitute-outs of LngTerminal.delivery,
 *            AllowancePool.free_allocation and the Turbine capacity row.
 *
 * Every case builds the same planning twice — `lp_reduction` off (the
 * default, unreduced LP) and on — and checks
 *   * the exact row / column deltas,
 *   * no empty (dead) row or column in the reduced LP,
 *   * the same optimal objective and the same primal values of the
 *     surviving decision variables.
 */
#include <cstddef>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/allowance_pool_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/waterway_lp.hpp>

using namespace gtopt;

namespace test_lp_reduction_substitute_out
{
namespace
{

struct Shape
{
  std::size_t rows {0};
  std::size_t cols {0};
  std::size_t empty_rows {0};
  std::size_t empty_cols {0};
};

/// Row / column counts and the number of rows / columns without a
/// single non-zero (dense scan: the test LPs have a few dozen entries).
Shape lp_shape(const LinearInterface& li)
{
  Shape s;
  s.rows = static_cast<std::size_t>(li.get_numrows());
  s.cols = static_cast<std::size_t>(li.get_numcols());
  std::vector<bool> col_used(s.cols, false);
  for (std::size_t r = 0; r < s.rows; ++r) {
    bool row_used = false;
    for (std::size_t c = 0; c < s.cols; ++c) {
      if (li.get_coeff(RowIndex {static_cast<int>(r)},
                       ColIndex {static_cast<int>(c)})
          != 0.0)
      {
        row_used = true;
        col_used[c] = true;
      }
    }
    if (!row_used) {
      ++s.empty_rows;
    }
  }
  for (const bool u : col_used) {
    if (!u) {
      ++s.empty_cols;
    }
  }
  return s;
}

/// Wrap a `"system"` body and a `"simulation"` body in a planning JSON
/// with scale_objective 1 and the requested `lp_reduction`.
std::string planning_json(const std::string& simulation,
                          const std::string& system,
                          bool reduce)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1.0e5,
      "scale_objective": 1.0,
      "lp_reduction": {}
    }}
  }},
  "simulation": {},
  "system": {}
}})",
      reduce ? "true" : "false",
      simulation,
      system);
}

constexpr auto two_blocks_one_stage = R"({
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]
  })";

/// Generation of the generator named @p name in every block (stage 0).
std::vector<double> generation_of(const SystemLP& sys,
                                  const std::string& name,
                                  const ScaledView& sol)
{
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  std::vector<double> out;
  for (const auto& g : sys.elements<GeneratorLP>()) {
    if (g.object().name != name) {
      continue;
    }
    const auto& cols = g.lookup_generation_cols(scenario, stage);
    for (const auto& block : stage.blocks()) {
      const auto it = cols.find(block.uid());
      out.push_back(it == cols.end() ? 0.0 : sol[it->second]);
    }
  }
  return out;
}

// ── LngTerminal ────────────────────────────────────────────────────────

/// Demand 120 MW; `gas` (1 $/MWh) burns 1 m³/MWh from `tank`, which
/// receives 300 m³ in the stage (100 m³/h) at 2 $/m³; `backup` costs
/// 1000 $/MWh.  The tank starts empty, so the delivery caps the gas
/// burn at 100 MW in both blocks: gas = 100 + 200 MWh,
/// backup = 20 + 40 MWh, obj = 300 + 60000 + 600 = 60900.
std::string_view lng_system()
{
  return R"({
    "name": "lng_fold",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 120}],
    "generator_array": [
      {"uid": 1, "name": "gas", "bus": 1, "gcost": 1, "capacity": 100},
      {"uid": 2, "name": "backup", "bus": 1, "gcost": 1000, "capacity": 500}
    ],
    "lng_terminal_array": [{
      "uid": 1, "name": "tank", "emin": 0, "emax": 10000, "eini": 0,
      "annual_standing_loss": 0, "delivery": 300, "delivery_cost": 2,
      "generators": [{"generator": 1, "heat_rate": 1.0}]
    }]
  })";
}

constexpr auto pool_simulation = R"({
  "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
  "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                  {"uid": 2, "first_block": 1, "count_block": 1}],
  "scenario_array": [{"uid": 1}]
})";

constexpr auto pool_system = R"({
  "name": "pool_fold",
  "bus_array": [{"uid": 1, "name": "b1"}],
  "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 10}],
  "generator_array": [
    {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100}
  ],
  "allowance_pool_array": [{
    "uid": 1, "name": "co2", "emin": 0, "emax": 1000, "eini": 100,
    "efin": 250, "delivery": 50,
    "use_state_variable": true, "auction_price": 3
  }]
})";

constexpr auto hydro_system = R"({
  "name": "hydro_fold",
  "bus_array": [{"uid": 1, "name": "b1"}],
  "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 50}],
  "generator_array": [
    {"uid": 1, "name": "hydro", "bus": 1, "gcost": 5, "capacity": 200},
    {"uid": 2, "name": "thermal", "bus": 1, "gcost": 80, "capacity": 200}
  ],
  "junction_array": [
    {"uid": 1, "name": "j_up", "drain": true},
    {"uid": 2, "name": "j_down", "drain": true},
    {"uid": 3, "name": "j_capped", "drain": true, "drain_capacity": 100}
  ],
  "waterway_array": [
    {"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
     "fmin": 0, "fmax": 200},
    {"uid": 2, "name": "ww2", "junction_a": 2, "junction_b": 3,
     "fmin": 0, "fmax": 200}
  ],
  "flow_array": [
    {"uid": 1, "name": "river", "direction": 1, "junction": 1,
     "discharge": 30}
  ],
  "turbine_array": [
    {"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
     "production_factor": 1.0, "capacity": 20}
  ]
})";

struct Solved
{
  double obj {0.0};
  Shape shape;
  std::vector<double> gen_a;
  std::vector<double> gen_b;
  std::vector<double> level;  ///< storage level per block (when any)
};

}  // namespace
}  // namespace test_lp_reduction_substitute_out

using namespace test_lp_reduction_substitute_out;

TEST_CASE(
    "LngTerminal delivery folds into the tank RHS under lp_reduction")  // NOLINT
{
  const auto solve = [](bool reduce)
  {
    PlanningLP planning_lp(parse_planning_json(planning_json(
        two_blocks_one_stage, std::string {lng_system()}, reduce)));
    REQUIRE(planning_lp.resolve().has_value());
    auto& sys = planning_lp.systems().front().front();
    auto& li = sys.linear_interface();
    const auto sol = li.get_col_sol();
    Solved r;
    r.obj = li.get_obj_value();
    r.shape = lp_shape(li);
    r.gen_a = generation_of(sys, "gas", sol);
    r.gen_b = generation_of(sys, "backup", sol);
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto& tank = sys.elements<LngTerminalLP>().front();
    for (const auto& [buid, col] : tank.energy_cols_at(scenario, stage)) {
      r.level.push_back(sol[col]);
    }
    return r;
  };

  const auto full = solve(false);
  const auto reduced = solve(true);

  CHECK(full.obj == doctest::Approx(60900.0));
  CHECK(reduced.obj == doctest::Approx(full.obj));
  // One pinned delivery column per block is gone; no row changes.
  CHECK(full.shape.cols - reduced.shape.cols == 2);
  CHECK(full.shape.rows == reduced.shape.rows);
  CHECK(reduced.shape.empty_rows == 0);
  CHECK(reduced.shape.empty_cols == 0);
  REQUIRE(reduced.gen_a.size() == 2);
  for (std::size_t b = 0; b < 2; ++b) {
    CHECK(reduced.gen_a[b] == doctest::Approx(full.gen_a[b]));
    CHECK(reduced.gen_b[b] == doctest::Approx(full.gen_b[b]));
    CHECK(reduced.level[b] == doctest::Approx(full.level[b]));
  }
  CHECK(full.gen_a[0] == doctest::Approx(100.0));
  CHECK(full.gen_a[1] == doctest::Approx(100.0));
}

TEST_CASE(
    "LngTerminal folded delivery stays resolvable in user constraints")  // NOLINT
{
  // fuel ≤ 0.5 · delivery caps the gas burn at 50 MW in both blocks;
  // folded, `delivery` resolves to the constant rate (no column).
  auto sys_json = std::string {lng_system()};
  const auto pos = sys_json.rfind('}');
  sys_json.insert(pos,
                  R"(, "user_constraint_array": [{"uid": 1, "name": "half",
      "expression":
        "lng_terminal('tank').fuel <= 0.5 * lng_terminal('tank').delivery"}]
  )");
  const auto solve = [&](bool reduce)
  {
    PlanningLP planning_lp(parse_planning_json(
        planning_json(two_blocks_one_stage, sys_json, reduce)));
    REQUIRE(planning_lp.resolve().has_value());
    auto& sys = planning_lp.systems().front().front();
    auto& li = sys.linear_interface();
    return std::pair {li.get_obj_value(),
                      generation_of(sys, "gas", li.get_col_sol())};
  };
  const auto [full_obj, full_gas] = solve(false);
  const auto [red_obj, red_gas] = solve(true);
  // gas 50·(1 + 2) + backup 1000·70·(1 + 2) + delivery 2·300
  CHECK(full_obj == doctest::Approx(150.0 + 210000.0 + 600.0));
  CHECK(red_obj == doctest::Approx(full_obj));
  REQUIRE(red_gas.size() == 2);
  CHECK(red_gas[0] == doctest::Approx(50.0));
  CHECK(red_gas[1] == doctest::Approx(50.0));
  CHECK(full_gas[0] == doctest::Approx(50.0));
}

TEST_CASE(
    "AllowancePool free_allocation folds into the bank RHS under "
    "lp_reduction")  // NOLINT
{
  // Two 1-block stages; the bank starts at 100 tCO₂, gets 50/stage free
  // and must end at 250: the missing 50 t are bought at 3 $/t.

  const auto solve = [](bool reduce)
  {
    PlanningLP planning_lp(parse_planning_json(
        planning_json(pool_simulation, pool_system, reduce)));
    REQUIRE(planning_lp.resolve().has_value());
    auto& sys = planning_lp.systems().front().front();
    auto& li = sys.linear_interface();
    const auto sol = li.get_col_sol();
    Solved r;
    r.obj = li.get_obj_value();
    r.shape = lp_shape(li);
    const auto& scenario = sys.scene().scenarios().front();
    const auto& pool = sys.elements<AllowancePoolLP>().front();
    for (const auto& stage : sys.phase().stages()) {
      for (const auto& [buid, col] : pool.energy_cols_at(scenario, stage)) {
        r.level.push_back(sol[col]);
      }
      r.gen_a.push_back(static_cast<double>(
          pool.free_allocation_cols_at(scenario, stage).size()));
    }
    return r;
  };

  const auto full = solve(false);
  const auto reduced = solve(true);

  // 10 MWh · 10 $ · 2 + 50 t · 3 $
  CHECK(full.obj == doctest::Approx(350.0));
  CHECK(reduced.obj == doctest::Approx(full.obj));
  CHECK(full.shape.cols - reduced.shape.cols == 2);
  CHECK(full.shape.rows == reduced.shape.rows);
  CHECK(reduced.shape.empty_rows == 0);
  CHECK(reduced.shape.empty_cols == 0);
  // free_allocation columns: one per stage in the full LP, none folded
  CHECK(full.gen_a == std::vector<double> {1.0, 1.0});
  CHECK(reduced.gen_a == std::vector<double> {0.0, 0.0});
  REQUIRE(reduced.level.size() == full.level.size());
  for (std::size_t i = 0; i < full.level.size(); ++i) {
    CHECK(reduced.level[i] == doctest::Approx(full.level[i]));
  }
  CHECK(full.level.back() == doctest::Approx(250.0));
}

TEST_CASE(
    "Turbine capacity row becomes the waterway bound under "
    "lp_reduction")  // NOLINT
{
  // A 30 m³/s river feeds `j_up`; the turbine on `ww1` (PF 1) is capped
  // at 20 m³/s, so 10 m³/s spill through j_up's (free, uncapped) drain.
  // Hydro 5 $/MWh, thermal 80 $/MWh, demand 50 MW:
  //   obj = (20·5 + 30·80)·(1 + 2) = 7500.
  // The junction drains keep their columns (Junction/drain_sol is an
  // output contract: no drain substitute-out).

  struct HydroSolved
  {
    Solved base;
    std::vector<double> turbined;
    std::size_t capacity_rows {0};
    std::size_t drain_cols {0};
  };

  const auto solve = [](bool reduce)
  {
    auto planning = parse_planning_json(
        planning_json(two_blocks_one_stage, hydro_system, reduce));
    planning.options.method = MethodType::monolithic;  // folds the river
    PlanningLP planning_lp(std::move(planning));
    REQUIRE(planning_lp.resolve().has_value());
    auto& sys = planning_lp.systems().front().front();
    auto& li = sys.linear_interface();
    const auto sol = li.get_col_sol();
    HydroSolved r;
    r.base.obj = li.get_obj_value();
    r.base.shape = lp_shape(li);
    r.base.gen_a = generation_of(sys, "hydro", sol);
    r.base.gen_b = generation_of(sys, "thermal", sol);
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto& ww = sys.elements<WaterwayLP>().front();
    for (const auto& [buid, col] : ww.flow_cols_at(scenario, stage)) {
      r.turbined.push_back(sol[col]);
    }
    for (const auto& j : sys.elements<JunctionLP>()) {
      r.drain_cols += j.drain_cols_at(scenario, stage).size();
    }
    for (const auto& t : sys.elements<TurbineLP>()) {
      r.capacity_rows += t.capacity_rows_at(scenario, stage).size();
    }
    return r;
  };

  const auto full = solve(false);
  const auto reduced = solve(true);

  CHECK(full.base.obj == doctest::Approx(7500.0));
  CHECK(reduced.base.obj == doctest::Approx(full.base.obj));

  SUBCASE("shape")
  {
    // 2 blocks × 1 turbine capacity row; the only column change is the
    // fixed river folded by the Flow reduction (2 blocks).
    CHECK(full.drain_cols == 6);
    CHECK(reduced.drain_cols == 6);
    CHECK(full.capacity_rows == 2);
    CHECK(reduced.capacity_rows == 0);
    CHECK(full.base.shape.cols - reduced.base.shape.cols == 2);
    CHECK(full.base.shape.rows - reduced.base.shape.rows == 2);
    CHECK(reduced.base.shape.empty_rows == 0);
    CHECK(reduced.base.shape.empty_cols == 0);
  }

  SUBCASE("primal solution")
  {
    REQUIRE(reduced.turbined.size() == 2);
    for (std::size_t b = 0; b < 2; ++b) {
      CHECK(full.turbined[b] == doctest::Approx(20.0));
      CHECK(reduced.turbined[b] == doctest::Approx(full.turbined[b]));
      CHECK(reduced.base.gen_a[b] == doctest::Approx(full.base.gen_a[b]));
      CHECK(reduced.base.gen_b[b] == doctest::Approx(full.base.gen_b[b]));
    }
  }
}
