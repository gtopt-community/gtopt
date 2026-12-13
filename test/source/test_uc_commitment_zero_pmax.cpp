// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_uc_commitment_zero_pmax.cpp
 * @brief     User constraint on commitment(X).status when the gated
 *            generator has pmax = 0 over a whole stage
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression (CEN daily case, one stage per day): under `lp_reduction` a
 * generator with pmax = 0 on every block of a stage registers no
 * generation column there, so CommitmentLP builds no u / v / w at that
 * stage.  The dropped-term classifier tested pmax / lmax / fmax of the
 * REFERENCED element -- the Commitment, which has none -- found `status`
 * registered at stage 1 of the same LP and reported a scope mismatch
 * (an error under constraint_mode=strict).  The term is the generator's
 * own implicit 0: zero capacity.
 */

#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{

/// One bus, one phase of two 2-block stages.  `g1` (10 $/MWh, committed
/// by `g1_uc`) is off (pmax = 0) for the whole of stage 2; `g2`
/// (100 $/MWh) covers the 50 MW demand there.
[[nodiscard]] std::string uc_status_json(bool reduce, std::string_view g1_extra)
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
                     {{ "uid": 3, "duration": 1 }}, {{ "uid": 4, "duration": 1 }} ],
    "stage_array": [
      {{ "uid": 1, "first_block": 0, "count_block": 2 }},
      {{ "uid": 2, "first_block": 2, "count_block": 2 }}
    ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "uc_commitment_zero_pmax",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 {} }},
      {{ "uid": 2, "name": "g2", "bus": 1, "gcost": 100, "capacity": 200 }}
    ],
    "commitment_array": [ {{ "uid": 1, "name": "g1_uc", "generator": "g1",
                             "pmin": 20, "relax": true,
                             "initial_status": 1 }} ],
    "user_constraint_array": [
      {{ "uid": 1, "name": "g1_status_cap",
         "expression": "commitment('g1_uc').status <= 1" }}
    ]
  }}
}})js",
                     reduce ? "true" : "false",
                     g1_extra);
}

constexpr std::string_view off_stage2 = R"(, "pmax": [[100, 100], [0, 0]])";

}  // namespace

TEST_CASE(  // NOLINT
    "UC on commitment.status: generator pmax = 0 over a stage is zero "
    "capacity")
{
  for (const bool reduce : {false, true}) {
    CAPTURE(reduce);
    // Used to throw "has no LP column at stage 2 although registered at
    // an earlier stage" (strict) under lp_reduction.
    PlanningLP plp(parse_planning_json(uc_status_json(reduce, off_stage2)));
    REQUIRE(plp.resolve().has_value());
    // Stage 1: g1 50 MW × 2 h × 10; stage 2: g2 50 MW × 2 h × 100.
    CHECK(plp.systems().front().front().linear_interface().get_obj_value()
          == doctest::Approx((2.0 * 50.0 * 10.0) + (2.0 * 50.0 * 100.0)));

    const auto counts = plp.simulation().dropped_term_counts();
    const auto it = counts.find("g1_status_cap");
    if (!reduce) {
      // Un-reduced: g1 keeps a [0, 0] column at stage 2, so the
      // commitment builds its u there and nothing is dropped.
      CHECK((it == counts.end() || !it->second.contains("scope mismatch")));
      continue;
    }
    REQUIRE(it != counts.end());
    const auto zc = it->second.find("zero capacity");
    REQUIRE(zc != it->second.end());
    CHECK(zc->second == 2);  // both blocks of stage 2
    CHECK_FALSE(it->second.contains("scope mismatch"));
  }
}

TEST_CASE(  // NOLINT
    "UC on commitment.status: inactive generator stage is 'inactive'")
{
  PlanningLP plp(parse_planning_json(
      uc_status_json(/*reduce=*/true, R"(, "active": [1, 0])")));
  REQUIRE(plp.resolve().has_value());
  const auto counts = plp.simulation().dropped_term_counts();
  const auto it = counts.find("g1_status_cap");
  REQUIRE(it != counts.end());
  CHECK(it->second.contains("inactive element"));
  CHECK_FALSE(it->second.contains("scope mismatch"));
}
