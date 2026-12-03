// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_plant_per_block_commit.cpp
 * @brief     Plant n_units / uniq_mutex rows under per-block commitment
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Issue #774: the count / mutex rows were written once per stage on the
 * FIRST block's status column.  A Commitment has one status per block by
 * default (no `commitment_period`), so later blocks were not coupled and
 * two configurations of one plant could both be on there.
 *
 *   one stage, three 1 h blocks, demand [50, 100, 100]
 *   G1: pmax 60, gcost 10   G2: pmax 80, gcost 20
 *   demand_fail_cost 10000
 *
 *   block 1 (50 MW)    : G1 alone covers it                   →    500
 *   blocks 2–3 (100 MW): both on would cost 1400 each; with
 *                        at most one on, G2 + 20 MW fail       → 201600
 *   per-block rows     : 500 + 2·201600                        = 403700
 *   first-block row    : 500 + 2·1400                          =   3300
 *
 * A stage-wide `commitment_period` (3 h) leaves one status per variant
 * and one row per stage: G2 alone for the stage costs
 * 1000 + 2·201600 = 404200 (G1 alone: 500 + 2·400600).
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/plant_lp.hpp>

using namespace gtopt;

namespace
{
namespace plant_per_block_commit_test
{

[[nodiscard]] std::string make_case(std::string_view uc_extra,
                                    std::string_view plant_json)
{
  return std::format(R"json(
  {{
    "options": {{
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {{
        "use_single_bus": true,
        "scale_objective": 1,
        "demand_fail_cost": 10000
      }}
    }},
    "simulation": {{
      "block_array": [
        {{ "uid": 1, "duration": 1 }},
        {{ "uid": 2, "duration": 1 }},
        {{ "uid": 3, "duration": 1 }}
      ],
      "stage_array": [ {{ "uid": 1, "first_block": 0, "count_block": 3,
                          "chronological": true }} ],
      "scenario_array": [ {{ "uid": 1, "probability_factor": 1 }} ]
    }},
    "system": {{
      "name": "plant_per_block_commit",
      "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
      "generator_array": [
        {{ "uid": 1, "name": "G1", "bus": "b1", "pmin": 0, "pmax": 60,
           "gcost": 10, "capacity": 60 }},
        {{ "uid": 2, "name": "G2", "bus": "b1", "pmin": 0, "pmax": 80,
           "gcost": 20, "capacity": 80 }}
      ],
      "commitment_array": [
        {{ "uid": 1, "name": "G1_uc", "generator": 1 {0} }},
        {{ "uid": 2, "name": "G2_uc", "generator": 2 {0} }}
      ],
      "demand_array": [
        {{ "uid": 1, "name": "d1", "bus": "b1",
           "lmax": [[50.0, 100.0, 100.0]] }}
      ],
      "plant_array": [ {1} ]
    }}
  }}
)json",
                     uc_extra,
                     plant_json);
}

struct Solved
{
  double obj {};
  std::size_t commit_rows {};  ///< rows over all (scenario, stage) keys
  std::size_t uniq_rows {};
  std::vector<double> u1;  ///< G1 status per block
  std::vector<double> u2;  ///< G2 status per block
};

[[nodiscard]] std::size_t count_rows(const auto& holder)
{
  std::size_t n = 0;
  for (const auto& [key, rows] : holder) {
    // Per-block holder (one row per commitment period); a plain row
    // index counts once (the pre-#774 per-stage layout).
    if constexpr (requires { rows.size(); }) {
      n += rows.size();
    } else {
      ++n;
    }
  }
  return n;
}

[[nodiscard]] Solved solve_case(std::string_view uc_extra,
                                std::string_view plant_json)
{
  auto planning = daw::json::from_json<Planning>(
      make_case(uc_extra, plant_json), StrictParsePolicy);
  PlanningLP planning_lp(std::move(planning));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());

  const auto& sys = planning_lp.systems().front().front();
  const auto& li = sys.linear_interface();
  Solved out {
      .obj = li.get_obj_value_raw(),
      .u1 = {},
      .u2 = {},
  };
  const auto& plants = sys.elements<PlantLP>();
  REQUIRE(plants.size() == 1);
  out.commit_rows = count_rows(plants.front().commit_rows());
  out.uniq_rows = count_rows(plants.front().uniq_rows());

  const auto& cmts = sys.elements<CommitmentLP>();
  REQUIRE(cmts.size() == 2);
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto sol = li.get_col_sol();
  for (const auto& block : stage.blocks()) {
    const auto c1 = cmts[0].lookup_status_col(scen, stage, block.uid());
    const auto c2 = cmts[1].lookup_status_col(scen, stage, block.uid());
    REQUIRE(c1.has_value());
    REQUIRE(c2.has_value());
    out.u1.push_back(c1 ? sol[value_of(*c1)] : -1.0);
    out.u2.push_back(c2 ? sol[value_of(*c2)] : -1.0);
  }
  return out;
}

