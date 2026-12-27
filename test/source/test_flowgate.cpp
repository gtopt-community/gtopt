// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_flowgate.cpp
 * @brief     Flowgate: joint limits on the flows of several lines
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Three tiers:
 *  1. unit: JSON contract, the row and its bounds, no row without the
 *     array, input errors;
 *  2. a small case solved by hand: b1 (g1, 10 $/MWh), b2 (g2, 50 $/MWh,
 *     load 100 MW), two lines of 200 MW.  Without the flowgate g1 serves
 *     all; with `max_flow` = 60 MW the prices separate, 10 and 50 $/MWh,
 *     and the dual of the row is -40 $/MWh;
 *  3. IEEE 14 buses, 24 hours, Kirchhoff: the flowgate equals the same
 *     limit written as a user constraint.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/flowgate.hpp>
#include <gtopt/flowgate_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_flowgate.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "test_paths.hpp"

using namespace gtopt;

namespace
{
namespace flowgate_test
{

struct Case2
{
  std::string system {};  ///< extra system arrays, with a leading comma
  std::string model {};  ///< extra model options, with a leading comma
  std::string l2 {};  ///< extra fields of line l2, with a leading comma
};

/// Two 1-hour blocks, one stage, scale_objective 1.  l2 is written from b2
/// to b1, so its coefficient in a b1 -> b2 flowgate is -1.
[[nodiscard]] Planning planning2(const Case2& c)
{
  return parse_planning_json(std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{ "scale_objective": 1, "demand_fail_cost": 1000,
                        "use_kirchhoff": false{} }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }},
                     {{ "uid": 2, "duration": 1 }} ],
    "stage_array": [ {{ "uid": 1, "first_block": 0, "count_block": 2 }} ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "flowgate2",
    "bus_array": [ {{ "uid": 1, "name": "b1" }}, {{ "uid": 2, "name": "b2" }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 300 }},
      {{ "uid": 2, "name": "g2", "bus": "b2", "gcost": 50, "capacity": 300 }} ],
    "demand_array": [
      {{ "uid": 1, "name": "d2", "bus": "b2", "lmax": 100 }} ],
    "line_array": [
      {{ "uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2",
         "tmax_ab": 200, "tmax_ba": 200, "reactance": 0.1 }},
      {{ "uid": 2, "name": "l2", "bus_a": "b2", "bus_b": "b1",
         "tmax_ab": 200, "tmax_ba": 200, "reactance": 0.1{} }} ]{}
  }}
}})",
      c.model,
      c.l2,
      c.system));
}

struct Solved
{
  std::unique_ptr<PlanningLP> plp;
  double objective {0.0};

  [[nodiscard]] auto& system() const
  {
    auto& sys = plp->systems().front().front();
    sys.rebuild_collections_if_needed();
    return sys;
  }
  [[nodiscard]] Index num_rows() const
  {
    return system().linear_interface().get_numrows();
  }
  /// The balance dual [$/MWh] of every bus in block @p buid.
  [[nodiscard]] std::vector<double> prices(int buid) const
  {
    auto& sys = system();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto dual = sys.linear_interface().get_row_dual();
    std::vector<double> out;
    for (const auto& bus : sys.template elements<BusLP>()) {
      out.push_back(
          dual[bus.balance_rows_at(scenario, stage).at(make_uid<Block>(buid))]);
    }
    return out;
  }
  /// The dual [$/MWh] of the first flowgate in block @p buid.
  [[nodiscard]] double flowgate_dual(int buid) const
  {
    auto& sys = system();
    const auto dual = sys.linear_interface().get_row_dual();
    const auto& rows = sys.template elements<FlowgateLP>().front().flow_rows();
    REQUIRE(rows.size() == 1);
    return dual[rows.begin()->second.at(make_uid<Block>(buid))];
  }
};

[[nodiscard]] Solved solve(Planning planning)
{
  Solved out;
  out.plp = std::make_unique<PlanningLP>(std::move(planning));
  const auto result = out.plp->resolve();
  REQUIRE(result.has_value());
  out.objective =
      out.plp->systems().front().front().linear_interface().get_obj_value();
  return out;
}

}  // namespace flowgate_test
}  // namespace

using flowgate_test::planning2;
using flowgate_test::solve;

// ── 1. Unit ─────────────────────────────────────────────────────────────

