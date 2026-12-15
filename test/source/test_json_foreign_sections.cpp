// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_foreign_sections.cpp
 * @brief     The closed allow-list of top-level planning keys of other
 *            tools (gtopt-stability), and `line_impedance_units`
 * (P0-3)
 */

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_foreign_sections.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/validate_planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace foreign_sections_test
{
namespace
{

/// A planning with `extra` members appended at the top level.
std::string fs_planning(std::string_view extra_front,
                        std::string_view extra_back)
{
  std::string s = "{\n";
  s += extra_front;
  s += R"(  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "fs",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1}]
  })";
  s += extra_back;
  s += "\n}\n";
  return s;
}

constexpr std::string_view k_dyn = R"(  "dynamics": {
    "genrou_array": [{"uid": 1, "generator": 1, "h": 4.5, "mbase": 100}],
    "options": {"frequency_reference": "coi"}
  },
)";

constexpr std::string_view k_stab = R"(,
  "stability": {"event_array": [{"t": 1.0, "kind": "fault", "bus": 1}]})";

/// RAII setenv of GTOPT_JSON_FOREIGN_SECTIONS.
struct EnvGuard
{
  explicit EnvGuard(const char* value)
  {
    platform::set_env(std::string {k_json_foreign_sections_env}, value);
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;
  EnvGuard(EnvGuard&&) = delete;
  EnvGuard& operator=(EnvGuard&&) = delete;
  ~EnvGuard()
  {
    platform::unset_env(std::string {k_json_foreign_sections_env});
  }
};

}  // namespace
}  // namespace foreign_sections_test

using namespace foreign_sections_test;

TEST_CASE("foreign sections: the allow-list")  // NOLINT
{
  CHECK(k_foreign_sections_version >= 1);
  REQUIRE(find_foreign_section("dynamics") != nullptr);
  CHECK(find_foreign_section("dynamics")->owner == "gtopt-stability");
  CHECK(find_foreign_section("stability") != nullptr);
  CHECK(find_foreign_section("dynamic") == nullptr);
  CHECK(find_foreign_section("Dynamics") == nullptr);
  CHECK(find_foreign_section("system") == nullptr);
  CHECK(json_foreign_sections_enabled());
}

TEST_CASE("foreign sections: a planning with dynamics loads")  // NOLINT
{
  const auto text = fs_planning(k_dyn, k_stab);
  const auto p = parse_planning_json(text);
  REQUIRE(p.system.generator_array.size() == 1);
  CHECK(p.system.generator_array.front().name == "g1");
  CHECK(p.system.bus_array.size() == 1);
}

TEST_CASE("foreign sections: typos and nested names still fail")  // NOLINT
{
  CHECK_THROWS(std::ignore = parse_planning_json(fs_planning(R"(  "dynamic": {},
)",
                                                             "")));
  CHECK_THROWS(std::ignore =
                   parse_planning_json(fs_planning(R"(  "Dynamics": {},
)",
                                                   "")));
  // the reserved name below the root is an unknown member of System
  std::string nested = fs_planning("", "");
  const auto at = nested.find(R"("name": "fs",)");
  REQUIRE(at != std::string::npos);
  nested.insert(at, R"("dynamics": {}, )");
  CHECK_THROWS(std::ignore = parse_planning_json(nested));
  // a malformed foreign section is still a JSON error
  CHECK_THROWS(std::ignore =
                   parse_planning_json(fs_planning(R"(  "dynamics": {"a": 1.},
)",
                                                   "")));
}

TEST_CASE("foreign sections: GTOPT_JSON_FOREIGN_SECTIONS=0")  // NOLINT
{
  const EnvGuard env {"off"};
  CHECK_FALSE(json_foreign_sections_enabled());
  CHECK_THROWS(std::ignore = parse_planning_json(fs_planning(k_dyn, "")));
}

