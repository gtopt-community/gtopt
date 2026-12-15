// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// End-to-end integration tests for the naming-dialects registry: prove
// that `parse_planning_json` actually invokes the alias-canonicalize
// hook and that the result is structurally identical to the canonical
// form.
//
// These tests are the safety net before refactoring the AMPL resolver
// (`source/element_column_resolver.cpp`) to also consult the registry.
// A regression in `parse_planning_json` (e.g. someone silently drops
// the `canonicalize_json_keys(...)` call) would otherwise pass every
// unit test we ship today.

#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_generator.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/names_registry.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

// clang-format off
constexpr std::string_view kCanonicalPlanning = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [
        {
          "uid": 1,
          "duration": 1
        }
      ],
      "stage_array": [
        {
          "uid": 1,
          "first_block": 0,
          "count_block": 1,
          "active": 1
        }
      ],
      "scenario_array": [
        {
          "uid": 1,
          "probability_factor": 1
        }
      ]
    },
    "system": {
      "name": "naming_dialects_e2e",
      "bus_array": [
        {
          "uid": 1,
          "name": "b1"
        },
        {
          "uid": 2,
          "name": "b2"
        }
      ],
      "generator_array": [
        {
          "uid": 1,
          "name": "g1",
          "bus": "b1",
          "pmin": 0,
          "pmax": 300,
          "gcost": 20
        }
      ],
      "demand_array": [
        {
          "uid": 1,
          "name": "d2",
          "bus": "b2",
          "lmax": [
            [
              150.0
            ]
          ]
        }
      ],
      "line_array": [
        {
          "uid": 1,
          "name": "l1_2",
          "bus_a": "b1",
          "bus_b": "b2",
          "reactance": 0.02,
          "tmax_ab": 300,
          "tmax_ba": 300
        }
      ]
    }
  }
)json";

// Same Planning, but every aliasable field on Generator / Demand /
// Line uses the §11 'modern' alias instead of the canonical key.
// Note: top-level `demand_fail_cost` stays canonical because the
// canonicalize hook also accepts canonical (no change required); the
// alias coverage in this fixture is on the per-element side.
constexpr std::string_view kAliasedPlanning = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "value_of_lost_load": 1000
      }
    },
    "simulation": {
      "block_array": [
        {
          "uid": 1,
          "duration": 1
        }
      ],
      "stage_array": [
        {
          "uid": 1,
          "first_block": 0,
          "count_block": 1,
          "active": 1
        }
      ],
      "scenario_array": [
        {
          "uid": 1,
          "probability_factor": 1
        }
      ]
    },
    "system": {
      "name": "naming_dialects_e2e",
      "bus_array": [
        {
          "uid": 1,
          "name": "b1"
        },
        {
          "uid": 2,
          "name": "b2"
        }
      ],
      "generator_array": [
        {
          "uid": 1,
          "name": "g1",
          "bus": "b1",
          "min_power": 0,
          "max_power": 300,
          "marginal_cost": 20
        }
      ],
      "demand_array": [
        {
          "uid": 1,
          "name": "d2",
          "bus": "b2",
          "max_demand": [
            [
              150.0
            ]
          ]
        }
      ],
      "line_array": [
        {
          "uid": 1,
          "name": "l1_2",
          "bus_a": "b1",
          "bus_b": "b2",
          "reactance": 0.02,
          "max_flow_ab": 300,
          "max_flow_ba": 300
        }
      ]
    }
  }
)json";
// clang-format on

}  // namespace

