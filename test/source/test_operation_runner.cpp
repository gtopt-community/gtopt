// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_operation_runner.cpp
 * @brief     Operation tables applied to the LP (bounds, ledger starts)
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two scenes (inflows 11 and 5 m³/s) x three one-stage phases.  The table
 * classifies the stage by its inflow and by the reservoir volume, bounds
 * a right with it and sets a ledger at the start of the second stage.
 */

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/operation_runner.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/volume_right_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kOrWet = 11.0;
constexpr double kOrDry = 5.0;

[[nodiscard]] OperationTable or_table()
{
  return OperationTable {
      .uid = Uid {1},
      .name = "rule",
      .params = {{"q_min", 8.0}},
      .per_stage = {{"open", {0.0, 1.0, 0.0}}},
      .inputs =
          {
              {.name = "v", .volume = "rsv1"},
              {.name = "q", .inflow = {"inflow"}},
              {.name = "left", .right_in = "ledger"},
          },
      .outputs =
          {
              {.name = "deficit", .expr = "q < q_min"},
              {.name = "cap", .expr = "if(deficit, 3, 20)"},
              {.name = "set", .expr = "open"},
              {.name = "start", .expr = "0.25 * v"},
              {.name = "start_dv", .expr = "0.25"},
              {.name = "extra", .expr = "if(open, 0, left * 0 + 2)"},
          },
  };
}

[[nodiscard]] Planning or_planning()
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  std::vector<std::vector<std::vector<double>>> inflow;
  for (const double q : {kOrWet, kOrDry}) {
    inflow.emplace_back(3, std::vector<double>(4, q));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {inflow};
  planning.system.flow_right_array.push_back(FlowRight {
      .uid = Uid {1},
      .name = "right",
      .junction_a = SingleId {Uid {1}},
      .fmax_table = "rule.cap",
  });
  planning.system.volume_right_array.push_back(VolumeRight {
      .uid = Uid {1},
      .name = "ledger",
      .emax = 60.0,
      .eini = 10.0,
      .use_state_variable = true,
      .start_set_if = "rule.set",
      .start_set = "rule.start",
      .start_add = "rule.extra",
  });
  planning.system.operation_table_array.push_back(or_table());
  return planning;
}

[[nodiscard]] double or_right_cap(SystemLP& sys)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& fr = sys.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto col = fr.flow_cols_at(scenario, stage).begin()->second;
  return sys.linear_interface().get_col_upp()[col];
}

struct OrLedger
{
  double coeff {};  ///< Of the incoming balance, first block
  double low {};
  double upp {};
};

[[nodiscard]] OrLedger or_ledger(SystemLP& sys)
{
  sys.ensure_lp_built();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& vr = sys.element<VolumeRightLP>(VolumeRightLPSId {Uid {1}});
  const auto start = vr.find_start_col(scenario, stage);
  REQUIRE(start.has_value());
  const auto col = start.value_or(ColIndex {0});
  auto& li = sys.linear_interface();
  const auto row =
      vr.energy_rows_at(scenario, stage).at(stage.blocks().front().uid());
  return {
      .coeff = li.get_coeff(row, vr.eini_col_at(scenario, stage)),
      .low = li.get_col_low()[col],
      .upp = li.get_col_upp()[col],
  };
}

[[nodiscard]] std::string or_error(const Planning& planning)
{
  try {
    const OperationRunner runner(planning.system);
  } catch (const std::invalid_argument& e) {
    return e.what();
  }
  return {};
}

}  // namespace

TEST_CASE("OperationTable JSON round trip")  // NOLINT
{
  auto planning = or_planning();
  const auto again = parse_planning_json(
      R"({"system": {"name": "s", "operation_table_array": [
        {"uid": 3, "name": "t", "params": {"a": 1.5},
         "per_stage": {"b": [1, 2]},
         "inputs": [{"name": "f", "seepage": "r",
           "segments": [{"volume": 0, "slope": 1, "constant": 2}]},
           {"name": "p", "prev": "x", "initial": 4}],
         "outputs": [{"name": "x", "expr": "a + b + f + p"}]}]}})");
  REQUIRE(again.system.operation_table_array.size() == 1);
  const auto& table = again.system.operation_table_array.front();
  CHECK(table.uid == Uid {3});
  CHECK(table.params.at("a") == doctest::Approx(1.5));
  REQUIRE(table.per_stage.at("b").size() == 2);
  CHECK(table.per_stage.at("b")[1] == doctest::Approx(2.0));
  REQUIRE(table.inputs.size() == 2);
  CHECK(table.inputs[0].segments.at(0).constant == doctest::Approx(2.0));
  CHECK(table.inputs[1].prev.value_or("") == "x");
  CHECK(table.inputs[1].initial.value_or(0.0) == doctest::Approx(4.0));
  CHECK(table.outputs.at(0).expr == "a + b + f + p");
}