TEST_CASE("Flowgate — class name and JSON round trip")  // NOLINT
{
  CHECK(std::string_view {Flowgate::class_name.full_name()} == "Flowgate");
  CHECK(std::string_view {Flowgate::class_name.snake_case()} == "flowgate");

  constexpr std::string_view input = R"({
    "uid": 1, "name": "north", "description": "transfer limit",
    "lines": ["l1", 2], "coefficients": [1, -1],
    "min_flow": -100, "max_flow": [[60, 80]],
    "penalty": 5, "penalty_mode": "soft"})";
  const auto fg = daw::json::from_json<Flowgate>(input, StrictParsePolicy);
  const auto fg2 =
      daw::json::from_json<Flowgate>(daw::json::to_json(fg), StrictParsePolicy);
  for (const auto& f : {fg, fg2}) {
    CHECK(f.uid == Uid {1});
    CHECK(f.name == "north");
    CHECK(f.description.value_or("") == "transfer limit");
    REQUIRE(f.lines.size() == 2);
    CHECK(std::get<Name>(f.lines[0]) == "l1");
    CHECK(std::get<Uid>(f.lines[1]) == Uid {2});
    REQUIRE(f.coefficients.size() == 2);
    CHECK(f.coefficients[1] == doctest::Approx(-1.0));
    CHECK(f.min_flow.has_value());
    CHECK(f.max_flow.has_value());
    CHECK(f.penalty.value_or(0.0) == doctest::Approx(5.0));
    CHECK(f.penalty_mode.value_or("") == "soft");
  }
}

TEST_CASE("Flowgate — one ranged row per block, none without limits")  // NOLINT
{
  const auto base = solve(planning2({}));

  SUBCASE("both limits: one row per block with the signed coefficients")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [1, -1],
          "min_flow": -150, "max_flow": [[160, 170]] } ])",
    }));
    CHECK(s.num_rows() == base.num_rows() + 2);
    CHECK(s.objective == doctest::Approx(base.objective));

    auto& sys = s.system();
    const auto& li = sys.linear_interface();
    const auto& scenario = sys.scene().scenarios().front();
    const auto& stage = sys.phase().stages().front();
    const auto& fg = sys.elements<FlowgateLP>().front();
    const auto& rows = fg.flow_rows().begin()->second;
    REQUIRE(rows.size() == 2);
    const auto b1 = make_uid<Block>(1);
    const auto b2 = make_uid<Block>(2);
    CHECK(li.get_row_low()[rows.at(b1)] == doctest::Approx(-150.0));
    CHECK(li.get_row_upp()[rows.at(b1)] == doctest::Approx(160.0));
    CHECK(li.get_row_upp()[rows.at(b2)] == doctest::Approx(170.0));

    double sign = 1.0;
    for (const auto& line : sys.elements<LineLP>()) {
      for (const auto& [col, coeff] :
           line.signed_flow_terms(scenario, stage, b1))
      {
        CHECK(li.get_coeff(rows.at(b1), col) == doctest::Approx(sign * coeff));
      }
      sign = -sign;
    }
  }

  SUBCASE("no limit: the flow is only reported")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"] } ])",
    }));
    CHECK(s.num_rows() == base.num_rows());
  }

  SUBCASE("inactive flowgate")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "active": 0, "lines": ["l1", "l2"], "max_flow": 60 } ])",
    }));
    CHECK(s.num_rows() == base.num_rows());
  }

  SUBCASE("use_single_bus: no line flows, the limit is not applied")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "max_flow": 60 } ],
          "user_constraint_array": [ { "uid": 1, "name": "uc",
          "expression": "flowgate('F').flow <= 10" } ])",
        .model = R"(, "use_single_bus": true)",
    }));
    CHECK(s.objective == doctest::Approx(2 * 1000.0));
    CHECK(s.system().elements<FlowgateLP>().front().flow_rows().empty());
  }
}

TEST_CASE("Flowgate — input errors")  // NOLINT
{
  const auto valid = [](Planning planning)
  { return validate_planning(planning).errors.empty(); };
  const auto build = [](std::string_view fields)
  {
    return planning2({
        .system = std::format(
            R"(, "flowgate_array": [ {{ "uid": 1, "name": "F", {} }} ])",
            fields),
    });
  };
  for (const std::string_view fields :
       {
           R"("lines": ["l1", "nope"], "max_flow": 60)",
           R"("lines": ["l1", "l2"], "coefficients": [1], "max_flow": 60)",
           R"("lines": ["l1"], "max_flow": 60, "penalty": -1)",
       })
  {
    CAPTURE(fields);
    CHECK_FALSE(valid(build(fields)));
    CHECK_THROWS((void)PlanningLP(build(fields)));
  }
  for (const std::string_view fields :
       {
           R"("lines": [], "max_flow": 60)",
           R"("lines": ["l1", 1], "max_flow": 60)",
           R"("lines": ["l1"], "coefficients": [0], "max_flow": 60)",
       })
  {
    CAPTURE(fields);
    CHECK_FALSE(valid(build(fields)));
  }
  CHECK_THROWS((void)PlanningLP(
      build(R"("lines": ["l1"], "min_flow": 10, "max_flow": 5)")));
  CHECK(valid(build(R"("lines": ["l1", 2], "max_flow": 60)")));
}

// ── 2. Small solved case ────────────────────────────────────────────────