TEST_CASE(  // NOLINT
    "parse_planning_json — aliased keys produce same Planning as canonical")
{
  const auto canonical = parse_planning_json(kCanonicalPlanning);
  const auto aliased = parse_planning_json(kAliasedPlanning);

  SUBCASE("system / element counts match")
  {
    CHECK(canonical.system.name == aliased.system.name);
    CHECK(canonical.system.bus_array.size() == aliased.system.bus_array.size());
    CHECK(canonical.system.generator_array.size()
          == aliased.system.generator_array.size());
    CHECK(canonical.system.demand_array.size()
          == aliased.system.demand_array.size());
    CHECK(canonical.system.line_array.size()
          == aliased.system.line_array.size());
  }

  SUBCASE("Generator alias keys populate the canonical struct members")
  {
    REQUIRE(!aliased.system.generator_array.empty());
    const auto& g_alias = aliased.system.generator_array[0];
    const auto& g_canon = canonical.system.generator_array[0];

    CHECK(g_alias.uid == g_canon.uid);
    CHECK(g_alias.name == g_canon.name);
    CHECK(g_alias.pmin.has_value());
    CHECK(g_alias.pmax.has_value());
    CHECK(g_alias.gcost.has_value());
    CHECK(g_canon.pmin.has_value());
    CHECK(g_canon.pmax.has_value());
    CHECK(g_canon.gcost.has_value());
  }

  SUBCASE("Demand alias keys populate the canonical struct members")
  {
    REQUIRE(!aliased.system.demand_array.empty());
    const auto& d_alias = aliased.system.demand_array[0];
    const auto& d_canon = canonical.system.demand_array[0];

    CHECK(d_alias.uid == d_canon.uid);
    CHECK(d_alias.lmax.has_value());
    CHECK(d_canon.lmax.has_value());
  }

  SUBCASE("Line alias keys populate the canonical struct members")
  {
    REQUIRE(!aliased.system.line_array.empty());
    const auto& l_alias = aliased.system.line_array[0];
    const auto& l_canon = canonical.system.line_array[0];

    CHECK(l_alias.uid == l_canon.uid);
    CHECK(l_alias.tmax_ab.has_value());
    CHECK(l_alias.tmax_ba.has_value());
    CHECK(l_canon.tmax_ab.has_value());
    CHECK(l_canon.tmax_ba.has_value());
  }

  SUBCASE("model_options alias keys populate the canonical option fields")
  {
    // The aliased fixture used `value_of_lost_load` instead of
    // `demand_fail_cost`; both should land in the same option.
    CHECK(canonical.options.model_options.demand_fail_cost.has_value());
    CHECK(aliased.options.model_options.demand_fail_cost.has_value());
    if (canonical.options.model_options.demand_fail_cost.has_value()
        && aliased.options.model_options.demand_fail_cost.has_value())
    {
      CHECK(
          *canonical.options.model_options.demand_fail_cost
          == doctest::Approx(*aliased.options.model_options.demand_fail_cost));
    }
  }

  SUBCASE("byte-equal Generator JSON round-trip — strongest equivalence")
  {
    // `Planning` has no deducible json_data_contract (it's parsed via
    // json_member_list applied to a Planning ctor, not to_json-able),
    // but individual elements *are* round-trippable.  Serialising
    // both sides' Generator[0] and comparing the strings byte-for-byte
    // proves the alias parse produced the same value, not just the
    // same shape.  A regression that drops the canonicalize hook
    // would cause the alias-side parse to throw (StrictParsePolicy
    // rejects unknown keys) and this subcase would never execute.
    REQUIRE(!aliased.system.generator_array.empty());
    REQUIRE(!canonical.system.generator_array.empty());
    const auto alias_gen =
        daw::json::to_json(aliased.system.generator_array[0]);
    const auto canon_gen =
        daw::json::to_json(canonical.system.generator_array[0]);
    CHECK(alias_gen == canon_gen);
  }

  SUBCASE("byte-equal Line JSON round-trip")
  {
    REQUIRE(!aliased.system.line_array.empty());
    REQUIRE(!canonical.system.line_array.empty());
    const auto alias_line = daw::json::to_json(aliased.system.line_array[0]);
    const auto canon_line = daw::json::to_json(canonical.system.line_array[0]);
    CHECK(alias_line == canon_line);
  }

  SUBCASE("byte-equal Demand JSON round-trip")
  {
    REQUIRE(!aliased.system.demand_array.empty());
    REQUIRE(!canonical.system.demand_array.empty());
    const auto alias_dem = daw::json::to_json(aliased.system.demand_array[0]);
    const auto canon_dem = daw::json::to_json(canonical.system.demand_array[0]);
    CHECK(alias_dem == canon_dem);
  }
}

