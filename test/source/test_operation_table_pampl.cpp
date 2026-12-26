// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_operation_table_pampl.cpp
 * @brief     operation_table('name').output in user constraints
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A generic hydro case (no water agreement): two scenes with inflows 11
 * and 5 m³/s, three one-stage phases.  The table turns the inflow and the
 * stage-start volume into numbers that user constraints read as data of
 * their right-hand side.
 */

#include <cstddef>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/operation_runner.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/user_constraint_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kOpWet = 11.0;
constexpr double kOpDry = 5.0;

[[nodiscard]] Planning op_planning(std::string expression,
                                   OptName scope = std::nullopt)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  std::vector<std::vector<std::vector<double>>> inflow;
  for (const double q : {kOpWet, kOpDry}) {
    inflow.emplace_back(3, std::vector<double>(4, q));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {inflow};
  planning.system.operation_table_array.push_back({
      .uid = Uid {7},
      .name = "limits",
      .params = {{"q_min", 8.0}},
      .per_stage = {{"level", {40.0, 30.0, 20.0}}},
      .inputs =
          {
              {.name = "v", .volume = "rsv1"},
              {.name = "q", .inflow = {"inflow"}},
          },
      .outputs =
          {
              {.name = "cap", .expr = "if(q < q_min, 3, 20)"},
              {.name = "band", .expr = "level"},
              {.name = "stock", .expr = "0.25 * v"},
          },
  });
  planning.system.user_constraint_array.push_back({
      .uid = Uid {1},
      .name = "uc",
      .expression = std::move(expression),
      .scope = std::move(scope),
  });
  return planning;
}

struct OpRow
{
  double low {};
  double upp {};
  std::size_t count {};
};

/// Bounds of the first row of the constraint in the LP of @p sys.
[[nodiscard]] OpRow op_row(SystemLP& sys)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& uc = sys.elements<UserConstraintLP>().front();
  const auto& rows =
      uc.rows_holder().at(std::tuple {scenario.uid(), stage.uid()});
  const auto row = rows.begin()->second;
  const auto& li = sys.linear_interface();
  return {
      .low = li.get_row_low()[row],
      .upp = li.get_row_upp()[row],
      .count = rows.size(),
  };
}

[[nodiscard]] std::string op_build_error(std::string expression,
                                         OptName scope = std::nullopt)
{
  try {
    PlanningLP plp(op_planning(std::move(expression), std::move(scope)));
    plp.system(first_scene_index(), PhaseIndex {0}).ensure_lp_built();
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

}  // namespace

TEST_CASE(  // NOLINT
    "operation_table in a user constraint is a right-hand side")
{
  SUBCASE("it follows the scenario's inflow")
  {
    PlanningLP plp(op_planning(
        "generator('hydro_gen').generation <= operation_table('limits').cap"));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(20.0));
    CHECK(op_row(plp.system(SceneIndex {1}, PhaseIndex {0})).upp
          == doctest::Approx(3.0));
  }
  SUBCASE("it follows the stage")
  {
    PlanningLP plp(op_planning(
        "generator('hydro_gen').generation <= operation_table('limits').band"));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(40.0));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {2})).upp
          == doctest::Approx(20.0));
  }
  SUBCASE("a table is also named by its uid")
  {
    PlanningLP plp(op_planning(
        "generator('hydro_gen').generation <= operation_table(7).cap"));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(20.0));
  }
  SUBCASE("coefficients, constants and several terms add up")
  {
    PlanningLP plp(op_planning(
        "generator('hydro_gen').generation + 2 * operation_table('limits').cap"
        " <= 100 + operation_table('limits').band - 5"));
    // 100 - 5 + 40 - 2 x 20
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(95.0));
  }
  SUBCASE("an equality moves both bounds")
  {
    PlanningLP plp(op_planning(
        "generator('hydro_gen').generation = operation_table('limits').cap"));
    const auto row = op_row(plp.system(SceneIndex {1}, PhaseIndex {0}));
    CHECK(row.low == doctest::Approx(3.0));
    CHECK(row.upp == doctest::Approx(3.0));
  }
  SUBCASE("a lower bound keeps the open side")
  {
    PlanningLP plp(op_planning(
        "generator('hydro_gen').generation >= operation_table('limits').cap"));
    const auto row = op_row(plp.system(SceneIndex {1}, PhaseIndex {0}));
    CHECK(row.low == doctest::Approx(3.0));
    CHECK(row.upp > 1.0e19);
  }
  SUBCASE("inside a data condition")
  {
    PlanningLP plp(
        op_planning("generator('hydro_gen').generation <= "
                    "if stage >= 1 then (operation_table('limits').cap) "
                    "else (0)"));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(20.0));
  }
}

