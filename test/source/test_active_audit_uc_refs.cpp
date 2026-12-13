// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_uc_refs.cpp
 * @brief     UserConstraint terms on stranded / bundled inactive elements
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extends. An element that is active but whose required
 * part is out of service (a generator on an inactive bus, a line with an
 * inactive end bus, a gas pipe with an inactive node) builds nothing; a
 * user-constraint term on it is an implicit 0 counted as an "inactive
 * element" drop.  Before, the term was a scope mismatch (an error under
 * `constraint_mode = strict`), or "unknown gas_pipe" when no element of
 * the class had registered the attribute yet.  A DecisionVariable
 * bundled in a UserModel and inactive in a stage is an implicit 0 too
 * (before, the activity probe only knew standalone variables), whether
 * the constraint is bundled in the model or standalone.
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace
{

/// Two single-block stages, strict constraint mode; @p body is the system
/// body (without the name) and @p ucs the user_constraint_array items.
[[nodiscard]] std::string uc_refs_json(std::string_view body,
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
    "name": "uc_refs",
    {},
    "user_constraint_array": [ {} ]
  }}
}})js",
                     body,
                     ucs);
}

[[nodiscard]] Planning uc_refs_parse(const std::string& json)
{
  Planning base;
  base.merge(parse_planning_json(json));
  if (SolverRegistry::instance().has_solver("highs")) {
    base.options.lp_matrix_options.solver_name = "highs";
  }
  return base;
}

[[nodiscard]] std::size_t uc_refs_dropped(const PlanningLP& plp,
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

/// Two buses joined by a line; g1 (10 $/MWh) on b1, g2 (5 $/MWh) on b2
/// whose bus follows @p b2_active; d1 = 50 MW on b1.
[[nodiscard]] std::string two_bus_body(std::string_view b2_active)
{
  return std::format(R"js("bus_array": [ {{ "uid": 1, "name": "b1" }},
      {{ "uid": 2, "name": "b2", "active": {} }} ],
    "line_array": [ {{ "uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
      "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 }},
      {{ "uid": 2, "name": "g2", "bus": 2, "gcost": 5, "capacity": 100 }} ])js",
                     b2_active);
}

}  // namespace

TEST_CASE(  // NOLINT
    "Active audit UC: generator on a bus inactive later is an implicit 0")
{
  // Stage 1: g2 ≤ 30 binds (30 × 5 + 20 × 10 = 350).  Stage 2: b2 is out
  // of service, g2 builds nothing and the term is 0 (500): 850.
  PlanningLP plp(uc_refs_parse(uc_refs_json(two_bus_body("[1, 0]"),
                                            R"js({ "uid": 1, "name": "g2cap",
             "expression": "generator('g2').generation <= 30" })js")));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(850.0));
  CHECK(uc_refs_dropped(plp, "g2cap", "inactive element") == 1);
}

TEST_CASE(  // NOLINT
    "Active audit UC: generator on a bus inactive first is an implicit 0")
{
  // b2 out of service in stage 1: the g2 term is 0 there (500); stage 2:
  // g2 ≤ 30 binds (350).
  PlanningLP plp(uc_refs_parse(uc_refs_json(two_bus_body("[0, 1]"),
                                            R"js({ "uid": 1, "name": "g2cap",
             "expression": "generator('g2').generation <= 30" })js")));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(850.0));
  CHECK(uc_refs_dropped(plp, "g2cap", "inactive element") == 1);
}

TEST_CASE(  // NOLINT
    "Active audit UC: line with an inactive end bus is an implicit 0")
{
  // The line term is 0 in stage 2 (b2 out of service); stage 1 caps the
  // import from b2 at 30.
  PlanningLP plp(uc_refs_parse(uc_refs_json(two_bus_body("[1, 0]"),
                                            R"js({ "uid": 1, "name": "lcap",
             "expression": "line('l12').flow >= -30" })js")));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(850.0));
  CHECK(uc_refs_dropped(plp, "lcap", "inactive element") == 1);
}

TEST_CASE(  // NOLINT
    "Active audit UC: gas pipe with an inactive node is an implicit 0")
{
  // The only pipe; node T is out of service in stage 1, so the pipe
  // builds nothing there.  Before the fix stage 1 failed with "unknown
  // gas_pipe" (no element of the class had registered `flow` yet).
  constexpr std::string_view body =
      R"js("bus_array": [ { "uid": 1, "name": "b1" } ],
    "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
    "generator_array": [
      { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 } ],
    "gas_node_array": [
      { "uid": 1, "name": "S", "pmin": 30, "pmax": 70 },
      { "uid": 2, "name": "T", "pmin": 30, "pmax": 70, "active": [0, 1] } ],
    "gas_supply_array": [ { "uid": 1, "name": "SUPPLY", "gas_node": "S",
      "fmax": 1000, "cost": 1 } ],
    "gas_demand_array": [ { "uid": 1, "name": "CITY", "gas_node": "T",
      "load": 50, "fail_cost": 3000 } ],
    "gas_pipe_array": [ { "uid": 1, "name": "S_T", "gas_node_a": "S",
      "gas_node_b": "T", "weymouth_mode": "none", "fmax": 300 } ])js";
  PlanningLP plp(uc_refs_parse(uc_refs_json(body,
                                            R"js({ "uid": 1, "name": "pcap",
             "expression": "gas_pipe('S_T').flow <= 40" })js")));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  CHECK(uc_refs_dropped(plp, "pcap", "inactive element") == 1);
}

TEST_CASE(  // NOLINT
    "Active audit UC: bundled DecisionVariable inactive in stage 1")
{
  // The only decision variable lives in a UserModel and is out of
  // service in stage 1; the model's own constraint `kmin` reads it.  Its
  // term is an implicit 0 there (the bundled variable has an activity
  // probe).  Before the fix strict mode threw ("unknown attribute").
  // The same constraint as a STANDALONE user constraint reads the bundled
  // variable too (before, the standalone constraints were
  // built before the user models' columns existed).
  constexpr std::string_view model_head =
      R"js("bus_array": [ { "uid": 1, "name": "b1" } ],
    "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 10 } ],
    "generator_array": [
      { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 } ],
    "user_model_array": [ { "uid": 1, "name": "m",
      "variable_array": [ { "uid": 7, "name": "knob", "lower_bound": 0,
        "upper_bound": 100, "cost": 1, "cost_type": "raw",
        "active": [0, 1] } ])js";
  constexpr std::string_view kmin = R"js({ "uid": 1, "name": "kmin",
        "expression": "decision_variable('knob').value >= 3" })js";

  for (const bool standalone : {false, true}) {
    CAPTURE(standalone);
    const auto body = standalone ? std::format("{} }} ]", model_head)
                                 : std::format(R"js({},
      "constraint_array": [ {} ] }} ])js",
                                               model_head,
                                               kmin);
    PlanningLP plp(uc_refs_parse(uc_refs_json(body, standalone ? kmin : "")));
    auto res = plp.resolve();
    REQUIRE(res.has_value());
    const auto& li = plp.systems().front().front().linear_interface();
    // Stage 1: no term left, the row is not built (100).  Stage 2: knob = 3
    // at 1 $ (100 + 3).
    CHECK(li.get_obj_value() == doctest::Approx(100.0 + 103.0));
  }
}
