// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_user_model_var.cpp
 * @brief     Standalone UserConstraint referencing a UserModel variable
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 *: the standalone user constraints (top-level
 * `user_constraint_array` and PAMPL) were built before the user models,
 * so a reference to a variable bundled in a UserModel found no column:
 * strict mode threw, and with any standalone DecisionVariable around the
 * term was silently dropped as an LP-attr-dormant 0.  The bundled
 * variables' columns are now built before the first standalone
 * constraint.
 */

#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace uc_user_model_var_test  // unique outer namespace (unity-build safe)
{
namespace
{

/// Two single-block stages, strict constraint mode; one bus, g1
/// (10 $/MWh, 100 MW) serving d1 (10 MW); a UserModel `m` bundling the
/// raw-cost variable `knob` (1 $/unit, active per @p knob_active) and no
/// constraint of its own.  @p extra adds system members (with a leading
/// comma) and @p ucs fills the top-level user_constraint_array.
[[nodiscard]] std::string um_var_json(std::string_view knob_active,
                                      std::string_view extra,
                                      std::string_view ucs)
{
  return std::format(R"js({{
  "options": {{
    "annual_discount_rate": 0.0,
    "constraint_mode": "strict",
    "model_options": {{ "scale_objective": 1, "demand_fail_cost": 1000 }}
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
    "name": "uc_user_model_var",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 10 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 }} ],
    "user_model_array": [ {{ "uid": 1, "name": "m",
      "variable_array": [ {{ "uid": 7, "name": "knob", "lower_bound": 0,
        "upper_bound": 100, "cost": 1, "cost_type": "raw"{} }} ] }} ]{},
    "user_constraint_array": [ {} ]
  }}
}})js",
                     knob_active,
                     extra,
                     ucs);
}

[[nodiscard]] Planning um_var_parse(const std::string& json)
{
  Planning base;
  base.merge(parse_planning_json(json));
  if (SolverRegistry::instance().has_solver("highs")) {
    base.options.lp_matrix_options.solver_name = "highs";
  }
  return base;
}

/// Build + solve; the raw objective of the single cell.
[[nodiscard]] double um_var_solve(Planning planning)
{
  PlanningLP plp(std::move(planning));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  return plp.systems().front().front().linear_interface().get_obj_value_raw();
}

/// `knob − g1 ≥ −7` with d1 = 10: knob ≥ 3 wherever knob is built.
constexpr std::string_view knob_floor_uc = R"js({ "uid": 1, "name": "kfloor",
    "expression":
      "decision_variable('knob').value - generator('g1').generation >= -7" })js";

}  // namespace
}  // namespace uc_user_model_var_test

using namespace uc_user_model_var_test;

TEST_CASE(  // NOLINT
    "UserConstraint - UserModel variable from a JSON constraint")
{
  // 2 stages × 10 MWh × 10 $ = 200, plus knob = 3 at 1 $ in each stage.
  SUBCASE("no standalone DecisionVariable")
  {
    const auto obj =
        um_var_solve(um_var_parse(um_var_json("", "", knob_floor_uc)));
    CHECK(obj == doctest::Approx(200.0 + 6.0));
  }
  SUBCASE("with a standalone DecisionVariable")
  {
    // Before the fix the knob term was silently dropped here (the class
    // attribute was registered by `other`), leaving `−g1 ≥ −7`: 3 MWh of
    // unserved load per stage.
    const auto obj = um_var_solve(um_var_parse(um_var_json("",
                                                           R"js(,
    "decision_variable_array": [ { "uid": 3, "name": "other",
      "lower_bound": 0, "upper_bound": 1 } ])js",
                                                           knob_floor_uc)));
    CHECK(obj == doctest::Approx(200.0 + 6.0));
  }
}

TEST_CASE(  // NOLINT
    "UserConstraint - UserModel variable from a PAMPL constraint")
{
  auto planning = um_var_parse(um_var_json("", "", ""));
  auto parsed = PamplParser::parse(
      "constraint kfloor: decision_variable('knob').value"
      " - generator('g1').generation >= -7;",
      Uid {1});
  REQUIRE(parsed.constraints.size() == 1);
  auto& arr = planning.system.user_constraint_array;
  arr.insert(arr.end(),
             std::make_move_iterator(parsed.constraints.begin()),
             std::make_move_iterator(parsed.constraints.end()));
  CHECK(um_var_solve(std::move(planning)) == doctest::Approx(200.0 + 6.0));
}

TEST_CASE(  // NOLINT
    "UserConstraint - UserModel variable inactive in stage 1 is a 0 term")
{
  // Stage 1: knob is out of service, its term is 0: g1 ≤ 7, 3 MWh unserved
  // at 1000 $ (70 + 3000).  Stage 2: knob = 3 (100 + 3).
  PlanningLP plp(um_var_parse(
      um_var_json(R"js(, "active": [0, 1])js", "", knob_floor_uc)));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value_raw() == doctest::Approx(3070.0 + 103.0));

  const auto counts = plp.simulation().dropped_term_counts();
  const auto it = counts.find("kfloor");
  REQUIRE(it != counts.end());
  const auto rit = it->second.find("inactive element");
  REQUIRE(rit != it->second.end());
  CHECK(rit->second == 1);
}

TEST_CASE("UserConstraint - UserModel variable unknown name errors")  // NOLINT
{
  std::string msg;
  try {
    PlanningLP plp(um_var_parse(um_var_json("",
                                            "",
                                            R"js({ "uid": 1, "name": "kbad",
    "expression": "decision_variable('nope').value >= 3" })js")));
    auto res = plp.resolve();
    (void)res;
  } catch (const std::exception& ex) {
    msg = ex.what();
  }
  REQUIRE_FALSE(msg.empty());
  CHECK(msg.find("kbad") != std::string::npos);
  CHECK(msg.find("nope") != std::string::npos);
  CHECK(msg.find("unknown decision_variable") != std::string::npos);
}
