// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_monolithic_phase_sequence_warning.cpp
 * @brief     Monolithic with linked phases warns that it is sequential
 * @date      2026-12-23
 *
 * The monolithic method solves one LP per phase, in order.  When storage
 * or an expansion links the phases the result is not the optimum of the
 * horizon, and nothing said so.
 */

#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view kMpsWarning = "phases are solved in sequence";

constexpr std::string_view kMpsTwoPhases =
    R"("phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                       {"uid": 2, "first_stage": 1, "count_stage": 1}],)";

/// g1 1 $/MWh with @p expansion fields, 50 $/MWh backstop, one 1 h block
/// per stage, load 0 then 50 MW.
[[nodiscard]] Planning mps_planning(std::string_view phases,
                                    std::string_view expansion)
{
  Planning planning;
  planning.merge(parse_planning_json(std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
              "model_options": {{"use_single_bus": true,
                                "demand_fail_cost": 1000,
                                "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}},
                    {{"uid": 2, "first_block": 1, "count_block": 1}}],
    {}
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "mps",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                      "lmax": [[0], [50]]}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1,
       "capacity": 0{}}},
      {{"uid": 2, "name": "bk", "bus": "b1", "gcost": 50,
       "capacity": 1000}}]}}
}})",
      phases,
      expansion)));
  return planning;
}

struct MpsOutcome
{
  bool warned {false};
  double objective {0.0};  ///< Σ over the phases [$]
};

[[nodiscard]] MpsOutcome mps_solve(Planning planning)
{
  const gtopt::test::LogCapture logs;
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  MpsOutcome out {.warned = logs.contains(kMpsWarning)};
  for (const auto& sys : plp.systems().front()) {
    out.objective += sys.linear_interface().get_obj_value();
  }
  return out;
}

}  // namespace

TEST_CASE("Monolithic - linked phases are reported as sequential")  // NOLINT
{
  // Builds only in stage 1, at 1 $/MW·h in each of the two hours.  One LP
  // builds 50 MW there: 2 × 50 + 50 × 1 = 150 $.  In sequence phase 1 sees
  // no load and builds nothing: 50 MW × 50 $/MWh = 2500 $.
  constexpr std::string_view expansion =
      R"(, "expcap": 10, "expmod": [5, 0], "capmax": 100,
         "annual_capcost": 8760)";

  const auto one_phase = mps_solve(mps_planning("", expansion));
  CHECK_FALSE(one_phase.warned);
  CHECK(one_phase.objective == doctest::Approx(150.0));

  const auto two_phases = mps_solve(mps_planning(kMpsTwoPhases, expansion));
  CHECK(two_phases.warned);
  CHECK(two_phases.objective == doctest::Approx(2500.0));
}

TEST_CASE("Monolithic - independent phases do not warn")  // NOLINT
{
  // Nothing carries over: solving in sequence is exact.
  const auto out = mps_solve(mps_planning(kMpsTwoPhases, ""));
  CHECK_FALSE(out.warned);
  CHECK(out.objective == doctest::Approx(2500.0));
}