TEST_CASE("Flowgate — the limit binds and the prices separate")  // NOLINT
{
  SUBCASE("upper limit, one value per block")
  {
    // Block 1: 60 MW from b1; block 2: 80 MW.
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [1, -1],
          "max_flow": [[60, 80]] } ])",
    }));
    CHECK(s.objective
          == doctest::Approx((60 * 10) + (40 * 50) + (80 * 10) + (20 * 50)));
    for (const int b : {1, 2}) {
      const auto price = s.prices(b);
      REQUIRE(price.size() == 2);
      CHECK(price[0] == doctest::Approx(10.0));
      CHECK(price[1] == doctest::Approx(50.0));
      CHECK(s.flowgate_dual(b) == doctest::Approx(-40.0));
    }
  }

  SUBCASE("lower limit: the same case seen from b2")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [-1, 1],
          "min_flow": -60, "max_flow": 500 } ])",
    }));
    CHECK(s.objective == doctest::Approx(2 * ((60 * 10) + (40 * 50))));
    CHECK(s.flowgate_dual(1) == doctest::Approx(40.0));
  }

  SUBCASE("a line out of service counts as 0")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [1, -1],
          "max_flow": 60 } ])",
        .l2 = R"(, "active": 0)",
    }));
    CHECK(s.objective == doctest::Approx(2 * ((60 * 10) + (40 * 50))));
  }

  SUBCASE("soft limit: the excess pays the penalty")
  {
    // 40 MW above the limit at 5 $/MWh is cheaper than g2 (50 - 10).
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [1, -1],
          "max_flow": 60, "penalty": 5 } ])",
    }));
    CHECK(s.objective == doctest::Approx(2 * ((100 * 10) + (40 * 5))));
    const auto price = s.prices(1);
    CHECK(price[1] - price[0] == doctest::Approx(5.0));
  }

  SUBCASE("PAMPL reads the flow and the limit of a flowgate")
  {
    const auto s = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [1, -1],
          "max_flow": 60 } ],
          "user_constraint_array": [ { "uid": 1, "name": "half",
          "expression":
            "flowgate('F').flow <= 0.5 * flowgate('F').max_flow" } ])",
    }));
    CHECK(s.objective == doctest::Approx(2 * ((30 * 10) + (70 * 50))));
  }
}

TEST_CASE(  // NOLINT
    "Flowgate — equal to the same user constraint in every loss model")
{
  for (const std::string_view mode :
       {
           "none",
           "linear",
           "piecewise",
           "bidirectional",
           "piecewise_direct",
           "tangent_signed_flow",
       })
  {
    CAPTURE(mode);
    const auto model =
        std::format(R"(, "line_losses_mode": "{}", "loss_segments": 3)", mode);
    const std::string l2 =
        R"(, "resistance": 0.02, "voltage": 10, "lossfactor": 0.02)";
    const auto free =
        solve(planning2({.system = {}, .model = model, .l2 = l2}));
    const auto native = solve(planning2({
        .system = R"(, "flowgate_array": [ { "uid": 1, "name": "F",
          "lines": ["l1", "l2"], "coefficients": [1, -1],
          "max_flow": 60 } ])",
        .model = model,
        .l2 = l2,
    }));
    const auto uc = solve(planning2({
        .system = R"(, "user_constraint_array": [ { "uid": 1, "name": "F",
          "expression": "line('l1').flow - line('l2').flow <= 60" } ])",
        .model = model,
        .l2 = l2,
    }));
    CHECK(native.objective == doctest::Approx(uc.objective));
    CHECK(native.objective > free.objective + 1.0);
  }
}

// ── 3. IEEE 14 buses, 24 hours ──────────────────────────────────────────

TEST_CASE(  // NOLINT
    "Flowgate — IEEE 14 buses, 24 h: equal to the user constraint")
{
  std::ifstream in(std::filesystem::path {GTOPT_TEST_CASES_DIR} / "ieee_14b"
                   / "ieee_14b.json");
  REQUIRE(in.good());
  std::stringstream text;
  text << in.rdbuf();

  const auto run = [&](std::string_view extra)
  {
    auto planning = parse_planning_json(text.str());
    if (!extra.empty()) {
      planning.merge(parse_planning_json(
          std::format(R"({{ "system": {{ {} }} }})", extra)));
    }
    return solve(std::move(planning));
  };

  // The two lines of b1: its cheap unit cannot export more than 120 MW.
  const auto free = run("");
  const auto native = run(R"("flowgate_array": [ { "uid": 1,
    "name": "b1_export", "lines": ["l1_2", "l1_5"],
    "min_flow": -120, "max_flow": 120 } ])");
  const auto uc = run(R"("user_constraint_array": [
    { "uid": 1, "name": "up",
      "expression": "line('l1_2').flow + line('l1_5').flow <= 120" },
    { "uid": 2, "name": "dn",
      "expression": "line('l1_2').flow + line('l1_5').flow >= -120" } ])");

  CHECK(native.objective > free.objective + 1.0);
  CHECK(native.objective == doctest::Approx(uc.objective).epsilon(1e-8));
  CHECK(native.num_rows() == free.num_rows() + 24);
  CHECK(uc.num_rows() == free.num_rows() + 48);
}