TEST_CASE("operation_table in a stage row")  // NOLINT
{
  auto base = op_planning("generator('hydro_gen').generation <= 1", "stage");
  PlanningLP probe(base);
  auto& sys = probe.system(first_scene_index(), PhaseIndex {0});
  double hours = 0.0;
  double blocks = 0.0;
  for (const auto& block : sys.phase().stages().front().blocks()) {
    hours += block.duration();
    blocks += 1.0;
  }

  SUBCASE("once per stage outside the sum")
  {
    PlanningLP plp(
        op_planning("sum{b in stage} dur[b] * generator('hydro_gen').generation"
                    " <= 24 * operation_table('limits').cap",
                    "stage"));
    const auto row = op_row(plp.system(first_scene_index(), PhaseIndex {0}));
    CHECK(row.count == 1);
    CHECK(row.upp == doctest::Approx(480.0));
  }
  SUBCASE("weighted with the hours inside the sum")
  {
    PlanningLP plp(op_planning(
        "sum{b in stage} dur[b] * (generator('hydro_gen').generation"
        " - operation_table('limits').cap) <= 0",
        "stage"));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(20.0 * hours));
  }
  SUBCASE("a constant inside a sum has the same weight as a table")
  {
    PlanningLP plp(op_planning(
        "sum{b in stage} dur[b] * (generator('hydro_gen').generation - 20)"
        " <= 0",
        "stage"));
    CHECK(op_row(plp.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(20.0 * hours));
    PlanningLP plain(op_planning(
        "sum{b in stage} (generator('hydro_gen').generation - 20) <= 0",
        "stage"));
    CHECK(op_row(plain.system(first_scene_index(), PhaseIndex {0})).upp
          == doctest::Approx(20.0 * blocks));
  }
}

TEST_CASE("operation_table misuse in user constraints")  // NOLINT
{
  CHECK(op_build_error("generator('hydro_gen').generation <= "
                       "operation_table('limits').nothing")
            .contains("operation_table('limits').nothing"));
  CHECK(op_build_error("generator('hydro_gen').generation <= "
                       "operation_table('other').cap")
            .contains("operation_table('other').cap"));
  CHECK(op_build_error("operation_table('limits').cap * "
                       "generator('hydro_gen').generation <= 5")
            .contains("data of the right-hand side"));
  CHECK(op_build_error("generator('hydro_gen').generation + "
                       "max(operation_table('limits').cap, 1) <= 50")
            .contains("inside max(...)"));
  CHECK(op_build_error("generator('hydro_gen').generation <= "
                       "operation_table('limits').cap",
                       "phase")
            .contains("scope block or stage"));
}

TEST_CASE("operation_table rows follow an aperture inflow")  // NOLINT
{
  const auto moves = [](std::string_view output, bool expected)
  {
    PlanningLP plp(op_planning(std::format(
        "generator('hydro_gen').generation <= operation_table('limits').{}",
        output)));
    auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
    const double built = op_row(sys).upp;
    auto& li = sys.linear_interface();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& flow = sys.element<FlowLP>(FlowLPSId {Uid {1}});
    REQUIRE(sys.operation_runner() != nullptr);
    for (const double q : {kOpDry, kOpWet}) {
      CAPTURE(q);
      REQUIRE(flow.update_aperture(
          li,
          scenario,
          [q](StageUid /*st*/, BlockUid /*bl*/) -> std::optional<double>
          { return q; },
          sys.phase().stages().front()));
      // Reported as a row write only when the row follows the inflow.
      CHECK(sys.operation_runner()->apply_inflows(li) == expected);
      if (expected) {
        CHECK(op_row(sys).upp == doctest::Approx(q < 8.0 ? 3.0 : 20.0));
      } else {
        CHECK(op_row(sys).upp == doctest::Approx(built));
      }
    }
  };
  moves("cap", true);
  moves("band", false);
}

