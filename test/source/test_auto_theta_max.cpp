// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// `PlanningLP::auto_scale_theta` must compute the adaptive `theta_max`
// (Σ_l tmax_l · x_τ_l, clamped to [2π, 1e5]) even when `scale_theta` is
// pinned by the user (e.g. a manual `scale_theta = 1` or `1000`).
// Otherwise the bus-angle columns silently keep the ±2π default and cap
// line flows below `tmax` whenever `tmax · x_τ > 2π`.
//
// Fixture: 2 buses, one line with x = 0.1 p.u. and tmax = 100 MW
// (tmax · x = 10 rad > 2π), 10 $/MWh generator at b1, 100 MW demand at
// b2.  With θ bounded by ±2π the line carries at most 2π / 0.1 ≈ 62.8 MW.

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view two_bus_json = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "kirchhoff_mode": "node_angle",
        "line_losses_mode": "none",
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]
    },
    "system": {
      "name": "theta2",
      "bus_array": [
        {"uid": 1, "name": "b1"},
        {"uid": 2, "name": "b2"}
      ],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 300,
         "gcost": 10, "capacity": 300}
      ],
      "demand_array": [
        {"uid": 1, "name": "d2", "bus": "b2", "lmax": [[100.0]]}
      ],
      "line_array": [
        {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
         "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100}
      ]
    }
  }
)json";

struct ThetaResult
{
  double obj {0.0};
  double theta_max {0.0};
  double scale_theta {0.0};
};

[[nodiscard]] auto solve_two_bus(std::optional<double> scale_theta,
                                 std::optional<double> theta_max,
                                 bool auto_scale = true) -> ThetaResult
{
  auto planning = gtopt::test_json::planning_from_json_strict(two_bus_json);
  planning.options.model_options.scale_theta = scale_theta;
  planning.options.model_options.theta_max = theta_max;
  if (!auto_scale) {
    planning.options.model_options.auto_scale = false;
  }

  PlanningLP planning_lp(std::move(planning));
  const double resolved_theta_max = planning_lp.options().theta_max();
  const double resolved_scale_theta = planning_lp.options().scale_theta();
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto&& systems = planning_lp.systems();
  REQUIRE(!systems.empty());
  REQUIRE(!systems.front().empty());
  return {
      .obj = systems.front().front().linear_interface().get_obj_value(),
      .theta_max = resolved_theta_max,
      .scale_theta = resolved_scale_theta,
  };
}

}  // namespace

TEST_CASE("auto theta_max is computed even with scale_theta pinned")  // NOLINT
{
  // Full delivery: 100 MW × 10 $/MWh.
  constexpr double full_obj = 100.0 * 10.0;

  SUBCASE("scale_theta unset: auto scale and auto theta_max")
  {
    const auto r = solve_two_bus(std::nullopt, std::nullopt);
    CHECK(r.scale_theta == doctest::Approx(1.0 / (3.0 * 0.1)));
    CHECK(r.theta_max == doctest::Approx(10.0));
    CHECK(r.obj == doctest::Approx(full_obj).epsilon(1e-6));
  }

  SUBCASE("scale_theta = 1 (plp2gtopt): theta_max still Σ tmax·x")
  {
    const auto r = solve_two_bus(1.0, std::nullopt);
    CHECK(r.theta_max == doctest::Approx(10.0));
    // The line reaches tmax: no curtailment.
    CHECK(r.obj == doctest::Approx(full_obj).epsilon(1e-6));
  }

  SUBCASE("scale_theta = 1000 (manual mrad): kept, theta_max still auto")
  {
    // The manual scale wins over auto (1/(3·median(X/V²)) ≈ 3.33 here) and the
    // adaptive theta_max is still computed.
    const auto r = solve_two_bus(1000.0, std::nullopt);
    CHECK(r.scale_theta == doctest::Approx(1000.0));
    CHECK(r.theta_max == doctest::Approx(10.0));
    CHECK(r.obj == doctest::Approx(full_obj).epsilon(1e-6));
  }

  SUBCASE("explicit theta_max is honoured")
  {
    // θ ∈ [−3, 3] ⇒ flow ≤ 3 / 0.1 = 30 MW; 70 MW curtailed.
    const auto r = solve_two_bus(1.0, 3.0);
    CHECK(r.theta_max == doctest::Approx(3.0));
    CHECK(r.obj
          == doctest::Approx((30.0 * 10.0) + (70.0 * 1000.0)).epsilon(1e-6));
  }
}

TEST_CASE("auto theta_max is derived under auto_scale = false")  // NOLINT
{
  // `--no-scale` keeps the coefficients in physical units (no
  // scale_theta) but the angle bound is still Σ tmax·x, so node_angle
  // does not cap the line at 2π / 0.1 = 62.8 MW.
  const auto r =
      solve_two_bus(std::nullopt, std::nullopt, /*auto_scale=*/false);
  CHECK(r.scale_theta == doctest::Approx(1.0));
  CHECK(r.theta_max == doctest::Approx(10.0));
  CHECK(r.obj == doctest::Approx(100.0 * 10.0).epsilon(1e-6));

  SUBCASE("an explicit theta_max still wins")
  {
    const auto e = solve_two_bus(std::nullopt, 3.0, /*auto_scale=*/false);
    CHECK(e.theta_max == doctest::Approx(3.0));
  }
}

