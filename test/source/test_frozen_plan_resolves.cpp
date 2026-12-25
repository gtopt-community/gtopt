// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_frozen_plan_resolves.cpp
 * @brief     Post-solve refinements that re-solve a MIP must re-decide its
 *            integers: the post-MIP polish leaves the plan fixed, so a bare
 *            re-solve keeps the first commitment and reports it optimal
 *
 * N-1 case.  Triangle b1-b2-b3 of equal reactances, limits 100 MW, load
 * 140 MW at b3; g1 at b1 (10 $/MWh), g2 at b3 (50 $/MWh, pmin 100 MW,
 * no-load 100 $/h, start-up 500 $), one block of 1 h.
 *   - unsecured: g1 = 140 (f13 = 93.3 <= 100), g2 off: 1 400 $;
 *   - any single outage leaves g1 one radial path of 100 MW, so N-1 needs
 *     g1 <= 100 and the other 40 MW from b3;
 *   - g2 kept off (the frozen plan): 40 MW unserved,
 *     100 x 10 + 40 x 1000 = 41 000 $;
 *   - g2 started at its pmin: 40 x 10 + 100 x 50 + 100 + 500 = 6 000 $,
 *     the secure optimum.
 *
 * LinDistFlow case.  Feeder s -(1 ohm + j2 ohm, 10 kV)- b, load 1 MW +
 * j0.75 (block 1) and half of it (block 2); src at s 50 $/MWh with
 * pmax 1.005 MW, u at b 52 $/MWh, pmin 0.5 MW, no reactive power.  The
 * lossless first solve serves block 1 from src alone.  The SLP then adds
 * the losses, about (1 + 0.75^2) / 10^2 = 0.016 MW, above the 0.005 MW
 * src has left:
 *   - u kept off: the missing > 0.01 MW is shed at 1000 $/MWh, so
 *     block 1 costs more than 50.25 + 10 $ and the total > 85 $;
 *   - u on at pmin: src = 0.5 + loss 0.0085, 52 x 0.5 + 50 x 0.5085 =
 *     51.4 $, plus block 2, 50 x (0.5 + 0.004) = 25.2 $: 76.6 $.
 */

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace frozen_plan_test
{

struct FrozenPlanRun
{
  double obj {0.0};
  std::string error {};
  std::filesystem::path dir {};
};

FrozenPlanRun frozen_plan_solve(const std::string& text)
{
  auto planning = solver_test::with_mip_solver(parse_planning_json(text));
  FrozenPlanRun r;
  r.dir = gtopt::test::unique_test_dir("frozen_plan");
  planning.options.output_directory = r.dir.string();
  PlanningLP plp(std::move(planning));
  if (auto res = plp.resolve(); !res) {
    r.error = res.error().message;
    return r;
  }
  r.obj = plp.systems().front().front().linear_interface().get_obj_value();
  return r;
}

/// One cell of the single-row `contingency_summary_*.csv`.
std::string frozen_plan_summary(const std::filesystem::path& dir,
                                std::string_view column)
{
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (e.path().filename().string().starts_with("contingency_summary_s")) {
      const auto csv = read_csv_strings_file(e.path());
      REQUIRE(csv.has_value());
      REQUIRE(csv->rows.size() == 1);
      return std::string {csv->at(0, column)};
    }
  }
  return {};
}

std::string n1_uc_json(std::string_view mode, std::string_view demand)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "contingency_mode": "{}", "contingency_auto": "lines",
      "contingency_rating": "normal"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1,
                      "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "n1_uc",
    "bus_array": [
      {{"uid": 1, "name": "b1"}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "pmax": 300,
        "capacity": 300}},
      {{"uid": 2, "name": "g2", "bus": "b3", "gcost": 50, "pmax": 300,
        "capacity": 300}}
    ],
    "commitment_array": [
      {{"uid": 1, "name": "u2", "generator": "g2", "pmin": 100,
        "startup_cost": 500, "noload_cost": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d3", "bus": "b3", "lmax": [[140]]{}}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2", "voltage": 100,
        "reactance": 10, "tmax_ab": 100, "tmax_ba": 100}},
      {{"uid": 2, "name": "l2", "bus_a": "b2", "bus_b": "b3", "voltage": 100,
        "reactance": 10, "tmax_ab": 100, "tmax_ba": 100}},
      {{"uid": 3, "name": "l3", "bus_a": "b1", "bus_b": "b3", "voltage": 100,
        "reactance": 10, "tmax_ab": 100, "tmax_ba": 100}}
    ]
  }}
}})",
      mode,
      demand);
}

std::string ldf_uc_json(std::string_view opts)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ldf_ac_check": "slp"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2,
                      "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "ldf_uc",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": "s", "gcost": 50, "pmax": 1.005,
        "capacity": 1.005, "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "u", "bus": "b", "gcost": 52, "pmax": 1,
        "capacity": 1, "qmin": 0, "qmax": 0}}
    ],
    "commitment_array": [
      {{"uid": 1, "name": "uc", "generator": "u", "pmin": 0.5,
        "initial_status": 0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": "b", "lmax": [[1, 0.5]],
        "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": "s", "bus_b": "b", "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}}
    ]
  }}
}})",
      opts);
}

}  // namespace frozen_plan_test
}  // namespace

TEST_CASE("Preventive N-1 on a MIP re-decides the commitment")  // NOLINT
{
  using frozen_plan_test::frozen_plan_solve;
  using frozen_plan_test::frozen_plan_summary;
  using frozen_plan_test::n1_uc_json;

  SUBCASE("unsecured: g2 stays off")
  {
    const auto r = frozen_plan_solve(n1_uc_json("off", ""));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1400.0));
  }
  SUBCASE("load shedding would hide the frozen commitment")
  {
    const auto r = frozen_plan_solve(n1_uc_json("preventive", ""));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(6000.0));
    CHECK(frozen_plan_summary(r.dir, "converged") == "1");
    CHECK(frozen_plan_summary(r.dir, "residual_violations") == "0");
    // round 1 adds rows on the fixed commitment, round 2 is the MIP
    CHECK(frozen_plan_summary(r.dir, "rounds") == "2");
  }
  SUBCASE("rows infeasible at the frozen commitment are not an error")
  {
    // forced load: with g2 off the 40 MW cannot be shed
    const auto r =
        frozen_plan_solve(n1_uc_json("preventive", R"(, "forced": true)"));
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(6000.0));
    CHECK(frozen_plan_summary(r.dir, "converged") == "1");
  }
}

TEST_CASE("LinDistFlow SLP: ldf_slp_fix_integers = false is a MIP")  // NOLINT
{
  using frozen_plan_test::frozen_plan_solve;
  using frozen_plan_test::ldf_uc_json;

  const auto fixed = frozen_plan_solve(ldf_uc_json(""));
  REQUIRE(fixed.error.empty());
  CHECK(fixed.obj > 85.0);

  const auto redecided =
      frozen_plan_solve(ldf_uc_json(R"(, "ldf_slp_fix_integers": false)"));
  REQUIRE(redecided.error.empty());
  CHECK(redecided.obj == doctest::Approx(76.6237).epsilon(1e-4));
}
