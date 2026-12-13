// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_auto_scale_theta_ldf.cpp
 * @brief     Auto `scale_theta` / `theta_max` / `scale_loss_link` and the
 *            tie-floor medians count only the lines that use them
 *
 * A mixed DC + LinDistFlow system (`ldf_voltage_max = 50`): three 110 kV
 * buses joined by θ lines, a 110/23 kV boundary transformer and a 23 kV
 * feeder.  The LinDistFlow branches (boundary + feeder) have no θ / KVL
 * row, so every θ statistic must equal the one of the Kirchhoff-only
 * subset.  The loss-link median counts only lines whose loss model has a
 * loss-link row (not `none` / `linear`, not a LinDistFlow tie).
 */

#include <cmath>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// @p ldf: add the 23 kV zone; @p model: extra model options.
std::string mixed_json(bool ldf, const std::string& model = {})
{
  const std::string ldf_buses = ldf ? R"(,
      {"uid": 4, "name": "m1", "voltage": 23},
      {"uid": 5, "name": "m2", "voltage": 23},
      {"uid": 6, "name": "m3", "voltage": 23})"
                                    : "";
  // MV lines: no voltage (Ω at the bus voltage), X/1² far from the θ
  // lines' X/V², so a wrongly counted line moves every median.
  const std::string ldf_lines = ldf ? R"(,
      {"uid": 4, "name": "tr", "bus_a": 2, "bus_b": 4, "voltage": 23,
       "resistance": 0.05, "reactance": 2.0, "tmax_ab": 50, "tmax_ba": 50},
      {"uid": 5, "name": "f1", "bus_a": 4, "bus_b": 5,
       "resistance": 0.3, "reactance": 0.4, "tmax_ab": 20, "tmax_ba": 20},
      {"uid": 6, "name": "f2", "bus_a": 5, "bus_b": 6,
       "resistance": 0.2, "reactance": 0.3, "tmax_ab": 20, "tmax_ba": 20},
      {"uid": 7, "name": "f3", "bus_a": 4, "bus_b": 6,
       "resistance": 0.000171, "reactance": 0.0003, "tmax_ab": 20,
       "tmax_ba": 20})"
                                    : "";
  return std::format(
      R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "network_model": "lindistflow", "ldf_voltage_max": 50,
      "line_losses_mode": "piecewise"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "mixed",
    "bus_array": [
      {{"uid": 1, "name": "h1", "voltage": 110, "reference_theta": 0}},
      {{"uid": 2, "name": "h2", "voltage": 110}},
      {{"uid": 3, "name": "h3", "voltage": 110}}{}
    ],
    "line_array": [
      {{"uid": 1, "name": "a", "bus_a": 1, "bus_b": 2, "voltage": 110,
        "resistance": 1.0, "reactance": 10.0, "tmax_ab": 100,
        "tmax_ba": 100}},
      {{"uid": 2, "name": "b", "bus_a": 2, "bus_b": 3, "voltage": 110,
        "resistance": 2.0, "reactance": 20.0, "tmax_ab": 100,
        "tmax_ba": 100}},
      {{"uid": 3, "name": "c", "bus_a": 1, "bus_b": 3, "voltage": 110,
        "resistance": 1.5, "reactance": 15.0, "tmax_ab": 100,
        "tmax_ba": 100}}{}
    ]
  }}
}})",
      model,
      ldf_buses,
      ldf_lines);
}

Planning parse(bool ldf, const std::string& model = {})
{
  return gtopt::test_json::planning_from_json_strict(mixed_json(ldf, model));
}

/// The model options after the PlanningLP passes (auto_scale_* are
/// private: run them through the constructor, which builds the LP).
ModelOptions resolved(Planning planning)
{
  const PlanningLP planning_lp(std::move(planning));
  return planning_lp.planning().options.model_options;
}

}  // namespace

