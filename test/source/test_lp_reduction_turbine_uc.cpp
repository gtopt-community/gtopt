// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_reduction_turbine_uc.cpp
 * @brief     lp_reduction + a user constraint on a turbine whose generator
 *            is off for a whole stage of a multi-stage phase
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression (CL-PE study, CL_MACHICURA_min_flow): under `lp_reduction` a
 * generator with pmax = 0 on every block of a stage registers no
 * generation column there, so its junction-mode turbine registers no
 * `flow` either.  In a phase holding several stages the user-constraint
 * classifier found the turbine's flow registered at an EARLIER stage of
 * the same LP and reported a "registration / scope mismatch" (an error
 * under constraint_mode=strict) although the term is the same implicit 0
 * as the generator's own zero-capacity block.  The reduced LP must solve
 * to the un-reduced optimum, with the same bus duals.
 */

#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{

/// One bus, ONE phase of three single-block stages.  River inflow 30 m³/s
/// into `j_up`, leaving through turbine `t1` (rate 1 MW per m³/s, into
/// generator `gh`) or the spillway `spill`.  `gh` is off (pmax = 0) for
/// the whole of stage 2.  The hard min-flow UC reads the turbine flow.
[[nodiscard]] std::string turbine_uc_json(bool reduce,
                                          std::string_view turbine_extra,
                                          std::string_view spill)
{
  return std::format(R"js({{
  "options": {{
    "annual_discount_rate": 0.0,
    "constraint_mode": "strict",
    "model_options": {{ "use_single_bus": true, "scale_objective": 1,
                        "demand_fail_cost": 1000, "lp_reduction": {} }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }}, {{ "uid": 2, "duration": 1 }},
                     {{ "uid": 3, "duration": 1 }} ],
    "stage_array": [
      {{ "uid": 1, "first_block": 0, "count_block": 1 }},
      {{ "uid": 2, "first_block": 1, "count_block": 1 }},
      {{ "uid": 3, "first_block": 2, "count_block": 1 }}
    ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "lpred_turbine_uc",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "gth", "bus": 1, "gcost": 100, "capacity": 200 }},
      {{ "uid": 2, "name": "gh", "bus": 1, "gcost": 0, "capacity": 100,
         "pmax": [[100], [0], [100]] }}
    ],
    "junction_array": [
      {{ "uid": 1, "name": "j_up" }},
      {{ "uid": 2, "name": "j_down", "drain": true }}
    ],
    "flow_array": [ {{ "uid": 1, "name": "river", "direction": 1,
                       "junction": "j_up", "discharge": 30 }} ],
    "turbine_array": [ {{ "uid": 1, "name": "t1", "generator": "gh",
                          "junction_a": "j_up", "junction_b": "j_down",
                          "production_factor": 1 {} }} ]{},
    "user_constraint_array": [
      {{ "uid": 1, "name": "t1_min_flow",
         "expression": "turbine('t1').flow {} >= 20" }}
    ]
  }}
}})js",
                     reduce ? "true" : "false",
                     turbine_extra,
                     spill.empty() ? "" : R"js(,
    "waterway_array": [ { "uid": 1, "name": "spill", "junction_a": "j_up",
                          "junction_b": "j_down", "fmin": 0, "fmax": 1000 } ])js",
                     spill.empty() ? "" : "+ waterway('spill').flow");
}

struct Solved
{
  double obj {0.0};
  std::vector<double> lmp;  ///< bus b1 balance dual per stage
};

[[nodiscard]] Solved solve(const std::string& json)
{
  PlanningLP plp(parse_planning_json(json));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto duals = li.get_row_dual();
  Solved r {
      .obj = li.get_obj_value(),
      .lmp = {},
  };
  const auto& scenario = sys.scene().scenarios().front();
  const auto& bus = sys.elements<BusLP>().front();
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& [buid, row] : bus.balance_rows_at(scenario, stage)) {
      r.lmp.push_back(duals[row]);
    }
  }
  return r;
}