TEST_CASE("OperationRunner sets bounds and ledger starts")  // NOLINT
{
  PlanningLP plp(or_planning());
  auto& wet = plp.system(first_scene_index(), PhaseIndex {0});
  auto& dry = plp.system(SceneIndex {1}, PhaseIndex {0});

  SUBCASE("a bound follows the inflow of each scenario")
  {
    CHECK(or_right_cap(wet) == doctest::Approx(20.0));
    CHECK(or_right_cap(dry) == doctest::Approx(3.0));
  }

  SUBCASE("an added volume keeps the incoming balance")
  {
    const auto ledger = or_ledger(wet);
    CHECK(ledger.coeff != doctest::Approx(0.0));
    CHECK(ledger.low == doctest::Approx(2.0));
    CHECK(ledger.upp == doctest::Approx(2.0));
  }

  SUBCASE("a set ledger drops it, so its cut slope is zero")
  {
    const auto ledger =
        or_ledger(plp.system(first_scene_index(), PhaseIndex {1}));
    CHECK(ledger.coeff == doctest::Approx(0.0));
    CHECK(ledger.low == doctest::Approx(25.0));  // 0.25 x 100 hm³
    CHECK(ledger.upp == doctest::Approx(25.0));
  }

  SUBCASE("an aperture inflow rewrites the bound, and back")
  {
    wet.ensure_lp_built();
    auto& li = wet.linear_interface();
    const auto& scenario = wet.scene().scenarios().front();
    const auto& flow = wet.element<FlowLP>(FlowLPSId {Uid {1}});
    REQUIRE(wet.operation_runner() != nullptr);
    for (const double q : {kOrDry, kOrWet}) {
      CAPTURE(q);
      REQUIRE(flow.update_aperture(
          li,
          scenario,
          [q](StageUid /*st*/, BlockUid /*bl*/) -> std::optional<double>
          { return q; },
          wet.phase().stages().front()));
      wet.operation_runner()->apply_inflows(li);
      CHECK(or_right_cap(wet) == doctest::Approx(q < 8.0 ? 3.0 : 20.0));
    }
  }
}

TEST_CASE("OperationRunner follows the forward state in SDDP")  // NOLINT
{
  PlanningLP plp(or_planning());
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 4;
  opts.cut_sharing = CutSharingMode::none;
  opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(results->back().lower_bound <= results->back().upper_bound + 1.0e-6);

  // The second stage starts at a quarter of the volume the first one left.
  auto& first = plp.system(first_scene_index(), PhaseIndex {0});
  auto& second = plp.system(first_scene_index(), PhaseIndex {1});
  REQUIRE(second.operation_runner() != nullptr);
  const auto& stage = second.phase().stages().front();
  const auto* values = second.operation_runner()->values(
      second.scene().scenarios().front().uid(), stage.uid());
  REQUIRE(values != nullptr);
  const auto& rsv = first.element<ReservoirLP>(ReservoirLPSId {Uid {1}});
  const auto& prev_stage = first.phase().stages().front();
  const auto efin = first.linear_interface().get_col_sol()[rsv.efin_col_at(
      first.scene().scenarios().front(), prev_stage)];
  CHECK(values->at("rule.start") == doctest::Approx(0.25 * efin));
}

TEST_CASE("OperationRunner rejects unsupported tables")  // NOLINT
{
  auto planning = or_planning();
  CHECK(or_error(planning).empty());

  SUBCASE("unknown output")
  {
    planning.system.flow_right_array[0].fmax_table = "rule.nothing";
    CHECK(or_error(planning).contains("rule.nothing"));
  }
  SUBCASE("a ledger start may not use the inflow of its stage")
  {
    planning.system.volume_right_array[0].start_set = "rule.cap";
    CHECK(or_error(planning).contains("inflow of its own stage"));
  }
  SUBCASE("a condition needs a value")
  {
    planning.system.volume_right_array[0].start_set = std::nullopt;
    CHECK(or_error(planning).contains("start_set"));
  }
  SUBCASE("a slope needs its volume")
  {
    planning.system.volume_right_array[0].start_set_slope = "rule.start_dv";
    CHECK(or_error(planning).contains("start_set_volume"));
  }
  SUBCASE("not together with a reset")
  {
    planning.system.volume_right_array[0].reset_monthly = true;
    CHECK(or_error(planning).contains("reset_monthly"));
  }
  SUBCASE("not together with a rule")
  {
    planning.system.flow_right_array[0].fcost = 1.0;
    CHECK(or_error(planning).contains("fcost"));
  }
  SUBCASE("a solved value needs class('name').attribute")
  {
    planning.system.operation_table_array[0].inputs.push_back({
        .name = "spill",
        .prev_sol = "x",
    });
    CHECK(or_error(planning).contains("prev_sol"));
  }
  SUBCASE("unknown aggregate")
  {
    planning.system.operation_table_array[0].inputs.push_back({
        .name = "spill",
        .prev_sol = "flow_right('right').flow",
        .aggregate = "peak",
    });
    CHECK(or_error(planning).contains("peak"));
  }
}