TEST_CASE(  // NOLINT
    "parse_planning_json — canonical keys round-trip through the hook")
{
  // Sanity guard: the canonicalize hook must be a no-op on already-
  // canonical input.  Confirms the hook doesn't drop or rewrite any
  // canonical key (would mean an alias accidentally collides with a
  // canonical name).
  const auto first = parse_planning_json(kCanonicalPlanning);
  REQUIRE(!first.system.generator_array.empty());
  REQUIRE(!first.system.demand_array.empty());
  REQUIRE(!first.system.line_array.empty());

  CHECK(first.system.generator_array[0].pmax.has_value());
  CHECK(first.system.generator_array[0].gcost.has_value());
  CHECK(first.system.demand_array[0].lmax.has_value());
  CHECK(first.system.line_array[0].tmax_ab.has_value());
}

TEST_CASE("NamesRegistry — load from shipped on-disk file")  // NOLINT
{
  // Bypass the singleton + compiled-in dictionary; force a file read
  // of the shipped `share/gtopt/naming_dialects.json` through the
  // file-loading constructor (the code path of an explicit
  // `$GTOPT_NAMING_DIALECTS_FILE` override).
  const auto path =
      std::filesystem::path {GTOPT_TEST_SHARE_DIR} / "naming_dialects.json";
  REQUIRE(std::filesystem::exists(path));

  const NamesRegistry r {path};

  SUBCASE("source_path is set when constructed from a file")
  {
    CHECK(r.source_path().value_or(std::filesystem::path {}) == path);
  }

  SUBCASE("file-loaded registry resolves the shipped Generator aliases")
  {
    CHECK(r.canonical_for("marginal_cost").value_or("") == "gcost");
    CHECK(r.canonical_for("max_power").value_or("") == "pmax");
  }

  SUBCASE("file-loaded registry resolves the shipped Demand aliases")
  {
    CHECK(r.canonical_for("max_demand").value_or("") == "lmax");
  }

  SUBCASE("file-loaded registry resolves the shipped Line aliases")
  {
    CHECK(r.canonical_for("max_flow_ab").value_or("") == "tmax_ab");
  }

  SUBCASE("file-loaded registry resolves the §11 option renames")
  {
    CHECK(r.canonical_for("value_of_lost_load").value_or("")
          == "demand_fail_cost");
    CHECK(r.canonical_for("copper_plate").value_or("") == "use_single_bus");
  }
}

TEST_CASE("NamesRegistry — passthrough declarations")  // NOLINT
{
  // clang-format off
  const NamesRegistry r {std::string_view {R"json({
    "version": 1,
    "aliases": [
      {"class": "generator", "canonical": "pmax", "alt": "PotMax",
       "dialect": "plp"}
    ],
    "class_aliases": [
      {"class": "flow_right", "canonical": "target", "alt": "Caudal",
       "dialect": "plp"}
    ],
    "passthrough": [
      {"dialect": "plp", "class": "generator", "fields": ["uid", "name"]},
      {"dialect": "pandapower", "class": "gas_pipe", "fields": ["*"]}
    ]
  })json"}};
  // clang-format on

  SUBCASE("listed fields and wildcard classes pass through")
  {
    CHECK(r.is_passthrough("plp", "generator", "uid"));
    CHECK(r.is_passthrough("plp", "generator", "name"));
    CHECK_FALSE(r.is_passthrough("plp", "generator", "pmin"));
    CHECK(r.is_passthrough("pandapower", "gas_pipe", "fmax"));
    CHECK_FALSE(r.is_passthrough("pandapower", "gas_node", "pmax"));
    CHECK_FALSE(r.is_passthrough("plexos", "generator", "uid"));
  }

  SUBCASE("a pass-through rewrites nothing")
  {
    CHECK_FALSE(r.canonical_for("uid").has_value());
    CHECK_FALSE(r.alias_for("uid", "plp").has_value());
    CHECK(r.alias_for("pmax", "plp").value_or("") == "PotMax");
  }

  SUBCASE("dialects come from aliases and declarations")
  {
    CHECK(r.has_dialect("plp"));
    CHECK(r.has_dialect("pandapower"));
    CHECK_FALSE(r.has_dialect("plexos"));
    CHECK(r.dialects().size() == 2);
  }

  SUBCASE("class-scoped aliases are tracked per dialect")
  {
    CHECK(r.has_class_alias("plp", "flow_right", "target"));
    CHECK_FALSE(r.has_class_alias("plp", "flow", "target"));
    CHECK_FALSE(r.has_class_alias("sddp", "flow_right", "target"));
  }
}