void check_same(const Solved& on, const Solved& off)
{
  CHECK(on.obj == doctest::Approx(off.obj));
  REQUIRE(on.lmp.size() == off.lmp.size());
  for (std::size_t i = 0; i < on.lmp.size(); ++i) {
    CHECK(on.lmp[i] == doctest::Approx(off.lmp[i]));
  }
}

}  // namespace

TEST_CASE(
    "lp_reduction: UC on a turbine flow, generator off for a whole stage")  // NOLINT
{
  // Stage 2: gh is off, so its 30 m³/s spill; stages 1 and 3 turbine it.
  // Thermal: 20 + 50 + 20 MW at 100 $/MWh.
  const auto off = solve(turbine_uc_json(/*reduce=*/false, "", "spill"));
  CHECK(off.obj == doctest::Approx(90.0 * 100.0));

  // Used to throw "registration / scope mismatch" (strict) at stage 2.
  const auto on = solve(turbine_uc_json(/*reduce=*/true, "", "spill"));
  check_same(on, off);
  for (const auto lmp : on.lmp) {
    CHECK(lmp == doctest::Approx(100.0));
  }
}

TEST_CASE("lp_reduction: zero-capacity turbine UC term is counted")  // NOLINT
{
  PlanningLP plp(
      parse_planning_json(turbine_uc_json(/*reduce=*/true, "", "spill")));
  REQUIRE(plp.resolve().has_value());
  const auto counts = plp.simulation().dropped_term_counts();
  const auto it = counts.find("t1_min_flow");
  REQUIRE(it != counts.end());
  const auto rit = it->second.find("zero capacity");
  REQUIRE(rit != it->second.end());
  CHECK(rit->second == 1);
  CHECK_FALSE(it->second.contains("scope mismatch"));
}

TEST_CASE(
    "lp_reduction: drain turbine passes water with its generator off")  // NOLINT
{
  // No spillway: the drain turbine is the only outlet of j_up.  With gh
  // off in stage 2 the un-reduced LP still routes the 30 m³/s through the
  // turbine (`gen <= rate * flow` with gen = 0); the reduced LP used to
  // drop the flow column there, leaving j_up with nowhere to send the
  // river (infeasible), and the UC term had no column.
  constexpr std::string_view drain = R"(, "drain": true)";
  const auto off = solve(turbine_uc_json(/*reduce=*/false, drain, ""));
  CHECK(off.obj == doctest::Approx(90.0 * 100.0));
  const auto on = solve(turbine_uc_json(/*reduce=*/true, drain, ""));
  check_same(on, off);
}

TEST_CASE(  // NOLINT
    "Dropped UC terms: a turbine of an inactive generator is 'inactive'")
{
  // Check order (merge of the turbine classifier and the generic
  // generator-coupled check): the turbine classifier runs first, so a
  // turbine whose generator is inactive at stage 2 reports `inactive`,
  // not the `zero capacity` the generic "generation registered at an
  // earlier stage" check would give.  The classification only labels the
  // implicit 0: the optimum is the pmax = 0 one.
  for (const bool reduce : {false, true}) {
    CAPTURE(reduce);
    auto json = turbine_uc_json(reduce, "", "spill");
    const std::string_view pmax = R"("pmax": [[100], [0], [100]])";
    const auto pos = json.find(pmax);
    REQUIRE(pos != std::string::npos);
    json.replace(pos, pmax.size(), R"("active": [1, 0, 1])");

    PlanningLP plp(parse_planning_json(json));
    REQUIRE(plp.resolve().has_value());
    CHECK(plp.systems().front().front().linear_interface().get_obj_value()
          == doctest::Approx(90.0 * 100.0));
    const auto counts = plp.simulation().dropped_term_counts();
    const auto it = counts.find("t1_min_flow");
    REQUIRE(it != counts.end());
    const auto in = it->second.find("inactive element");
    REQUIRE(in != it->second.end());
    CHECK(in->second == 1);
    CHECK_FALSE(it->second.contains("zero capacity"));
    CHECK_FALSE(it->second.contains("scope mismatch"));
  }
}
