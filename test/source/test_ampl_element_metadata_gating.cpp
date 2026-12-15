// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ampl_element_metadata_gating.cpp
 * @brief     The F9 filter-metadata registry is gated and built once
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <string>
#include <string_view>
#include <variant>

#include <doctest/doctest.h>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// Two stages of one block each: every element's `add_to_lp` runs
/// twice in the (single) cell.
[[nodiscard]] Simulation two_stage_simulation()
{
  return {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
              {
                  .uid = Uid {2},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
              {
                  .uid = Uid {2},
                  .first_block = 1,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
}

// Buses referenced by name (generator, line l12) and by uid (demand,
// line l23); uids deliberately out of order inside every class.
constexpr std::string_view metadata_json = R"({
   "name":"metadata_gating",
   "bus_array":[{"uid":3,"name":"b3","type":"hv"},{"uid":1,"name":"b1"},
                {"uid":2,"name":"b2"}],
   "generator_array":[
    {"uid":7,"name":"g7","type":"hydro","bus":"b1","pmax":100,"gcost":10,
     "capacity":100},
    {"uid":2,"name":"g2","type":"diesel","bus":3,"pmax":50,"gcost":20,
     "capacity":50}],
   "demand_array":[{"uid":5,"name":"d5","bus":2,"lmax":10},
                   {"uid":1,"name":"d1","bus":"b3","lmax":10}],
   "line_array":[
    {"uid":9,"name":"l12","type":"ac","bus_a":"b1","bus_b":"b2",
     "reactance":0.1,"tmax_ab":100,"tmax_ba":100},
    {"uid":4,"name":"l23","bus_a":2,"bus_b":3,
     "reactance":0.1,"tmax_ab":100,"tmax_ba":100}]})";

[[nodiscard]] const AmplMetadataValue* metadata_value(
    const AmplElementMetadata* md, std::string_view key)
{
  if (md == nullptr) {
    return nullptr;
  }
  const auto it = std::ranges::find_if(
      *md, [key](const auto& kv) { return kv.first == key; });
  return it != md->end() ? &it->second : nullptr;
}

[[nodiscard]] std::string metadata_string(const AmplElementMetadata* md,
                                          std::string_view key)
{
  const auto* v = metadata_value(md, key);
  if (v == nullptr) {
    return "<none>";
  }
  const auto* s = std::get_if<std::string>(v);
  return s != nullptr ? *s : std::string {"<not a string>"};
}

[[nodiscard]] double metadata_number(const AmplElementMetadata* md,
                                     std::string_view key)
{
  const auto* v = metadata_value(md, key);
  if (v == nullptr) {
    return -1.0;
  }
  const auto* d = std::get_if<double>(v);
  return d != nullptr ? *d : -2.0;
}

}  // namespace

TEST_CASE(  // NOLINT
    "AMPL element metadata — registry stays empty without a consumer")
{
  // No user constraint, user model or PAMPL evaluation: the registry is
  // never read, so no element builds or registers its bundle.
  const PlanningOptionsLP options;
  const auto sim = two_stage_simulation();
  SimulationLP simulation_lp(sim, options);
  REQUIRE_FALSE(simulation_lp.need_ampl_variables());
  const auto system = gtopt::test_json::system_from_json(metadata_json);
  const SystemLP system_lp(system, simulation_lp);
  const auto& sc = system_lp.system_context();

  CHECK(sc.find_ampl_element_metadata("bus", Uid {3}) == nullptr);
  CHECK(sc.find_ampl_element_metadata("generator", Uid {7}) == nullptr);
  CHECK(sc.find_ampl_element_metadata("generator", Uid {2}) == nullptr);
  CHECK(sc.find_ampl_element_metadata("demand", Uid {5}) == nullptr);
  CHECK(sc.find_ampl_element_metadata("line", Uid {9}) == nullptr);
  CHECK(sc.find_ampl_element_metadata("line", Uid {4}) == nullptr);
  CHECK_FALSE(sc.need_ampl_element_metadata("generator", Uid {7}));

  // A direct registration is a no-op too.
  simulation_lp.register_ampl_element_metadata(
      SceneIndex {0},
      PhaseIndex {0},
      "generator",
      Uid {7},
      AmplElementMetadata {
          {"type", AmplMetadataValue {std::string {"x"}}},
      });
  CHECK_FALSE(simulation_lp.has_ampl_element_metadata(
      SceneIndex {0}, PhaseIndex {0}, "generator", Uid {7}));
}

