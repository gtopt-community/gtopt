// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_capacity_dual_scene_probability.cpp
 * @brief     Capacity duals do not depend on the scene probability
 * @date      2026-12-23
 *
 * The capacity columns are built once per scene with their cost weighted
 * by the scene probability.  The output divided their duals and reduced
 * costs by discount and duration only, so `capainst_dual` of a scene of
 * probability p came out p times too small.
 */

#include <cmath>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// Two scenarios with the same data, probabilities p1 and p2, in the
/// scenes of @p scene_array.
[[nodiscard]] Planning cdp_planning(double p1,
                                    double p2,
                                    std::string_view scene_array)
{
  Planning planning;
  planning.merge(parse_planning_json(std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
              "write_out": "all",
              "model_options": {{"use_single_bus": true,
                                "demand_fail_cost": 10000,
                                "scale_objective": 1000}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": {}}},
                       {{"uid": 2, "probability_factor": {}}}],
    "scene_array": [{}]}},
  "system": {{
    "name": "cdp",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                      "lmax": 100}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 1,
       "capacity": 0, "expcap": 10, "expmod": 4, "capmax": 1000,
       "annual_capcost": 87600}},
      {{"uid": 2, "name": "bk", "bus": "b1", "gcost": 51,
       "capacity": 1000}}]}}
}})",
      p1,
      p2,
      scene_array)));
  return planning;
}

/// The single value of `Generator/<field>_<kind>` of g1 in @p sys.
[[nodiscard]] double cdp_value(SystemLP& sys,
                               std::string_view field,
                               std::string_view kind)
{
  OutputContext oc(sys.system_context(),
                   sys.linear_interface(),
                   sys.scene().uid(),
                   sys.phase().uid(),
                   sys.phase().is_continuous());
  const auto& g1 = sys.element<GeneratorLP>(GeneratorLPSId {Uid {1}});
  REQUIRE(g1.add_to_output(oc));
  const OutputContext::ClassFieldName key {"Generator", field, kind};
  const auto it = oc.fields().find(key);
  REQUIRE(it != oc.fields().end());
  REQUIRE(it->second.size() == 1);
  const auto& entries = it->second.front().entries;
  REQUIRE(entries.size() == 1);
  return entries.front().second;
}

}  // namespace

TEST_CASE("Capacity duals are per scene, not times its probability")  // NOLINT
{
  // g1 saves 51 − 1 = 50 $/MWh and costs 87600 / 8760 = 10 $/MW·h, so all
  // 4 modules (40 MW) are built and one more MW of capacity is worth
  // 50 $/MW·h.  A module of 10 MW is then worth 10·(50 − 10) = 400 $/h:
  // the magnitude of the reduced cost of `expmod` at its bound.  `capmax`
  // is loose, so only the module bound binds and the duals are unique.
  struct Case
  {
    double p1;
    double p2;
    std::string_view scenes;
    std::size_t num_scenes;
  };
  constexpr std::string_view one_scene =
      R"({"uid": 1, "first_scenario": 0, "count_scenario": 2})";
  constexpr std::string_view two_scenes =
      R"({"uid": 1, "first_scenario": 0, "count_scenario": 1},
         {"uid": 2, "first_scenario": 1, "count_scenario": 1})";
  for (const auto& c :
       {
           Case {
               .p1 = 0.25,
               .p2 = 0.75,
               .scenes = one_scene,
               .num_scenes = 1,
           },
           Case {
               .p1 = 0.25,
               .p2 = 0.75,
               .scenes = two_scenes,
               .num_scenes = 2,
           },
       })
  {
    CAPTURE(c.num_scenes);
    PlanningLP plp(cdp_planning(c.p1, c.p2, c.scenes));
    REQUIRE(plp.resolve().has_value());
    REQUIRE(plp.systems().size() == c.num_scenes);
    for (auto& phases : plp.systems()) {
      auto& sys = phases.front();
      CAPTURE(sys.scene().uid());
      CHECK(std::abs(cdp_value(sys, "capainst", "dual"))
            == doctest::Approx(50.0));
      CHECK(std::abs(cdp_value(sys, "expmod", "cost"))
            == doctest::Approx(400.0));
    }
  }
}