TEST_CASE("auto scale_theta counts only the θ lines")  // NOLINT
{
  const auto mm = resolved(parse(/*ldf=*/true));
  const auto mh = resolved(parse(/*ldf=*/false));
  REQUIRE(mm.scale_theta.has_value());
  REQUIRE(mh.scale_theta.has_value());
  // median X/V² of {10, 15, 20}/110² = 15/12100
  CHECK(mh.scale_theta.value_or(0.0)
        == doctest::Approx(1.0 / (3.0 * 15.0 / (110.0 * 110.0))));
  CHECK(mm.scale_theta.value_or(0.0)
        == doctest::Approx(mh.scale_theta.value_or(-1.0)));
  REQUIRE(mm.theta_max.has_value());
  CHECK(mm.theta_max.value_or(0.0)
        == doctest::Approx(mh.theta_max.value_or(-1.0)));
}

TEST_CASE("auto scale_theta: plain LinDistFlow has no θ line")  // NOLINT
{
  auto p = parse(/*ldf=*/true);
  p.options.model_options.ldf_voltage_max.reset();  // all LinDistFlow
  CHECK_FALSE(resolved(std::move(p)).scale_theta.has_value());
}

TEST_CASE("tie-floor medians count only the θ lines")  // NOLINT
{
  const auto mixed = parse(/*ldf=*/true);
  const auto hv = parse(/*ldf=*/false);
  const auto m = PlanningLP::median_line_reactance_pu(mixed);
  const auto h = PlanningLP::median_line_reactance_pu(hv);
  REQUIRE(m.has_value());
  CHECK(m.value_or(0.0) == doctest::Approx(h.value_or(-1.0)));
  CHECK(PlanningLP::tiny_reactance_level_floors(mixed)
        == PlanningLP::tiny_reactance_level_floors(hv));
}

TEST_CASE("auto scale_loss_link counts only loss-link lines")  // NOLINT
{
  SUBCASE("lossless and linear lines are not counted")
  {
    // a: R/V² = 0.1/12100 = 8.3e-6 → 10^5 alone; counting b and c too
    // (1.65e-4, 1.24e-4) the median would give 10^4.
    auto p = parse(/*ldf=*/false);
    p.system.line_array[0].resistance = 0.1;
    p.system.line_array[1].use_line_losses = false;
    p.system.line_array[2].line_losses_mode = "linear";
    const auto p_mo = resolved(std::move(p));
    CHECK(p_mo.scale_loss_link.value_or(0.0) == doctest::Approx(1e5));
    auto all = parse(/*ldf=*/false);
    all.system.line_array[0].resistance = 0.1;
    const auto all_mo = resolved(std::move(all));
    CHECK(all_mo.scale_loss_link.value_or(0.0) == doctest::Approx(1e4));
  }
  SUBCASE("every line lossless: no lift")
  {
    auto q = parse(/*ldf=*/false);
    for (auto& l : q.system.line_array) {
      l.use_line_losses = false;
    }
    const auto q_mo = resolved(std::move(q));
    CHECK_FALSE(q_mo.scale_loss_link.has_value());
  }
  SUBCASE("a LinDistFlow tie is lossless, unless tie_line_losses")
  {
    // only f3 (the 23 kV tie) keeps a loss model
    const auto only_tie = [](Planning& p)
    {
      for (auto& l : p.system.line_array) {
        l.use_line_losses = l.name == "f3";
      }
    };
    auto p = parse(/*ldf=*/true);
    only_tie(p);
    const auto p_mo = resolved(std::move(p));
    CHECK_FALSE(p_mo.scale_loss_link.has_value());
    auto k = parse(/*ldf=*/true, R"(, "tie_line_losses": true)");
    only_tie(k);
    const auto k_mo = resolved(std::move(k));
    CHECK(k_mo.scale_loss_link.has_value());
    auto dc = parse(/*ldf=*/true, R"(, "tiny_reactance_mode": "dc")");
    only_tie(dc);
    const auto dc_mo = resolved(std::move(dc));
    CHECK(dc_mo.scale_loss_link.has_value());
  }
}