TEST_CASE("operation_table keeps the open side of a row open")  // NOLINT
{
  // CPLEX's infinity is 1e20, where numbers are 16384 apart: a table value
  // above 8192 taken off an open side left a finite one, the row became a
  // range and its limit was lost.  1e6 * cap = 2e7 (wet) or 3e6 (dry).
  const auto check = [](std::string_view expression, bool upper)
  {
    CAPTURE(expression);
    PlanningLP plp(op_planning(std::string {expression}));
    auto& sys = plp.system(first_scene_index(), PhaseIndex {0});
    const auto check_row = [&](double limit)
    {
      CAPTURE(limit);
      const auto row = op_row(sys);
      const auto& li = sys.linear_interface();
      if (upper) {
        CHECK(row.upp == doctest::Approx(limit));
        CHECK(li.is_neg_inf(li.normalize_bound(row.low)));
      } else {
        CHECK(row.low == doctest::Approx(limit));
        CHECK(li.is_pos_inf(li.normalize_bound(row.upp)));
      }
    };
    check_row(2.0e7);

    // the same after the update of the row in the solver
    auto& li = sys.linear_interface();
    const auto& flow = sys.element<FlowLP>(FlowLPSId {Uid {1}});
    REQUIRE(sys.operation_runner() != nullptr);
    for (const double q : {kOpDry, kOpWet}) {
      REQUIRE(flow.update_aperture(
          li,
          sys.scene().scenarios().front(),
          [q](StageUid /*st*/, BlockUid /*bl*/) -> std::optional<double>
          { return q; },
          sys.phase().stages().front()));
      REQUIRE(sys.operation_runner()->apply_inflows(li));
      check_row(q < 8.0 ? 3.0e6 : 2.0e7);
    }
  };
  check(
      "generator('hydro_gen').generation"
      " <= 1000000 * operation_table('limits').cap",
      true);
  check(
      "generator('hydro_gen').generation"
      " >= 1000000 * operation_table('limits').cap",
      false);
}

TEST_CASE("operation_table rows follow the state in SDDP")  // NOLINT
{
  double upper_off = 0.0;
  for (const auto mode : {LowMemoryMode::off, LowMemoryMode::compress}) {
    CAPTURE(static_cast<int>(mode));
    PlanningLP plp(
        op_planning("generator('hydro_gen').generation <= "
                    "operation_table('limits').stock"));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 3;
    opts.cut_sharing = CutSharingMode::none;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    opts.enable_api = false;
    opts.low_memory_mode = mode;
    SDDPMethod sddp(plp, opts);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());

    auto& first = plp.system(first_scene_index(), PhaseIndex {0});
    auto& second = plp.system(first_scene_index(), PhaseIndex {1});
    const auto& scenario = first.scene().scenarios().front();
    const auto& stage = second.phase().stages().front();
    REQUIRE(second.operation_runner() != nullptr);
    const auto* const values =
        second.operation_runner()->values(scenario.uid(), stage.uid());
    REQUIRE(values != nullptr);
    // compress releases the solved LP: there the cost shows the same rows.
    if (mode == LowMemoryMode::off) {
      CHECK(op_row(second).upp == doctest::Approx(values->at("limits.stock")));
      upper_off = results->back().upper_bound;
    } else {
      CHECK(results->back().upper_bound == doctest::Approx(upper_off));
    }
    const auto& uc = second.elements<UserConstraintLP>().front();
    CHECK(uc.operation_rows_at(scenario, stage).size()
          == stage.blocks().size());
  }
}

TEST_CASE("operation_table monolithic solve obeys the table")  // NOLINT
{
  // End to end: the dry scene may generate 3 MW, the wet one 20 MW.
  PlanningLP plp(op_planning(
      "generator('hydro_gen').generation <= operation_table('limits').cap"));
  for (const auto& [scene, cap] :
       {std::pair {SceneIndex {0}, 20.0}, std::pair {SceneIndex {1}, 3.0}})
  {
    auto& sys = plp.system(scene, PhaseIndex {0});
    sys.ensure_lp_built();
    auto& li = sys.linear_interface();
    REQUIRE(li.resolve().has_value());
    REQUIRE(li.is_optimal());
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto& gen = sys.element<GeneratorLP>(GeneratorLPSId {Uid {1}});
    const auto sol = li.get_col_sol();
    for (const auto& [buid, col] : gen.generation_cols_at(scenario, stage)) {
      CHECK(sol[col] <= cap + 1.0e-6);
    }
  }
}