constexpr double tol = 1e-6;

void check_at_most_one_on(const Solved& s)
{
  REQUIRE(s.u1.size() == 3);
  REQUIRE(s.u2.size() == 3);
  for (std::size_t b = 0; b < s.u1.size(); ++b) {
    CAPTURE(b);
    CHECK(s.u1[b] + s.u2[b] <= 1.0 + tol);
  }
}

constexpr std::string_view uniq_plant = R"json(
  { "uid": 1, "name": "P", "generator_names": ["G1", "G2"],
    "uniq_mutex": true }
)json";

constexpr std::string_view count_plant = R"json(
  { "uid": 1, "name": "P", "generator_names": ["G1", "G2"],
    "n_units": 1 }
)json";

TEST_CASE("Plant uniq_mutex binds in every block - relaxed UC")  // NOLINT
{
  const auto s = solve_case(R"(, "relax": true)", uniq_plant);
  CHECK(s.uniq_rows == 3);
  CHECK(s.commit_rows == 0);
  check_at_most_one_on(s);
  CHECK(s.obj == doctest::Approx(403700.0).epsilon(1e-6));
}

TEST_CASE("Plant uniq_mutex binds in every block - integer UC")  // NOLINT
{
  const auto s = solve_case("", uniq_plant);
  CHECK(s.uniq_rows == 3);
  check_at_most_one_on(s);
  // Block 1 runs G1 only, the later blocks switch to G2 only.
  CHECK(std::lround(s.u1[0]) == 1);
  CHECK(std::lround(s.u2[0]) == 0);
  CHECK(std::lround(s.u1[1]) == 0);
  CHECK(std::lround(s.u2[1]) == 1);
  CHECK(std::lround(s.u1[2]) == 0);
  CHECK(std::lround(s.u2[2]) == 1);
  CHECK(s.obj == doctest::Approx(403700.0).epsilon(1e-6));
}

TEST_CASE("Plant n_units count holds in every block")  // NOLINT
{
  SUBCASE("relaxed UC")
  {
    const auto s = solve_case(R"(, "relax": true)", count_plant);
    CHECK(s.commit_rows == 3);
    CHECK(s.uniq_rows == 0);
    check_at_most_one_on(s);
    CHECK(s.obj == doctest::Approx(403700.0).epsilon(1e-6));
  }
  SUBCASE("integer UC")
  {
    const auto s = solve_case("", count_plant);
    CHECK(s.commit_rows == 3);
    check_at_most_one_on(s);
    CHECK(s.obj == doctest::Approx(403700.0).epsilon(1e-6));
  }
  SUBCASE("weighted count, n_units 2 with commit_coeffs 1 and 2")
  {
    // u1 + 2·u2 ≤ 2 per block: G1 + G2 together is 3 > 2, so the
    // optimum matches the mutex case.
    const auto s = solve_case(R"(, "relax": false)", R"json(
      { "uid": 1, "name": "P", "generator_names": ["G1", "G2"],
        "n_units": 2, "commit_coeffs": [1.0, 2.0] }
    )json");
    CHECK(s.commit_rows == 3);
    for (std::size_t b = 0; b < s.u1.size(); ++b) {
      CAPTURE(b);
      CHECK(s.u1[b] + (2.0 * s.u2[b]) <= 2.0 + tol);
    }
    CHECK(s.obj == doctest::Approx(403700.0).epsilon(1e-6));
  }
}

TEST_CASE("Plant rows stay one per stage for a stage-wide period")  // NOLINT
{
  // commitment_period = 3 h covers the whole stage: one status per
  // variant, so the per-block rows collapse to one row per stage.
  SUBCASE("uniq_mutex")
  {
    const auto s =
        solve_case(R"(, "relax": true, "commitment_period": 3)", uniq_plant);
    CHECK(s.uniq_rows == 1);
    check_at_most_one_on(s);
    CHECK(s.obj == doctest::Approx(404200.0).epsilon(1e-6));
  }
  SUBCASE("n_units")
  {
    const auto s =
        solve_case(R"(, "relax": true, "commitment_period": 3)", count_plant);
    CHECK(s.commit_rows == 1);
    check_at_most_one_on(s);
    CHECK(s.obj == doctest::Approx(404200.0).epsilon(1e-6));
  }
}

TEST_CASE("Plant without a status coupling keeps both on")  // NOLINT
{
  // Control: no plant rows → both variants on in blocks 2 and 3.
  const auto s = solve_case(R"(, "relax": true)", R"json(
    { "uid": 1, "name": "P", "generator_names": ["G1", "G2"] }
  )json");
  CHECK(s.uniq_rows == 0);
  CHECK(s.commit_rows == 0);
  CHECK(s.obj == doctest::Approx(3300.0).epsilon(1e-6));
}

}  // namespace plant_per_block_commit_test
}  // namespace
