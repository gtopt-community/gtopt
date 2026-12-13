// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_user_model.cpp
 * @brief     Active-schedule audit: UserModel.active gates its bundle
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `UserModel.active` was parsed and ignored: the bundled variables and
 * constraints were built in every stage.  An inactive model now builds
 * nothing in the stage; a bundled variable with no schedule of its own
 * inherits the model's.
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>

#include "active_audit_helpers.hpp"

using namespace gtopt;
using gtopt::test::audit_options;
using gtopt::test::audit_run;

namespace
{

/// One bus, g1 (10 $/MWh) serving d1 (10 MW); a bundle forcing a raw-cost
/// knob (7 $/unit) to >= 3 in every block where it is built.
[[nodiscard]] std::string user_model_json(std::string_view active)
{
  return std::format(R"({{
  "name": "user_model_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 10 }} ],
  "user_model_array": [ {{ "uid": 1, "name": "m" {},
    "variable_array": [ {{ "uid": 1, "name": "knob", "lower_bound": 0,
                          "upper_bound": 100, "cost": 7,
                          "cost_type": "raw" }} ],
    "constraint_array": [ {{ "uid": 1, "name": "force",
        "expression": "decision_variable('knob').value >= 3" }} ] }} ]
}})",
                     active);
}

}  // namespace

TEST_CASE("Active audit: UserModel.active gates its bundle")  // NOLINT
{
  // 2 stages × 10 MWh × 10 $/MWh = 200 of dispatch; each built block adds
  // 3 × 7 = 21 of knob cost.
  auto always = audit_run(user_model_json(""), 2, audit_options());
  const double obj_always = always->solve();
  REQUIRE_FALSE(std::isnan(obj_always));
  CHECK(obj_always == doctest::Approx(200.0 + (2 * 21.0)));

  auto stage1 =
      audit_run(user_model_json(R"(, "active": [1, 0])"), 2, audit_options());
  const double obj_stage1 = stage1->solve();
  REQUIRE_FALSE(std::isnan(obj_stage1));
  CHECK(obj_stage1 == doctest::Approx(200.0 + 21.0));
  // The stage-2 LP holds neither the knob column nor the force row.
  CHECK(stage1->li().get_numcols() == always->li().get_numcols() - 1);
  CHECK(stage1->li().get_numrows() == always->li().get_numrows() - 1);

  auto never =
      audit_run(user_model_json(R"(, "active": 0)"), 2, audit_options());
  const double obj_never = never->solve();
  REQUIRE_FALSE(std::isnan(obj_never));
  CHECK(obj_never == doctest::Approx(200.0));
}

TEST_CASE(  // NOLINT
    "Active audit: block_state DecisionVariable commissioned mid-phase")
{
  // One phase, three one-block stages; `vol` is out of service in stage 1
  // and its block-state chain (vol − prev(vol) = 10) restarts at
  // initial_value 50 in stage 2: vol = 60, 70.  Before the fix stage 2
  // threw ("could not find the previous stage's end column").  The
  // stage-1 balance row has no term left and is not emitted.
  constexpr std::string_view json = R"({
  "name": "dv_block_state_mid_phase",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 1, "capacity": 100 } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 5 } ],
  "decision_variable_array": [
    { "uid": 101, "name": "vol", "scope": "block", "lower_bound": 0,
      "upper_bound": 1000, "link": true, "block_state": true,
      "initial_value": 50, "cost": 1, "cost_type": "raw",
      "active": [0, 1, 1] } ],
  "user_constraint_array": [
    { "uid": 201, "name": "bal",
      "expression":
        "decision_variable('vol').value - prev(decision_variable('vol').value) = 10" } ]
})";
  auto run = audit_run(json, 3, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Dispatch 3 × 5 × 1 = 15, plus vol 60 + 70 at 1 $/unit.
  CHECK(obj == doctest::Approx(15.0 + 60.0 + 70.0));
  CHECK(run->census("DecisionVariable", 1).total() == 0);
}