TEST_CASE("OperationRunner reads the solution of the previous stage")  // NOLINT
{
  auto planning = or_planning();
  // Forced to a known flow: 3 m³/s in the dry scene, 20 m³/s is not
  // reachable in the wet one, so only the dry scene is checked.
  auto& table = planning.system.operation_table_array[0];
  table.inputs.push_back({
      .name = "q_prev",
      .prev_sol = "flow_right('right').flow",
  });
  table.inputs.push_back({
      .name = "v_prev",
      .prev_sol = "flow_right('right').flow",
      .aggregate = "volume",
  });
  table.outputs.push_back({.name = "seen", .expr = "q_prev"});
  table.outputs.push_back({.name = "seen_volume", .expr = "v_prev"});
  table.outputs.push_back({.name = "floor", .expr = "if(deficit, 2, 0)"});
  planning.system.flow_right_array[0].fmin_table = "rule.floor";

  PlanningLP plp(planning);
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 2;
  opts.cut_sharing = CutSharingMode::none;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  REQUIRE(sddp.solve().has_value());

  const SceneIndex dry {1};
  auto& first = plp.system(dry, PhaseIndex {0});
  auto& second = plp.system(dry, PhaseIndex {1});
  const auto& scenario = first.scene().scenarios().front();
  const auto& stage = first.phase().stages().front();
  const auto& fr = first.element<FlowRightLP>(FlowRightLPSId {Uid {1}});
  const auto sol = first.linear_interface().get_col_sol();
  double mean = 0.0;
  for (const auto& block : stage.blocks()) {
    mean += sol[fr.flow_cols_at(scenario, stage).at(block.uid())]
        * block.duration() / stage.duration();
  }
  CHECK(mean >= 2.0 - 1.0e-9);

  REQUIRE(second.operation_runner() != nullptr);
  const auto* const values = second.operation_runner()->values(
      scenario.uid(), second.phase().stages().front().uid());
  REQUIRE(values != nullptr);
  CHECK(values->at("rule.seen") == doctest::Approx(mean));
  CHECK(values->at("rule.seen_volume")
        == doctest::Approx(mean * 0.0036 * stage.duration()));

  // The first stage of the horizon has no previous solution.
  const auto* const start =
      first.operation_runner()->values(scenario.uid(), stage.uid());
  REQUIRE(start != nullptr);
  CHECK(start->at("rule.seen") == doctest::Approx(0.0));
}

TEST_CASE("OperationRunner reads a renewed right before its reset")  // NOLINT
{
  // PLP adds the unused part of last year's electric right to the
  // compensation, not the new year's right.
  auto planning = or_planning();
  auto& stages = planning.simulation.stage_array;
  REQUIRE(stages.size() == 3);
  stages[0].month = MonthType::december;
  stages[1].month = MonthType::january;
  stages[2].month = MonthType::february;
  VolumeRight annual {
      .uid = Uid {2},
      .name = "annual",
      .emax = 50.0,
      .eini = 30.0,
      .use_state_variable = true,
  };
  SUBCASE("reset_month")
  {
    annual.reset_month = MonthType::january;
  }
  SUBCASE("reset_monthly")
  {
    annual.reset_monthly = true;
  }
  planning.system.volume_right_array.push_back(annual);
  auto& table = planning.system.operation_table_array[0];
  table.inputs.push_back({.name = "unused", .right_in = "annual"});
  table.outputs.push_back({.name = "seen", .expr = "unused"});

  PlanningLP plp(planning);
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 2;
  opts.cut_sharing = CutSharingMode::none;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  REQUIRE(sddp.solve().has_value());

  auto& before = plp.system(first_scene_index(), PhaseIndex {0});
  auto& january = plp.system(first_scene_index(), PhaseIndex {1});
  const auto& scenario = before.scene().scenarios().front();
  const auto& old_stage = before.phase().stages().front();
  const auto& new_stage = january.phase().stages().front();
  const VolumeRightLPSId annual_id {Uid {2}};

  const auto efin_col = before.element<VolumeRightLP>(annual_id).find_efin_col(
      scenario, old_stage);
  REQUIRE(efin_col.has_value());
  const double left =
      before.linear_interface().get_col_sol()[efin_col.value_or(ColIndex {0})];
  CHECK(left <= 30.0 + 1.0e-9);

  // The right itself starts the stage renewed.
  const auto eini_col = january.element<VolumeRightLP>(annual_id).eini_col_at(
      scenario, new_stage);
  CHECK(january.linear_interface().get_col_low()[eini_col]
        == doctest::Approx(50.0));

  REQUIRE(january.operation_runner() != nullptr);
  const auto* const values =
      january.operation_runner()->values(scenario.uid(), new_stage.uid());
  REQUIRE(values != nullptr);
  CHECK(values->at("rule.seen") == doctest::Approx(left));
}

