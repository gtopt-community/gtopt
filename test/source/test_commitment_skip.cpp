// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_skip.cpp
 * @brief     model_options.skip_commitment: no commitment rows at all
 * @date      2026-12-15
 *
 * `skip_commitment` (gtopt-daily LP cascade levels) makes every
 * Commitment contribute nothing — no u/v/w variables, no C1/C3 logic,
 * no ramp / min up-down / startup rows, and not even `Commitment.pmin`
 * as a restored floor (that would drag the u-gating back in).  Only
 * `Generator.pmin` applies, exactly as if the element had no
 * commitment.  The week MIP level keeps the commitment normally.
 */

#include <string>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{
/// One bus, one chronological 1-block stage, one scenario.
[[nodiscard]] std::string skip_case(bool skip_commitment, bool with_commitment)
{
  const std::string commitment = with_commitment
      ? R"("commitment_array": [{"uid": 1, "name": "uc_g1",
          "generator": "g1", "pmin": 50}],)"
      : "";
  return std::string {R"({
  "options": {"annual_discount_rate": 0.0,
    "model_options": {"use_single_bus": true, "demand_fail_cost": 1.0e5,
                      "scale_objective": 1, "skip_commitment": )"}
  + (skip_commitment ? "true" : "false") + R"(
                      }},
  "simulation": {"block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1,
                     "chronological": true}],
    "scenario_array": [{"uid": 1}]},
  "system": {"name": "skip_commitment", "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 60}],
    )" + commitment
      + R"(
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 30, "pmin": 25,
       "pmax": 100, "capacity": 100},
      {"uid": 2, "name": "g2", "bus": 1, "gcost": 10, "pmax": 100,
       "capacity": 100}]
  }
})";
}

struct Solved
{
  double obj;
  std::size_t rows;
  std::size_t cols;
};

[[nodiscard]] Solved solve(const std::string& json)
{
  PlanningLP plp(parse_planning_json(json));
  REQUIRE(plp.resolve().has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  return {.obj = li.get_obj_value(),
          .rows = li.flatten_row_count(),
          .cols = li.flatten_col_count()};
}
}  // namespace

TEST_CASE("skip_commitment removes the commitment entirely")
{
  const auto no_commit = solve(skip_case(false, false));
  const auto skipped = solve(skip_case(true, true));

  // Identical LP: no u/v/w columns, no logic rows.
  CHECK(skipped.rows == no_commit.rows);
  CHECK(skipped.cols == no_commit.cols);
  // Merit order: g2 (10 $/MWh) covers the 60 MW load; g1 stays at its
  // Generator.pmin floor of 25 (unconditional, as without commitment).
  CHECK(skipped.obj == doctest::Approx(no_commit.obj));
  CHECK(skipped.obj == doctest::Approx(25.0 * 30.0 + 35.0 * 10.0));
}

TEST_CASE("without skip the commitment rows and binaries are present")
{
  const auto no_commit = solve(skip_case(false, false));
  const auto with_commit = solve(skip_case(false, true));

  // u/v/w binaries and the C1/C3 (and here pmin) rows add structure.
  CHECK(with_commit.rows > no_commit.rows);
  CHECK(with_commit.cols > no_commit.cols);
  // Generator.pmin = 25 stays an always-on floor beside the commitment
  // (gen ≥ Generator.pmin, gen ≤ Pmax·u): it forces u = 1, so the
  // conditional Commitment.pmin = 50 applies — g1 at 50, g2 at 10.
  // Dearer than the 25 MW floor of the case without commitment.
  CHECK(with_commit.obj == doctest::Approx((50.0 * 30.0) + (10.0 * 10.0)));
  CHECK(with_commit.obj > no_commit.obj);
}

TEST_CASE("skip_commitment does not restore Commitment.pmin as a floor")
{
  // Commitment.pmin = 50 must NOT leak into the skipped LP: the
  // dispatch floor is Generator.pmin = 25 (the 25·30 + 35·10
  // objective proves no 50 MW must-run).
  const auto skipped = solve(skip_case(true, true));
  CHECK(skipped.obj == doctest::Approx(25.0 * 30.0 + 35.0 * 10.0));
}