TEST_CASE(  // NOLINT
    "AMPL element metadata — registered once per cell, same content")
{
  const PlanningOptionsLP options;
  const auto sim = two_stage_simulation();
  SimulationLP simulation_lp(sim, options);
  simulation_lp.set_need_ampl_variables(/*v=*/true);
  const auto system = gtopt::test_json::system_from_json(metadata_json);
  const SystemLP system_lp(system, simulation_lp);
  const auto& sc = system_lp.system_context();

  // Content: name- and uid-referenced buses both resolve to the uid.
  CHECK(metadata_string(sc.find_ampl_element_metadata("bus", Uid {3}), "type")
        == "hv");
  CHECK(sc.find_ampl_element_metadata("bus", Uid {1}) == nullptr);  // no type

  const auto* g7 = sc.find_ampl_element_metadata("generator", Uid {7});
  CHECK(metadata_string(g7, "type") == "hydro");
  CHECK(metadata_number(g7, "bus") == doctest::Approx(1.0));
  const auto* g2 = sc.find_ampl_element_metadata("generator", Uid {2});
  CHECK(metadata_string(g2, "type") == "diesel");
  CHECK(metadata_number(g2, "bus") == doctest::Approx(3.0));

  CHECK(metadata_number(sc.find_ampl_element_metadata("demand", Uid {5}), "bus")
        == doctest::Approx(2.0));
  CHECK(metadata_number(sc.find_ampl_element_metadata("demand", Uid {1}), "bus")
        == doctest::Approx(3.0));

  const auto* l12 = sc.find_ampl_element_metadata("line", Uid {9});
  CHECK(metadata_string(l12, "type") == "ac");
  CHECK(metadata_number(l12, "bus_a") == doctest::Approx(1.0));
  CHECK(metadata_number(l12, "bus_b") == doctest::Approx(2.0));
  const auto* l23 = sc.find_ampl_element_metadata("line", Uid {4});
  CHECK(metadata_number(l23, "bus_a") == doctest::Approx(2.0));
  CHECK(metadata_number(l23, "bus_b") == doctest::Approx(3.0));

  // Already in the cell: a third add_to_lp would not rebuild it.
  CHECK_FALSE(sc.need_ampl_element_metadata("generator", Uid {7}));
  CHECK_FALSE(sc.need_ampl_element_metadata("line", Uid {4}));
  // An element the cell does not hold yet still needs it.
  CHECK(sc.need_ampl_element_metadata("generator", Uid {99}));
}

TEST_CASE(  // NOLINT
    "AMPL element metadata — unordered inserts, overwrite, stable pointer")
{
  const PlanningOptionsLP options;
  const auto sim = two_stage_simulation();
  SimulationLP simulation_lp(sim, options);
  simulation_lp.set_need_ampl_variables(/*v=*/true);

  const SceneIndex scene {0};
  const PhaseIndex phase {0};
  const auto reg = [&](std::string_view cls, int uid, double v)
  {
    simulation_lp.register_ampl_element_metadata(
        scene,
        phase,
        cls,
        Uid {uid},
        AmplElementMetadata {
            {"cap", AmplMetadataValue {v}},
        });
  };

  // Classes in system order (not key order) and descending uids.
  reg("line", 1000, 1.0);
  const auto* first = simulation_lp.find_ampl_element_metadata(
      scene, phase, "line", Uid {1000});
  REQUIRE(first != nullptr);
  for (int uid = 999; uid > 0; --uid) {
    reg("line", uid, static_cast<double>(uid));
    reg("generator", uid, static_cast<double>(-uid));
    reg("bus", uid, 0.5);
  }
  // Node-based storage: the first pointer survived 2997 inserts.
  CHECK(first
        == simulation_lp.find_ampl_element_metadata(
            scene, phase, "line", Uid {1000}));

  for (int uid = 1; uid < 1000; ++uid) {
    CHECK(metadata_number(simulation_lp.find_ampl_element_metadata(
                              scene, phase, "line", Uid {uid}),
                          "cap")
          == doctest::Approx(static_cast<double>(uid)));
    CHECK(metadata_number(simulation_lp.find_ampl_element_metadata(
                              scene, phase, "generator", Uid {uid}),
                          "cap")
          == doctest::Approx(static_cast<double>(-uid)));
  }

  // A second registration overwrites.
  reg("line", 5, 42.0);
  CHECK(metadata_number(simulation_lp.find_ampl_element_metadata(
                            scene, phase, "line", Uid {5}),
                        "cap")
        == doctest::Approx(42.0));

  // Release empties the cell; a rebuild may register again.
  simulation_lp.release_ampl_cell(scene, phase);
  CHECK_FALSE(
      simulation_lp.has_ampl_element_metadata(scene, phase, "line", Uid {5}));
}