TEST_CASE("OperationRunner takes a debit off a set ledger")  // NOLINT
{
  auto planning = or_planning();
  // 12 hm³ used so far: 12 spent, or 38 left of 50.
  double eini = 12.0;
  auto mode = ResetDebitMode::spent;
  double volume = 25.0;
  double slope = -1.0;
  SUBCASE("spent counter") {}
  SUBCASE("remaining allowance")
  {
    eini = 38.0;
    mode = ResetDebitMode::remaining;
    volume = 25.0 - 50.0;
    slope = 1.0;
  }
  SUBCASE("more used than the right: it starts empty, without slope")
  {
    eini = 40.0;
    volume = 0.0;
    slope = 0.0;
  }
  auto& rights = planning.system.volume_right_array;
  rights.push_back(VolumeRight {
      .uid = Uid {2},
      .name = "advance",
      .emax = 50.0,
      .eini = eini,
      .use_state_variable = true,
  });
  rights[0].reset_debit_right = SingleId {Name {"advance"}};
  rights[0].reset_debit_mode = mode;

  PlanningLP plp(planning);
  auto& sys = plp.system(first_scene_index(), PhaseIndex {1});
  const auto ledger = or_ledger(sys);
  CHECK(ledger.coeff == doctest::Approx(0.0));
  CHECK(ledger.low == doctest::Approx(volume));
  CHECK(ledger.upp == doctest::Approx(volume));

  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& own = sys.element<VolumeRightLP>(VolumeRightLPSId {Uid {1}});
  const auto& debit = sys.element<VolumeRightLP>(VolumeRightLPSId {Uid {2}});
  const auto row =
      own.energy_rows_at(scenario, stage).at(stage.blocks().front().uid());
  const auto& li = sys.linear_interface();
  const auto start = own.find_start_col(scenario, stage);
  REQUIRE(start.has_value());
  CHECK(li.get_coeff(row, debit.eini_col_at(scenario, stage))
        == doctest::Approx(slope
                           * li.get_coeff(row, start.value_or(ColIndex {0}))));
}

TEST_CASE("OperationRunner gives a granted right its slope")  // NOLINT
{
  auto planning = or_planning();
  auto& right = planning.system.volume_right_array[0];
  right.start_set_volume = "rsv1";
  right.start_set_slope = "rule.start_dv";
  // Granted 0.25 x 100 hm³: the volume column brings it all.
  double volume = 0.0;
  double slope = 0.25;
  SUBCASE("within the cap") {}
  SUBCASE("clamped at the cap: a constant")
  {
    right.emax = 20.0;
    volume = 20.0;
    slope = 0.0;
  }

  PlanningLP plp(planning);
  auto& sys = plp.system(first_scene_index(), PhaseIndex {1});
  const auto ledger = or_ledger(sys);
  CHECK(ledger.coeff == doctest::Approx(0.0));
  CHECK(ledger.low == doctest::Approx(volume));
  CHECK(ledger.upp == doctest::Approx(volume));

  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& own = sys.element<VolumeRightLP>(VolumeRightLPSId {Uid {1}});
  const auto& rsv = sys.element<ReservoirLP>(ReservoirLPSId {Uid {1}});
  const auto row =
      own.energy_rows_at(scenario, stage).at(stage.blocks().front().uid());
  const auto& li = sys.linear_interface();
  const auto start = own.find_start_col(scenario, stage);
  REQUIRE(start.has_value());
  CHECK(li.get_coeff(row, rsv.eini_col_at(scenario, stage))
        == doctest::Approx(slope
                           * li.get_coeff(row, start.value_or(ColIndex {0}))));
}
