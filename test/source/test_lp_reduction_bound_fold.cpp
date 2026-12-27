// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_reduction_bound_fold.cpp
 * @brief     `lp_reduction` of scenario data: profile rows and flow-fed
 *            turbine rows taken as column bounds, zero-profile blocks
 *            without a column
 *
 * Every case solves the same system with and without `lp_reduction` and
 * compares the objective, the written solution, reduced costs and duals,
 * and the size of the LP.
 */

#include <charconv>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/bound_fold.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace test_lp_reduction_bound_fold
{

namespace
{

struct FoldCase
{
  bool reduce {false};
  std::string_view method {"monolithic"};
  /// Members of the g_solar JSON object after `gcost`, each with its comma.
  std::string solar {R"("pmax": [[60, 60, 60, 20]], )"};
  std::string solar_profile {"[[0.5, 0, 0.9, 0.5]]"};
  std::string stages {R"([{"uid": 1, "first_block": 0, "count_block": 4}])"};
  std::string extra {};  ///< more `system` members, each after a comma
};

/// One bus, 50 MW of load, four blocks of 1, 2, 1 and 3 h, two scenarios
/// (0.4 and 0.6) with the same data.
///
/// - g_base: 100 MW at 10 $/MWh.
/// - g_solar: 60 MW at 1 $/MWh; pmax 60, 60, 60, 20 MW and profile 0.5,
///   0, 0.9, 0.5, so 30, 0, 54 and 20 MW are available.
/// - g_ror: 40 MW at 0 $/MWh behind a turbine of 0.5 MW/(m³/s) fed by a
///   constant flow of 10 m³/s, so 5 MW are available.
///
/// Dispatch (ror, solar, base) and price: (5, 30, 15) 10; (5, 0, 45) 10;
/// (5, 45, 0) 1; (5, 20, 25) 10.  Cost: 180 + 900 + 45 + 810 = 1935 $.
[[nodiscard]] std::string case_json(const std::filesystem::path& out,
                                    const FoldCase& c)
{
  std::string json = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_directory": ")";
  json += out.generic_string();
  json += R"(",
      "output_format": "csv",
      "output_compression": "uncompressed",
      "write_out": "all",
      "method": ")";
  json += c.method;
  json += R"(",
      "model_options": {
        "use_single_bus": true,
        "use_kirchhoff": false,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "lp_reduction": )";
  json += c.reduce ? "true" : "false";
  json += R"(
      }
    },
    "simulation": {
      "block_array": [
        {"uid": 1, "duration": 1}, {"uid": 2, "duration": 2},
        {"uid": 3, "duration": 1}, {"uid": 4, "duration": 3}
      ],
      "stage_array": )";
  json += c.stages;
  json += R"(,
      "scenario_array": [
        {"uid": 1, "probability_factor": 0.4},
        {"uid": 2, "probability_factor": 0.6}
      ]
    },
    "system": {
      "name": "bound_fold",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}],
      "generator_array": [
        {"uid": 1, "name": "g_base", "bus": "b1", "gcost": 10,
         "pmax": 100, "capacity": 100},
        {"uid": 2, "name": "g_solar", "bus": "b1", "gcost": 1, )";
  json += c.solar;
  json += R"("capacity": 60},
        {"uid": 3, "name": "g_ror", "bus": "b1", "gcost": 0,
         "pmax": 40, "capacity": 40}
      ],
      "generator_profile_array": [
        {"uid": 1, "name": "p_solar", "generator": "g_solar",
         "profile": [)";
  json += c.solar_profile + ", " + c.solar_profile;
  json += R"(]}
      ],
      "flow_array": [{"uid": 1, "name": "f1", "discharge": 10}],
      "turbine_array": [
        {"uid": 1, "name": "t1", "flow": "f1", "generator": "g_ror",
         "production_factor": 0.5}
      ])";
  json += c.extra;
  json += R"(
    }
  })";
  return json;
}

[[nodiscard]] PlanningLP make_lp(const std::filesystem::path& out,
                                 const FoldCase& c)
{
  Planning planning;
  planning.merge(parse_planning_json(case_json(out, c)));
  return PlanningLP {std::move(planning)};
}

/// (scenario, uid, block) → value of one written stream.
using Cells = std::map<std::tuple<int, int, int>, double>;