TEST_CASE("foreign sections: blanking keeps lines and commas valid")  // NOLINT
{
  SUBCASE("first, middle and last members")
  {
    std::string text = fs_planning(k_dyn, k_stab);
    const auto size = text.size();
    const auto lines = std::ranges::count(text, '\n');
    const auto hits = blank_foreign_sections(text, "t");
    REQUIRE(hits.size() == 2);
    CHECK(hits[0].key == "dynamics");
    CHECK(hits[1].key == "stability");
    CHECK(hits[0].bytes > 20);
    CHECK(text.size() == size);
    CHECK(std::ranges::count(text, '\n') == lines);
    CHECK_FALSE(text.contains("genrou"));
    CHECK_FALSE(text.contains("event_array"));
    CHECK_NOTHROW((void)parse_planning_json(text));
  }
  SUBCASE("the only member and a scalar value")
  {
    std::string only = R"({"dynamics": "lib/x.json"})";
    CHECK(blank_foreign_sections(only, "t").size() == 1);
    CHECK(only.find_first_not_of(' ', 1) == only.size() - 1);
    std::string two = R"({"stability": [1, 2], "dynamics": null})";
    CHECK(blank_foreign_sections(two, "t").size() == 2);
    CHECK(two.front() == '{');
    CHECK(two.find_first_not_of(' ', 1) == two.size() - 1);
  }
  SUBCASE("not an object: untouched")
  {
    std::string arr = R"([{"dynamics": 1}])";
    const auto copy = arr;
    CHECK(blank_foreign_sections(arr, "t").empty());
    CHECK(arr == copy);
  }
}

TEST_CASE("foreign sections: the file loader skips them")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("foreign_sections");
  const auto net = dir / "network.json";
  const auto dyn = dir / "dyn_params.json";
  {
    std::ofstream(net) << fs_planning("", "");
    // a dynamics-only file of the case library: options + dynamics
    std::ofstream(dyn) << R"({
  "options": {"model_options": {"line_impedance_units": "pu"}},
  "dynamics": {"plant_type_array": [{"name": "hydro_typ"}]}
})";
  }
  const auto p = parse_planning_files({net.string(), dyn.string()});
  REQUIRE(p.has_value());
  CHECK(p->system.generator_array.size() == 1);
  CHECK(p->options.model_options.line_impedance_units.value_or("") == "pu");
  std::filesystem::remove_all(dir);
}

TEST_CASE("line_impedance_units: conflicting merges are errors")  // NOLINT
{
  ModelOptions a;
  a.line_impedance_units = "ohm_kv";
  ModelOptions same;
  same.line_impedance_units = "ohm_kv";
  CHECK_NOTHROW(a.merge(same));
  ModelOptions unset;
  CHECK_NOTHROW(a.merge(unset));
  CHECK(a.line_impedance_units.value_or("") == "ohm_kv");
  ModelOptions other;
  other.line_impedance_units = "pu";
  CHECK_THROWS_AS(a.merge(other), std::invalid_argument);
}

TEST_CASE("line_impedance_units: validation")  // NOLINT
{
  const auto with = [](std::string_view units, std::string_view line)
  {
    return std::string {R"({"options": {"model_options":
      {"line_impedance_units": ")"}
    + std::string {units} + R"("}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "u",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1}],
    "line_array": [{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
                    "tmax_ab": 10, "tmax_ba": 10, )"
        + std::string {line} + R"(},
                   {"uid": 2, "name": "dc", "bus_a": 1, "bus_b": 2,
                    "tmax_ab": 10, "tmax_ba": 10}]
  }
})";
  };
  const auto errors = [](const std::string& text)
  {
    auto p = parse_planning_json(text);
    const auto r = validate_planning(p);
    std::string all;
    for (const auto& e : r.errors) {
      all += e;
      all += '\n';
    }
    return all;
  };
  // ohm_kv: voltage required (the DC link without reactance is exempt)
  CHECK_FALSE(errors(with("ohm_kv", R"("voltage": 0.38, "reactance": 0.01)"))
                  .contains("line_impedance_units"));
  CHECK(errors(with("ohm_kv", R"("reactance": 0.01)"))
            .contains("line_impedance_units = 'ohm_kv': 1 line(s)"));
  CHECK(errors(with("ohm_kv", R"("voltage": 0, "reactance": 0.01)"))
            .contains("line_impedance_units"));
  // pu: no voltage
  CHECK_FALSE(errors(with("pu", R"("reactance": 0.01)"))
                  .contains("line_impedance_units"));
  CHECK(errors(with("pu", R"("voltage": 220, "reactance": 0.01)"))
            .contains("line_impedance_units = 'pu': 1 line(s)"));
  // a bad name
  CHECK(errors(with("ohm", R"("reactance": 0.01)"))
            .contains("line_impedance_units: unknown value 'ohm'"));
}
