// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_inactive_storage.cpp
 * @brief     User-constraint terms on storage inactive in the first stage
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 *: a term on an element whose `active` schedule is off in
 * stage 1 and on in stage 2 must be an implicit 0 in stage 1 and a normal
 * term in stage 2, for every element class.  Before the fix the stage-1
 * row was built before the element had registered any column (it only
 * registers at the stage where it becomes active), so the resolver called
 * the reference unknown: `battery(7).charge` failed with "unknown battery
 * name 'uid:7'" (rc=3).  A truly unknown name / uid still errors.
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/solver_registry.hpp>

#include "log_capture.hpp"

using namespace gtopt;
using gtopt::test::LogCapture;

namespace uc_inactive_storage
{
namespace
{

/// One bus, two single-block stages, g1 + d1; @p storage is spliced into
/// the system body and @p ucs into `user_constraint_array`.
[[nodiscard]] std::string make_json(std::string_view storage,
                                    std::string_view ucs)
{
  return std::format(R"js({{
  "options": {{
    "annual_discount_rate": 0.0,
    "constraint_mode": "strict",
    "model_options": {{ "use_single_bus": true, "scale_objective": 1,
                        "demand_fail_cost": 1000 }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }}, {{ "uid": 2, "duration": 1 }} ],
    "stage_array": [
      {{ "uid": 1, "first_block": 0, "count_block": 1 }},
      {{ "uid": 2, "first_block": 1, "count_block": 1 }}
    ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "uc_inactive_storage",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "capacity": 50 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 200 }}
    ],
    {},
    "user_constraint_array": [ {} ]
  }}
}})js",
                     storage,
                     ucs);
}

/// The only battery (uid 1), inactive in stage 1, active in stage 2.
constexpr std::string_view battery_inactive_s1 = R"js("battery_array": [
      { "uid": 1, "name": "bat1", "bus": 1,
        "input_efficiency": 0.9, "output_efficiency": 0.9,
        "emin": 0, "emax": 100, "eini": 0, "capacity": 100,
        "pmax_charge": 20, "pmax_discharge": 20,
        "active": [0, 1] } ])js";

/// The only reservoir, inactive in stage 1, active in stage 2.
constexpr std::string_view reservoir_inactive_s1 = R"js("junction_array": [
      { "uid": 1, "name": "j1" },
      { "uid": 2, "name": "j_down", "drain": true } ],
    "waterway_array": [
      { "uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
        "fmin": 0, "fmax": 500 } ],
    "flow_array": [
      { "uid": 1, "name": "inflow1", "direction": 1, "junction": 1,
        "discharge": 20 } ],
    "reservoir_array": [
      { "uid": 1, "name": "rsv1", "junction": 1, "capacity": 1000,
        "emin": 0, "emax": 1000, "eini": 500,
        "active": [0, 1] } ])js";

[[nodiscard]] LpMatrixOptions named_rows()
{
  LpMatrixOptions opts;
  opts.col_with_names = true;
  opts.row_with_names = true;
  opts.col_with_name_map = true;
  opts.row_with_name_map = true;
  if (SolverRegistry::instance().has_solver("highs")) {
    opts.solver_name = "highs";
  }
  return opts;
}

[[nodiscard]] Planning parse(const std::string& json)
{
  Planning base;
  base.merge(parse_planning_json(json));
  if (SolverRegistry::instance().has_solver("highs")) {
    base.options.lp_matrix_options.solver_name = "highs";
  }
  return base;
}

/// Rows whose label contains @p name, in emission (= stage) order.
[[nodiscard]] std::vector<RowIndex> uc_inactive_rows_of(
    const LinearInterface& li, std::string_view name)
{
  std::vector<RowIndex> out;
  for (const auto& [label, idx] : li.row_name_map()) {
    if (label.contains(name)) {
      out.push_back(idx);
    }
  }
  std::ranges::sort(out);
  return out;
}

[[nodiscard]] std::size_t inactive_dropped(const PlanningLP& plp,
                                           const std::string& uc,
                                           const std::string& reason)
{
  const auto counts = plp.simulation().dropped_term_counts();
  const auto it = counts.find(uc);
  if (it == counts.end()) {
    return 0;
  }
  const auto rit = it->second.find(reason);
  return rit == it->second.end() ? 0 : rit->second;
}