[[nodiscard]] double to_number(const std::string& text)
{
  double value = 0.0;
  const auto* const first = text.data();
  const auto* const last = std::next(first, std::ssize(text));
  const auto res = std::from_chars(first, last, value);
  REQUIRE(res.ec == std::errc {});
  return value;
}

[[nodiscard]] Cells read_stream(const std::filesystem::path& out,
                                std::string_view cls,
                                std::string_view stem)
{
  Cells cells;
  const auto dir = out / cls;
  REQUIRE(std::filesystem::exists(dir));
  const auto prefix = std::string {stem} + "_s";
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (!e.path().filename().string().starts_with(prefix)) {
      continue;
    }
    const auto csv = read_csv_strings_file(e.path());
    REQUIRE(csv.has_value());
    for (std::size_t r = 0; r < csv->rows.size(); ++r) {
      const std::tuple key {
          std::stoi(csv->at(r, "scenario")),
          std::stoi(csv->at(r, "uid")),
          std::stoi(csv->at(r, "block")),
      };
      CHECK(cells.emplace(key, to_number(csv->at(r, "value"))).second);
    }
  }
  return cells;
}

struct Solved
{
  double obj {0.0};
  std::ptrdiff_t rows {0};
  std::ptrdiff_t cols {0};
  Cells generation;
  Cells generation_cost;
  Cells spill;
  Cells spill_cost;
  Cells spill_dual;
  Cells conversion_dual;
  Cells flow;
  Cells price;
};

void add_size(Solved& s, PlanningLP& planning_lp)
{
  for (auto&& phase_systems : planning_lp.systems()) {
    for (auto&& system : phase_systems) {
      const auto& li = system.linear_interface();
      s.rows += static_cast<std::ptrdiff_t>(li.get_numrows());
      s.cols += static_cast<std::ptrdiff_t>(li.get_numcols());
    }
  }
}

[[nodiscard]] Solved built_size(const FoldCase& c)
{
  auto planning_lp = make_lp(test::unique_test_dir("bound_fold"), c);
  Solved s;
  add_size(s, planning_lp);
  return s;
}

[[nodiscard]] Solved solve(const FoldCase& c, bool read_streams = true)
{
  const auto out = test::unique_test_dir("bound_fold");
  auto planning_lp = make_lp(out, c);
  Solved s;
  add_size(s, planning_lp);
  REQUIRE(planning_lp.resolve().has_value());
  for (auto&& phase_systems : planning_lp.systems()) {
    for (auto&& system : phase_systems) {
      s.obj += system.linear_interface().get_obj_value();
    }
  }
  if (!read_streams) {
    return s;
  }
  planning_lp.write_out();
  s.generation = read_stream(out, "Generator", "generation_sol");
  s.generation_cost = read_stream(out, "Generator", "generation_cost");
  s.spill = read_stream(out, "GeneratorProfile", "spillover_sol");
  s.spill_cost = read_stream(out, "GeneratorProfile", "spillover_cost");
  s.spill_dual = read_stream(out, "GeneratorProfile", "spillover_dual");
  s.conversion_dual = read_stream(out, "Turbine", "conversion_dual");
  s.flow = read_stream(out, "Flow", "flow_sol");
  s.price = read_stream(out, "Bus", "balance_dual");
  std::filesystem::remove_all(out);
  return s;
}

/// Every cell of @p part is in @p full with the same value.
void check_same(const Cells& part, const Cells& full)
{
  for (const auto& [key, value] : part) {
    const auto [scenario, uid, block] = key;
    CAPTURE(scenario);
    CAPTURE(uid);
    CAPTURE(block);
    const auto it = full.find(key);
    REQUIRE(it != full.end());
    CHECK(value == doctest::Approx(it->second).epsilon(1e-6));
  }
}

}  // namespace

TEST_CASE("BoundFold: dual of the row and reduced cost of the column")
{
  const BoundFold tight {
      .col = ColIndex {0},
      .value = 30.0,
      .tightens = true,
  };
  // At the bound of the row, the reduced cost is the dual of the row.
  CHECK(tight.row_dual(30.0, -9.0) == doctest::Approx(-9.0));
  // Below it, the row has slack.
  CHECK(tight.row_dual(12.0, -9.0) == doctest::Approx(0.0));
  // A positive reduced cost belongs to the lower bound of the column.
  CHECK(tight.row_dual(30.0, 4.0) == doctest::Approx(0.0));

  // The own bound of the column is the tight one.
  const BoundFold slack {
      .col = ColIndex {0},
      .value = 30.0,
      .tightens = false,
  };
  CHECK(slack.row_dual(30.0, -9.0) == doctest::Approx(0.0));
}