namespace
{

/// Triangle b1–b2–b3, x = 0.1 p.u. per line, 300 MW cheap at b1, 200 MW
/// load at b2 and b3 each (400 MW total), 50 $/MWh at b3.  Every line
/// carries more than 2π / 0.1 ≈ 62.8 MW at the optimum, so a ±2π angle
/// bound caps them.  @p rating: the tmax members of each line ("" =
/// unrated).
[[nodiscard]] double solve_triangle(std::string_view rating)
{
  const auto json = std::format(
      R"json({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "kirchhoff_mode": "node_angle", "line_losses_mode": "none",
      "scale_objective": 1, "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "theta3",
    "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}},
                  {{"uid": 3, "name": "b3"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "pmax": 300, "gcost": 10}},
      {{"uid": 2, "name": "g3", "bus": "b3", "pmax": 300, "gcost": 50}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d2", "bus": "b2", "lmax": [[200.0]]}},
      {{"uid": 2, "name": "d3", "bus": "b3", "lmax": [[200.0]]}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
        "reactance": 0.1{0}}},
      {{"uid": 2, "name": "l13", "bus_a": "b1", "bus_b": "b3",
        "reactance": 0.1{0}}},
      {{"uid": 3, "name": "l23", "bus_a": "b2", "bus_b": "b3",
        "reactance": 0.1{0}}}
    ]
  }}
}})json",
      rating);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  PlanningLP planning_lp(std::move(planning));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto&& systems = planning_lp.systems();
  REQUIRE(!systems.empty());
  REQUIRE(!systems.front().empty());
  return systems.front().front().linear_interface().get_obj_value();
}

}  // namespace

TEST_CASE("auto theta_max: unrated lines are never capped by θ")  // NOLINT
{
  // All 300 MW of g1 flow out of b1 (≈ 150 MW per line > 62.8 MW).
  const double rated = solve_triangle(R"(, "tmax_ab": 1000, "tmax_ba": 1000)");
  const double unrated = solve_triangle("");
  CHECK(rated == doctest::Approx((300.0 * 10.0) + (100.0 * 50.0)));
  CHECK(unrated == doctest::Approx(rated).epsilon(1e-9));
}

// A line rating given as a FILE schedule used to count as
// unrated in the auto theta_max (the per-line ceiling, 6005 rad on the CEN
// PO2026 10-year case).  It is now read from the input table: max |value|
// over the line's rows.
namespace
{

void theta_file_write_text(const std::filesystem::path& file,
                           std::string_view text)
{
  std::filesystem::create_directories(file.parent_path());
  std::ofstream out(file);
  out << text;
}

[[nodiscard]] auto theta_file_planning(const std::filesystem::path& input_dir,
                                       std::string_view tmax_ref)
{
  auto planning = gtopt::test_json::planning_from_json_strict(two_bus_json);
  planning.options.input_directory = input_dir.string();
  planning.options.input_format = DataFormat::csv;
  auto& line = planning.system.line_array.front();
  line.tmax_ab = FileSched {std::string {tmax_ref}};
  line.tmax_ba = FileSched {std::string {tmax_ref}};
  return planning;
}

}  // namespace

TEST_CASE(
    "auto theta_max reads line ratings given as file schedules")  // NOLINT
{
  constexpr double full_obj = 100.0 * 10.0;

  SUBCASE("file rating: theta_max = max|tmax| · x, full delivery")
  {
    const auto dir = gtopt::test::unique_test_dir("theta_file_rating");
    // The line's row (100 MW) sets the bound; a row of another uid must not
    // count for this line.  One row per (stage, block, uid): the LP reader
    // rejects duplicate keys.
    theta_file_write_text(dir / "Line" / "tmax_ab.csv",
                          "stage,block,uid,value\n"
                          "1,1,1,100\n"
                          "1,1,9,5000\n");
    auto planning = theta_file_planning(dir, "tmax_ab");
    PlanningLP planning_lp(std::move(planning));
    CHECK(planning_lp.options().theta_max() == doctest::Approx(10.0));
    auto result = planning_lp.resolve();
    REQUIRE(result.has_value());
    auto&& systems = planning_lp.systems();
    REQUIRE(!systems.empty());
    REQUIRE(!systems.front().empty());
    CHECK(systems.front().front().linear_interface().get_obj_value()
          == doctest::Approx(full_obj).epsilon(1e-6));
  }

  SUBCASE("unreadable rating table: counts as unrated, no throw")
  {
    const auto dir = gtopt::test::unique_test_dir("theta_file_missing");
    auto planning = theta_file_planning(dir, "no_such_table");
    // The auto step alone: the missing table only warns and the line
    // counts as unrated (the physical flow range × x, above the 10 rad a
    // 100 MW rating would give).  The full PlanningLP build would still
    // fail later, when the line reads its tmax schedule: that is an input
    // error, not the theta step's business.
    CHECK_NOTHROW(PlanningLP::auto_scale_theta(planning));
    CHECK(planning.options.model_options.theta_max.value_or(0.0) > 10.0 + 1e-6);
  }
}