/// The single column of @p cols (one block per stage).
template<typename Map>
[[nodiscard]] ColIndex only_col(const Map& cols)
{
  REQUIRE(cols.size() == 1);
  return cols.begin()->second;
}

[[nodiscard]] ColIndex g1_col(const SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage)
{
  for (const auto& g : sys.elements<GeneratorLP>()) {
    if (g.generator().name == "g1") {
      return only_col(g.generation_cols_at(scenario, stage));
    }
  }
  FAIL("g1 not found");
  return ColIndex {unknown_index};
}

/// Build + solve @p json; check the `<uc>` rows: stage 1 holds only the
/// g1 term (the storage term is an implicit 0, counted as an inactive
/// drop), stage 2 holds the storage term with @p storage_coeff relative
/// to g1's coefficient 1.  @p storage_col yields the stage-2 column.
template<typename StorageCol>
void check_inactive_then_active(const std::string& json,
                                const std::string& uc,
                                double storage_coeff,
                                StorageCol storage_col)
{
  PlanningLP plp(parse(json), named_rows());
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  CHECK(*res == 1);

  const auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto& sim = plp.simulation();
  const auto& scenario = sim.scenarios().front();
  const auto& stage1 = sim.stages().front();
  const auto& stage2 = sim.stages().back();

  const auto rows = uc_inactive_rows_of(li, uc);
  REQUIRE(rows.size() == 2);
  const auto s2_col = storage_col(sys, scenario, stage2);

  // Stage 1: the g1 term only; nothing on the stage-2 storage column.
  CHECK(li.get_coeff(rows[0], g1_col(sys, scenario, stage1))
        == doctest::Approx(1.0));
  CHECK(li.get_coeff(rows[0], s2_col) == doctest::Approx(0.0));
  CHECK(inactive_dropped(plp, uc, "inactive element") == 1);

  // Stage 2: the storage term with its coefficient (relative to g1, so
  // any row scaling cancels out).
  const double g1_coef = li.get_coeff(rows[1], g1_col(sys, scenario, stage2));
  REQUIRE(g1_coef != doctest::Approx(0.0));
  CHECK(li.get_coeff(rows[1], s2_col) / g1_coef
        == doctest::Approx(storage_coeff));
}

[[nodiscard]] ColIndex bat1_charge_col(const SystemLP& sys,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage)
{
  for (const auto& bat : sys.elements<BatteryLP>()) {
    if (bat.battery().name == "bat1") {
      return only_col(bat.finp_cols_at(scenario, stage));
    }
  }
  FAIL("bat1 not found");
  return ColIndex {unknown_index};
}

[[nodiscard]] ColIndex rsv1_volume_col(const SystemLP& sys,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage)
{
  for (const auto& rsv : sys.elements<ReservoirLP>()) {
    if (rsv.reservoir().name == "rsv1") {
      return only_col(rsv.energy_cols_at(scenario, stage));
    }
  }
  FAIL("rsv1 not found");
  return ColIndex {unknown_index};
}

[[nodiscard]] std::string uc_json(std::string_view name, std::string_view expr)
{
  return std::format(
      R"js({{ "uid": 1, "name": "{}", "expression": "{}" }})js", name, expr);
}

}  // namespace
}  // namespace uc_inactive_storage

using namespace uc_inactive_storage;

TEST_CASE(  // NOLINT
    "UC inactive storage - battery bare uid inactive in stage 1 is 0")
{
  // The exact shape: bare-uid reference, the only battery.
  check_inactive_then_active(
      make_json(battery_inactive_s1,
                uc_json("ucbatuid",
                        "2 * battery(1).charge + generator('g1').generation "
                        "<= 500")),
      "ucbatuid",
      2.0,
      bat1_charge_col);
}

TEST_CASE(  // NOLINT
    "UC inactive storage - battery name inactive in stage 1 is 0")
{
  check_inactive_then_active(
      make_json(battery_inactive_s1,
                uc_json("ucbatname",
                        "2 * battery('bat1').charge + "
                        "generator('g1').generation <= 500")),
      "ucbatname",
      2.0,
      bat1_charge_col);
}