TEST_CASE("LinearProblem::defer_col_uppb is applied by flatten only")
{
  LinearProblem lp;
  const auto a = lp.add_col({.uppb = 10.0});
  const auto b = lp.add_col({.uppb = 10.0});
  lp.defer_col_uppb(a, 4.0);
  lp.defer_col_uppb(a, 6.0);
  lp.defer_col_uppb(b, 20.0);
  CHECK(lp.get_col_uppb(a) == doctest::Approx(10.0));

  const auto flat = lp.flatten();
  REQUIRE(flat.colub.size() == 2);
  CHECK(flat.colub[0] == doctest::Approx(4.0));
  CHECK(flat.colub[1] == doctest::Approx(10.0));
}

TEST_CASE("lp_reduction: profile and flow-turbine rows become bounds")
{
  const auto full = solve({.reduce = false});
  const auto small = solve({.reduce = true});

  CHECK(full.obj == doctest::Approx(1935.0));
  CHECK(small.obj == doctest::Approx(1935.0));

  // Per scenario: 4 profile rows and 4 conversion rows less; the columns
  // of 4 flow blocks and of the solar block with profile 0 less.
  CHECK(full.rows - small.rows == 16);
  CHECK(full.cols - small.cols == 10);

  // The solution has the same cells, the block without a column included.
  CHECK(small.generation.size() == full.generation.size());
  check_same(full.generation, small.generation);
  CHECK(small.flow.size() == 8);
  check_same(full.flow, small.flow);
  check_same(full.price, small.price);
  check_same(small.spill, full.spill);

  for (const int scenario : {1, 2}) {
    CAPTURE(scenario);
    // Solar: held by the profile in block 1, free in block 3, held by its
    // own pmax in block 4 (the row `g <= 20` adds nothing there).
    CHECK(small.spill_dual.at({scenario, 1, 1}) == doctest::Approx(-9.0));
    CHECK(small.spill_dual.at({scenario, 1, 3}) == doctest::Approx(0.0));
    CHECK(small.spill_dual.at({scenario, 1, 4}) == doctest::Approx(0.0));
    CHECK(small.spill_cost.at({scenario, 1, 1}) == doctest::Approx(9.0));
    CHECK(small.generation_cost.at({scenario, 2, 1}) == doctest::Approx(0.0));
    CHECK(small.generation_cost.at({scenario, 2, 3}) == doctest::Approx(0.0));
    CHECK(small.generation_cost.at({scenario, 2, 4}) == doctest::Approx(-9.0));
    // No column in block 2: no dual and no reduced cost.
    CHECK_FALSE(small.spill_dual.contains({scenario, 1, 2}));
    CHECK_FALSE(small.generation_cost.contains({scenario, 2, 2}));

    // Run of river: the price is the value of the water.
    CHECK(small.conversion_dual.at({scenario, 1, 1}) == doctest::Approx(-10.0));
    CHECK(small.conversion_dual.at({scenario, 1, 3}) == doctest::Approx(-1.0));

    // Same split as the LP with rows, where it is unique.
    for (const int block : {1, 3}) {
      CAPTURE(block);
      CHECK(small.spill_dual.at({scenario, 1, block})
            == doctest::Approx(full.spill_dual.at({scenario, 1, block})));
      CHECK(small.generation_cost.at({scenario, 2, block})
            == doctest::Approx(full.generation_cost.at({scenario, 2, block})));
    }
  }
  check_same(full.conversion_dual, small.conversion_dual);
}