TEST_CASE("NamesRegistry — malformed passthrough declarations")  // NOLINT
{
  const auto load = [](std::string_view rows)
  {
    const auto text = std::format(
        R"({{"version": 1, "aliases": [], "passthrough": [{}]}})", rows);
    return NamesRegistry {std::string_view {text}};
  };
  CHECK_NOTHROW(
      (void)load(R"({"dialect": "plp", "class": "bus", "fields": ["uid"]})"));
  // Declared twice.
  CHECK_THROWS_AS(
      (void)load(R"({"dialect": "plp", "class": "bus", "fields": ["uid"]},)"
                 R"({"dialect": "plp", "class": "bus", "fields": ["name"]})"),
      std::runtime_error);
  // Repeated field.
  CHECK_THROWS_AS((void)load(R"({"dialect": "plp", "class": "bus", )"
                             R"("fields": ["uid", "uid"]})"),
                  std::runtime_error);
  // Empty field list.
  CHECK_THROWS_AS(
      (void)load(R"({"dialect": "plp", "class": "bus", "fields": []})"),
      std::runtime_error);
  // Wildcard mixed with names.
  CHECK_THROWS_AS((void)load(R"({"dialect": "plp", "class": "bus", )"
                             R"("fields": ["*", "uid"]})"),
                  std::runtime_error);
  // Missing dialect.
  CHECK_THROWS_AS(
      (void)load(R"({"dialect": "", "class": "bus", "fields": ["uid"]})"),
      std::runtime_error);
}

TEST_CASE("naming dialect selection — unknown dialects are rejected")  // NOLINT
{
  SUBCASE("validator")
  {
    CHECK_FALSE(unknown_naming_dialect_error("").has_value());
    for (const auto dialect : NamesRegistry::instance().dialects()) {
      CAPTURE(dialect);
      CHECK_FALSE(unknown_naming_dialect_error(dialect).has_value());
    }
    const auto err = unknown_naming_dialect_error("plexo");
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("unknown naming dialect 'plexo'"));
    CHECK(err.value_or("").contains("plexos"));
  }

  const auto dir = test::unique_test_dir("naming_dialect_select");
  const auto write_case = [&dir](std::string_view dialect)
  {
    std::string json {kCanonicalPlanning};
    const std::string_view anchor {R"("demand_fail_cost": 1000)"};
    const auto pos = json.find(anchor);
    REQUIRE(pos != std::string::npos);
    json.insert(pos, std::format(R"("naming_dialect": "{}", )", dialect));
    std::string out_dir = (dir / "out").string();
    const std::string_view fmt_anchor {R"("output_format": "csv",)"};
    const auto fpos = json.find(fmt_anchor);
    REQUIRE(fpos != std::string::npos);
    json.insert(fpos + fmt_anchor.size(),
                std::format(R"( "output_directory": "{}",)", out_dir));
    const auto stem = dir / std::format("case_{}", dialect);
    std::ofstream(stem.string() + ".json") << json;
    return stem.string();
  };

  SUBCASE("--naming-dialect typo fails before the parse")
  {
    const auto r = gtopt_main(MainOptions {
        .planning_files = {write_case("plp")},
        .naming_dialect = std::string {"plexo"},
    });
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unknown naming dialect 'plexo'"));
  }

  SUBCASE("model_options.naming_dialect typo in the JSON fails")
  {
    const auto r =
        gtopt_main(MainOptions {.planning_files = {write_case("nope")}});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unknown naming dialect 'nope'"));
  }

  SUBCASE("a known dialect in the JSON still runs")
  {
    const auto r =
        gtopt_main(MainOptions {.planning_files = {write_case("plexos")}});
    CHECK(r.has_value());
  }
}
