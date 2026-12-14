// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_aperture_order_wetness.cpp
 * @brief     Regression: `aperture_order_check` warns when Phase.apertures
 *            is not wetness-ordered while `num_apertures` sub-selection
 *            (`head` / `tail` / `stride`) relies on that order
 *
 * Invariant under test: `head` assumes the first entry of each phase's
 * aperture list is the wettest; `tail` assumes the last is the driest;
 * `stride` (N ≥ 2) assumes both.  An arbitrary-order list silently makes
 * `head` train on the driest opening (production incident gtopt_upme_e12:
 * warmup solved dry hydrology, cuts over-estimated, LB 3× UB).  The
 * validation check `aperture_order_wetness` scores every listed aperture
 * by its per-phase inflow energy (inline per-scenario arrays) and warns
 * per offending phase.  It is advisory only — the selection never
 * changes.
 *
 * All cases are synthetic and inline: 1 phase × 1 stage × 2 blocks, two
 * hydrologies (wet 20 / dry 5 m³/s) carried by a 3-D per-scenario inflow
 * array, two apertures.
 */

#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// Two apertures (uids 1, 2 → source scenarios 1, 2).  Scenario 1 is WET
/// (20 m³/s), scenario 2 is DRY (5 m³/s), constant over the phase's
/// 2 blocks.  `num_apertures < 0` omits the key (no truncation).
[[nodiscard]] auto two_aperture_planning(
    const std::vector<int>& phase_apertures,
    int num_apertures,
    std::string_view mode,
    std::string_view order_check) -> Planning
{
  const auto join = [](const std::vector<int>& uids)
  {
    std::string out;
    for (std::size_t i = 0; i < uids.size(); ++i) {
      out += std::format("{}{}", i == 0 ? "" : ", ", uids[i]);
    }
    return out;
  };
  const std::string num_json = num_apertures < 0
      ? std::string {}
      : std::format("\"num_apertures\": {},\n      ", num_apertures);
  const std::string check_json = order_check.empty()
      ? std::string {}
      : std::format("\"aperture_order_check\": \"{}\",\n      ", order_check);

  auto planning = gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1000.0}},
    "sddp_options": {{
      {2}{3}"aperture_selection_mode": "{1}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1.0}}, {{"uid": 2, "duration": 1.0}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1}}, {{"uid": 2}}, {{"uid": 3}}],
    "phase_array": [{{"uid": 1, "first_stage": 0, "count_stage": 1,
                      "apertures": [{0}]}}],
    "scene_array": [{{"uid": 1, "first_scenario": 0, "count_scenario": 1}}],
    "aperture_array": [
      {{"uid": 1, "source_scenario": 1, "probability_factor": 0.5}},
      {{"uid": 2, "source_scenario": 2, "probability_factor": 0.5}},
      {{"uid": 3, "source_scenario": 3, "probability_factor": 0.0}}
    ]
  }},
  "system": {{
    "name": "aperture_order",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10.0, "capacity": 50.0}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "capacity": 40.0}}],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_down", "drain": true}}
    ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0.0, "fmax": 100.0}}
    ],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
        "emin": 0.0, "emax": 100.0, "eini": 50.0, "efin": 30.0,
        "efin_cost": 1000.0,
        "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}}
    ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
        "discharge": [[ [20.0, 20.0] ], [ [5.0, 5.0] ], [ [12.5, 12.5] ]]}}
    ],
    "turbine_array": [
      {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
        "production_factor": 1.0}}
    ]
  }}
}})",
      join(phase_apertures),
      mode,
      num_json,
      check_json));
  return planning;
}

bool has_wetness_warning(const ValidationResult& result)
{
  for (const auto& w : result.errors) {
    MESSAGE("validation error: ", w);
  }
  for (const auto& w : result.warnings) {
    MESSAGE("validation warning: ", w);
  }
  return std::ranges::any_of(result.warnings,
                             [](const std::string& w)
                             { return w.contains("wettest→driest"); });
}

}  // namespace

TEST_CASE(
    "aperture_order_check warns on inverted Phase.apertures order")  // NOLINT
{
  // Wetness: aperture 1 (scenario 1, inflow 20×2) > aperture 2 (5×2).

  SUBCASE("head + dry-first warns and names the phase and the aperture")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "head", "");
    const auto result = validate_planning(planning);
    REQUIRE(has_wetness_warning(result));
    const auto& w = *std::ranges::find_if(
        result.warnings,
        [](const std::string& x) { return x.contains("wettest→driest"); });
    CHECK(w.contains("Phase uid=1"));
    CHECK(w.contains("aperture uid=2"));  // the dry one head picks
    CHECK(w.contains("aperture_selection_mode='head'"));
  }

  SUBCASE("head + wettest-first is silent")
  {
    auto planning = two_aperture_planning({1, 2}, 1, "head", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("tail + dry-last is silent (tail picks the driest, as written)")
  {
    auto planning = two_aperture_planning({1, 2}, 1, "tail", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("tail + wet-last warns (tail expects the driest last)")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "tail", "");
    const auto result = validate_planning(planning);
    REQUIRE(has_wetness_warning(result));
    const auto& w = *std::ranges::find_if(
        result.warnings,
        [](const std::string& x) { return x.contains("wettest→driest"); });
    CHECK(w.contains("aperture_selection_mode='tail'"));
    CHECK(w.contains("aperture uid=1"));  // the wet one tail picks
  }

  SUBCASE("stride N=2 over an inverted 3-aperture list warns on the ends")
  {
    // stride with N ≥ 2 picks BOTH ends: first = dry (uid 2) is not the
    // wettest, last = wet (uid 1) is not the driest.
    auto planning = two_aperture_planning({2, 1, 3}, 2, "stride", "");
    CHECK(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("no truncation (num_apertures == list size) is silent")
  {
    auto planning = two_aperture_planning({2, 1}, 2, "head", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("no truncation (num_apertures unset) is silent")
  {
    auto planning = two_aperture_planning({2, 1}, -1, "head", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("aperture_order_check='off' silences the warning")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "head", "off");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }
}

TEST_CASE(
    "aperture_order_check needs a per-scenario spread to speak")  // NOLINT
{
  // Scalar inflow: scenario-invariant → no ranking information → silent
  // even with an arbitrary aperture order.
  auto planning = two_aperture_planning({2, 1}, 1, "head", "");
  for (auto& flow : planning.system.flow_array) {
    flow.discharge = 12.0;  // scalar broadcast
  }
  CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
}