TEST_CASE("lp_reduction: user constraint on reduced columns")
{
  // base >= solar - flow: 27.5 MW of solar and 17.5 MW of base in blocks 1
  // and 3.  In block 2 the solar term has no column (0), and the flow is
  // the constant 10 in every block.  Block 1: solar 27.5 + base 175 =
  // 202.5 $; block 3 the same; blocks 2 and 4 as before (900, 810).
  const std::string uc = R"(,
      "user_constraint_array": [
        {"uid": 1, "name": "uc1", "constraint_type": "raw",
         "expression": "generator('g_base').generation >= generator('g_solar').generation - 1.0 * flow('f1').flow"}
      ])";
  const auto full = solve({.reduce = false, .extra = uc});
  const auto small = solve({.reduce = true, .extra = uc});
  CHECK(full.obj == doctest::Approx(2115.0));
  CHECK(small.obj == doctest::Approx(2115.0));
  CHECK(full.rows - small.rows == 16);
  check_same(full.generation, small.generation);

  SUBCASE("the unit has no column in a whole stage")
  {
    // Blocks 3 and 4 are a stage of their own with profile 0.
    const std::string stages = R"([
        {"uid": 1, "first_block": 0, "count_block": 2},
        {"uid": 2, "first_block": 2, "count_block": 2}])";
    FoldCase c {
        .reduce = false,
        .solar = "",
        .solar_profile = "[[0.5, 0.5], [0, 0]]",
        .stages = stages,
        .extra = uc,
    };
    const auto night_full = solve(c);
    c.reduce = true;
    const auto night_small = solve(c);
    CHECK(night_small.obj == doctest::Approx(night_full.obj));
    check_same(night_full.generation, night_small.generation);
  }
}

TEST_CASE("lp_reduction: a committed unit keeps its columns")
{
  const std::string uc = R"(,
      "commitment_array": [
        {"uid": 1, "name": "c1", "generator": "g_solar", "pmin": 5,
         "noload_cost": 2, "initial_status": 0}
      ])";
  const std::string stages = R"([
        {"uid": 1, "first_block": 0, "count_block": 4, "chronological": true}
      ])";
  FoldCase c {
      .reduce = false,
      .stages = stages,
      .extra = uc,
  };
  const auto full = solve(c, /*read_streams=*/false);
  c.reduce = true;
  const auto small = solve(c, /*read_streams=*/false);
  CHECK(small.obj == doctest::Approx(full.obj));
  // Only the flow columns go: the solar block with profile 0 stays for the
  // rows of the commitment.  The profile rows are bounds all the same.
  CHECK(full.cols - small.cols == 8);
  CHECK(full.rows - small.rows == 16);
}

TEST_CASE("lp_reduction: a floor above the availability stays a row")
{
  // pmin = 40 MW with 30 MW available: infeasible with and without the
  // reduction, and always by a row, never by crossed column bounds.
  FoldCase c {
      .reduce = false,
      .solar = R"("pmin": [[40, 0, 0, 0]], )",
  };
  const auto full = built_size(c);
  c.reduce = true;
  const auto small = built_size(c);
  CHECK(full.rows - small.rows == 14);
}

TEST_CASE("lp_reduction: SDDP keeps the rows its apertures rewrite")
{
  FoldCase c {
      .reduce = false,
      .method = "sddp",
  };
  const auto full = built_size(c);
  c.reduce = true;
  const auto small = built_size(c);
  CHECK(full.rows == small.rows);
  CHECK(full.cols == small.cols);
}

TEST_CASE("lp_reduction: a head curve keeps the flow column of its turbine")
{
  // The update of the curve rewrites the coefficient of the flow column in
  // the conversion row, so neither may go.
  FoldCase c {
      .reduce = true,
      .extra = R"(,
      "junction_array": [{"uid": 1, "name": "j1", "drain": true}],
      "reservoir_array": [
        {"uid": 1, "name": "r1", "junction": "j1", "capacity": 100,
         "emin": 0, "emax": 100, "eini": 50}
      ],
      "reservoir_production_factor_array": [
        {"uid": 1, "name": "pf1", "turbine": "t1", "reservoir": "r1",
         "mean_production_factor": 0.5,
         "segments": [{"volume": 0, "slope": 0.001, "constant": 0.45}]}
      ])",
  };
  auto planning_lp = make_lp(test::unique_test_dir("bound_fold"), c);
  const auto& system = planning_lp.systems().front().front();
  const auto& scenario = system.scene().scenarios().front();
  const auto& stage = system.phase().stages().front();
  const auto& flow = system.elements<FlowLP>().front();
  for (const auto& block : stage.blocks()) {
    CHECK(flow.lookup_flow_col(scenario, stage, block.uid()).has_value());
    CHECK_FALSE(
        flow.lookup_folded_discharge(scenario, stage, block.uid()).has_value());
  }
}

}  // namespace test_lp_reduction_bound_fold