TEST_CASE(  // NOLINT
    "UC inactive storage - battery inside sum(...) inactive in stage 1")
{
  SUBCASE("explicit ids")
  {
    LogCapture logs(1024);
    check_inactive_then_active(
        make_json(battery_inactive_s1,
                  uc_json("ucbatsum",
                          "2 * sum(battery('bat1').charge) + "
                          "generator('g1').generation <= 500")),
        "ucbatsum",
        2.0,
        bat1_charge_col);
    // Not reported as an unknown sum member.
    CHECK_FALSE(logs.contains("names 'bat1'"));
  }
  SUBCASE("all")
  {
    check_inactive_then_active(
        make_json(battery_inactive_s1,
                  uc_json("ucbatall",
                          "2 * sum(battery(all).charge) + "
                          "generator('g1').generation <= 500")),
        "ucbatall",
        2.0,
        bat1_charge_col);
  }
}

TEST_CASE(  // NOLINT
    "UC inactive storage - reservoir inactive in stage 1 is 0")
{
  SUBCASE("name")
  {
    check_inactive_then_active(
        make_json(reservoir_inactive_s1,
                  uc_json("ucrsvname",
                          "reservoir('rsv1').volume + "
                          "generator('g1').generation <= 5000")),
        "ucrsvname",
        1.0,
        rsv1_volume_col);
  }
  SUBCASE("bare uid")
  {
    check_inactive_then_active(
        make_json(reservoir_inactive_s1,
                  uc_json("ucrsvuid",
                          "reservoir(1).volume + "
                          "generator('g1').generation <= 5000")),
        "ucrsvuid",
        1.0,
        rsv1_volume_col);
  }
}

TEST_CASE(  // NOLINT
    "UC inactive storage - PAMPL constraint on inactive battery")
{
  // PAMPL lowers through the same resolver; pin it anyway.
  auto base = parse(make_json(battery_inactive_s1, ""));
  const auto parsed = PamplParser::parse(R"pampl(
    constraint ucbatpampl:
      2 * battery(1).charge + generator('g1').generation <= 500;
  )pampl");
  REQUIRE(parsed.constraints.size() == 1);
  base.system.user_constraint_array = parsed.constraints;

  PlanningLP plp(std::move(base), named_rows());
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  const auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto& sim = plp.simulation();
  const auto rows = uc_inactive_rows_of(li, "ucbatpampl");
  REQUIRE(rows.size() == 2);
  const auto s2_col =
      bat1_charge_col(sys, sim.scenarios().front(), sim.stages().back());
  CHECK(li.get_coeff(rows[0], s2_col) == doctest::Approx(0.0));
  CHECK(li.get_coeff(rows[1], s2_col) != doctest::Approx(0.0));
  CHECK(inactive_dropped(plp, "ucbatpampl", "inactive element") == 1);
}

TEST_CASE(  // NOLINT
    "UC inactive storage - unknown battery name / uid still errors")
{
  SUBCASE("unknown name")
  {
    CHECK_THROWS_WITH_AS(
        PlanningLP(parse(
            make_json(battery_inactive_s1,
                      uc_json("ucbadname", "battery('nope').charge <= 5")))),
        doctest::Contains("unknown battery name 'nope'"),
        std::runtime_error);
  }
  SUBCASE("unknown bare uid")
  {
    CHECK_THROWS_WITH_AS(PlanningLP(parse(make_json(
                             battery_inactive_s1,
                             uc_json("ucbaduid", "battery(99).charge <= 5")))),
                         doctest::Contains("unknown battery uid 99"),
                         std::runtime_error);
  }
  SUBCASE("attribute typo is still caught where the battery is active")
  {
    CHECK_THROWS_WITH_AS(
        PlanningLP(
            parse(make_json(battery_inactive_s1,
                            uc_json("ucbadattr", "battery(1).chrage <= 5")))),
        doctest::Contains("unknown attribute 'chrage' on battery"),
        std::runtime_error);
  }
}