TEST_CASE("Validation of operation tables")  // NOLINT
{
  const auto errors = [](Planning planning)
  {
    std::string text;
    for (const auto& error : validate_planning(planning).errors) {
      text += error + '\n';
    }
    return text;
  };
  auto planning = op_planning(
      "generator('hydro_gen').generation <= operation_table('limits').cap");
  auto& table = planning.system.operation_table_array.front();
  CHECK_FALSE(errors(planning).contains("operation_table"));

  SUBCASE("bad expression")
  {
    table.outputs[0].expr = "1 +";
    CHECK(errors(planning).contains("expected a value"));
  }
  SUBCASE("unknown reservoir")
  {
    table.inputs[0].volume = "nowhere";
    CHECK(errors(planning).contains("unknown Reservoir 'nowhere'"));
  }
  SUBCASE("unknown inflow")
  {
    table.inputs[1].inflow = {"inflow", "creek"};
    CHECK(errors(planning).contains("unknown Flow 'creek'"));
  }
  SUBCASE("unknown right")
  {
    table.inputs.push_back({.name = "left", .right_in = "none"});
    CHECK(errors(planning).contains("unknown VolumeRight 'none'"));
  }
  SUBCASE("short stage list")
  {
    table.per_stage["level"] = {40.0};
    CHECK(errors(planning).contains("has 1 values for 3 stages"));
  }
}

TEST_CASE("OperationTable JSON write and read back every field")  // NOLINT
{
  const auto planning = parse_planning_json(R"({"system": {"name": "s",
    "operation_table_array": [{"uid": 3, "name": "t", "params": {"a": 1.5},
      "per_stage": {"b": [1, 2]},
      "inputs": [
        {"name": "v", "volume": "lake"},
        {"name": "f", "seepage": "lake",
         "segments": [{"volume": 5, "slope": 1, "constant": 2}]},
        {"name": "q", "inflow": ["river", "creek"]},
        {"name": "r", "right_in": "ledger"},
        {"name": "g", "prev_sol": "generator('g1').generation",
         "aggregate": "volume"},
        {"name": "p", "prev": "x", "initial": 4}],
      "outputs": [{"name": "x", "expr": "a + b"}]}]}})");
  const auto again = parse_planning_json(daw::json::to_json(planning));
  REQUIRE(again.system.operation_table_array.size() == 1);
  const auto& table = again.system.operation_table_array.front();
  CHECK(table.uid == Uid {3});
  CHECK(table.name == "t");
  CHECK(table.params.at("a") == doctest::Approx(1.5));
  CHECK(table.per_stage.at("b") == std::vector<double> {1.0, 2.0});
  REQUIRE(table.inputs.size() == 6);
  CHECK(table.inputs[0].volume.value_or("") == "lake");
  CHECK(table.inputs[1].seepage.value_or("") == "lake");
  REQUIRE(table.inputs[1].segments.size() == 1);
  CHECK(table.inputs[1].segments[0].volume == doctest::Approx(5.0));
  CHECK(table.inputs[2].inflow == std::vector<Name> {"river", "creek"});
  CHECK(table.inputs[3].right_in.value_or("") == "ledger");
  CHECK(table.inputs[4].prev_sol.value_or("") == "generator('g1').generation");
  CHECK(table.inputs[4].aggregate.value_or("") == "volume");
  CHECK(table.inputs[5].prev.value_or("") == "x");
  CHECK(table.inputs[5].initial.value_or(0.0) == doctest::Approx(4.0));
  REQUIRE(table.outputs.size() == 1);
  CHECK(table.outputs[0].expr == "a + b");
}

TEST_CASE("Operation tables of two files are joined")  // NOLINT
{
  auto one = parse_planning_json(R"({"system": {"name": "s",
    "operation_table_array": [{"uid": 1, "name": "a",
      "outputs": [{"name": "x", "expr": "1"}]}]}})");
  auto two = parse_planning_json(R"({"system": {
    "operation_table_array": [{"uid": 2, "name": "b",
      "outputs": [{"name": "y", "expr": "a.x + 1"}]}]}})");
  one.merge(std::move(two));
  REQUIRE(one.system.operation_table_array.size() == 2);
  const OperationTableSet set {one.system.operation_table_array};
  CHECK(set.has_output("a.x"));
  CHECK(set.has_output("b.y"));
}
