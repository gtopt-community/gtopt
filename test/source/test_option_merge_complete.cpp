// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_option_merge_complete.cpp
 * @brief     merge() / has_any() / covers() see every option field
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every option of a planning file passes through `merge()` of its struct
 * (each file is merged into a default `Planning`).  A field that `merge()`
 * does not list is accepted by the parser and then lost without a message:
 * `sddp_options.lp_debug_passes` was.
 *
 * The test does not list the fields.  It reads them from the JSON schema,
 * which is generated from the JSON contracts, and sets them one at a time:
 * a new option is covered as soon as it is in the JSON contract.
 */

#include <cstddef>
#include <exception>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_options.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/json_schema.hpp>
#include <gtopt/planning_options.hpp>

using namespace gtopt;

namespace
{

using gtopt::jcs::JsonNode;

/// The `$defs` of the full input schema.
[[nodiscard]] const JsonNode& omc_defs()
{
  static const JsonNode defs = []
  {
    const auto schema = jcs::parse(dump_json_schema());
    if (!schema) {
      return JsonNode {};
    }
    const auto* node = schema->find("$defs");
    return node != nullptr ? *node : JsonNode {};
  }();
  return defs;
}

/// The `properties` of a contract type (an empty object when unknown).
[[nodiscard]] const JsonNode& omc_properties(std::string_view type)
{
  static const auto none = JsonNode::make_object();
  const auto* def = omc_defs().find(type);
  const auto* props = def != nullptr ? def->find("properties") : nullptr;
  return props != nullptr ? *props : none;
}

/// The JSON type name of a schema node (the first one of a list).
[[nodiscard]] std::string omc_type(const JsonNode& schema)
{
  const auto* type = schema.find("type");
  if (type == nullptr) {
    return {};
  }
  if (type->is_array() && !type->items.empty()) {
    return type->items.front().text;
  }
  return type->text;
}

[[nodiscard]] JsonNode omc_object(std::string_view key, JsonNode value)
{
  auto obj = JsonNode::make_object();
  obj.members.push_back(jcs::JsonMember {
      .first = std::string {key},
      .second = std::move(value),
  });
  return obj;
}

/// A value of the schema node @p schema.  Strings take @p word (an enum
/// needs one of its names); @p alt selects the other boolean / number, for
/// the fields whose default is the first one.
// NOLINTNEXTLINE(misc-no-recursion): one level per nested schema node
[[nodiscard]] JsonNode omc_sample(const JsonNode& schema,
                                  const std::string& word,
                                  bool alt)
{
  if (const auto* ref = schema.find("$ref"); ref != nullptr) {
    // an object: its required members, else one (a scalar if it has any)
    constexpr std::string_view prefix {"#/$defs/"};
    const auto type = std::string_view {ref->text}.substr(prefix.size());
    const auto& props = omc_properties(type);
    auto obj = JsonNode::make_object();
    const auto add = [&](const jcs::JsonMember& prop)
    {
      obj.members.push_back(jcs::JsonMember {
          .first = prop.first,
          .second = omc_sample(prop.second, word, alt),
      });
    };
    const auto* def = omc_defs().find(type);
    const auto* required = def != nullptr ? def->find("required") : nullptr;
    if (required != nullptr) {
      for (const auto& name : required->items) {
        for (const auto& prop : props.members) {
          if (prop.first == name.text) {
            add(prop);
          }
        }
      }
    }
    if (obj.members.empty() && !props.members.empty()) {
      const jcs::JsonMember* chosen = &props.members.front();
      for (const auto& prop : props.members) {
        const auto kind = omc_type(prop.second);
        if (kind == "boolean" || kind == "integer" || kind == "number") {
          chosen = &prop;
          break;
        }
      }
      add(*chosen);
    }
    return obj;
  }
  if (const auto* one_of = schema.find("oneOf");
      one_of != nullptr && !one_of->items.empty())
  {
    return omc_sample(one_of->items.front(), word, alt);
  }
  const auto type = omc_type(schema);
  if (type == "boolean") {
    return JsonNode::make_bool(!alt);
  }
  if (type == "integer") {
    return JsonNode::make_int(alt ? 1 : 3);
  }
  if (type == "number") {
    JsonNode number;
    number.kind = JsonNode::Kind::number;
    number.text = alt ? "0.25" : "0.5";
    return number;
  }
  if (type == "array") {
    auto array = JsonNode::make_array();
    if (const auto* items = schema.find("items"); items != nullptr) {
      array.items.push_back(omc_sample(*items, word, alt));
    }
    return array;
  }
  if (type == "object") {  // a map: one entry
    const auto* value = schema.find("additionalProperties");
    return value != nullptr ? omc_object("a", omc_sample(*value, word, alt))
                            : JsonNode::make_object();
  }
  return JsonNode::make_string(word);
}

/// Append the names a `require_enum` message lists
/// ("... (expected: a, b, c)") to @p words.
void omc_add_enum_names(std::string_view message,
                        std::vector<std::string>& words)
{
  constexpr std::string_view marker {"(expected: "};
  const auto pos = message.find(marker);
  if (pos == std::string_view::npos) {
    return;
  }
  auto list = message.substr(pos + marker.size());
  list = list.substr(0, list.find(')'));
  while (!list.empty()) {
    const auto comma = list.find(", ");
    words.emplace_back(list.substr(0, comma));
    list = comma == std::string_view::npos ? std::string_view {}
                                           : list.substr(comma + 2);
  }
}

/// The options object @p object as a T.  `SolverOptions` goes through its
/// place in `PlanningOptions`: alone, its contract fills the omitted
/// fields with other defaults.
template<typename T>
[[nodiscard]] T omc_parse(const JsonNode& object)
{
  if constexpr (std::is_same_v<T, SolverOptions>) {
    auto text = jcs::write(omc_object("solver_options", object));
    return daw::json::from_json<PlanningOptions>(json_document(text),
                                                 StrictParsePolicy)
        .solver_options;
  } else {
    auto text = jcs::write(object);
    return daw::json::from_json<T>(json_document(text), StrictParsePolicy);
  }
}

template<typename T>
void omc_merge(T& base, const T& overlay)
{
  if constexpr (std::is_same_v<T, SolverOptions>) {
    base.merge_pass(overlay);  // merge() is documented to skip some fields
  } else {
    base.merge(T {overlay});
  }
}

/// Set each JSON field of T alone and check that merge() carries it into a
/// default T, that an unset overlay keeps it, and that has_any() and
/// covers() see it where T has them.
template<typename T>
void omc_check(std::string_view type)
{
  CAPTURE(type);
  const auto& props = omc_properties(type);
  REQUIRE_FALSE(props.members.empty());
  // an empty block, not T {}: SolverOptions has other defaults in JSON
  const auto unset = daw::json::to_json(omc_parse<T>(JsonNode::make_object()));

  for (const auto& prop : props.members) {
    const auto& key = prop.first;
    CAPTURE(key);
    // "x" for free text, "all" for output flags, then the enum's names
    std::vector<std::string> words {"x", "all"};
    bool done = false;
    for (std::size_t w = 0; w < words.size() && !done; ++w) {
      const auto word = words[w];  // `words` may grow below
      for (const bool alt : {false, true}) {
        const auto object = omc_object(key, omc_sample(prop.second, word, alt));
        T parsed;
        try {
          parsed = omc_parse<T>(object);
        } catch (const std::exception& ex) {
          if (w == 0 && !alt) {
            omc_add_enum_names(ex.what(), words);
          }
          continue;
        }
        const auto expected = daw::json::to_json(parsed);
        if (expected == unset) {
          continue;  // the value is the default: it shows nothing
        }
        done = true;

        T merged;
        omc_merge(merged, parsed);
        CHECK(daw::json::to_json(merged) == expected);
        omc_merge(merged, T {});
        CHECK(daw::json::to_json(merged) == expected);

        if constexpr (requires { parsed.has_any(); }) {
          CHECK(parsed.has_any());
        }
        if constexpr (requires { parsed.covers(parsed); }) {
          CHECK(parsed.covers(parsed));
          CHECK_FALSE(T {}.covers(parsed));
        }
        break;
      }
    }
    // No value makes the field differ from an unset one: give this test a
    // sample it accepts, or the field is not written back to JSON.
    CHECK(done);
  }
}

}  // namespace

TEST_CASE("option structs: merge() carries every JSON field")  // NOLINT
{
  SUBCASE("planning")
  {
    omc_check<PlanningOptions>("PlanningOptions");
  }
  SUBCASE("model, has_any() and covers()")
  {
    static_assert(requires(const ModelOptions& m) {
      m.has_any();
      m.covers(m);
    });
    omc_check<ModelOptions>("ModelOptions");
  }
  SUBCASE("sddp")
  {
    omc_check<SddpOptions>("SddpOptions");
  }
  SUBCASE("cascade")
  {
    omc_check<CascadeOptions>("CascadeOptions");
    omc_check<CascadeLevel>("CascadeLevel");
    omc_check<CascadeLevelMethod>("CascadeLevelMethod");
    omc_check<CascadeTransition>("CascadeTransition");
  }
  SUBCASE("monolithic")
  {
    omc_check<MonolithicOptions>("MonolithicOptions");
    omc_check<MipStartOptions>("MipStartOptions");
    omc_check<MipStartRelax>("MipStartRelax");
    omc_check<MipStartRound>("MipStartRound");
    omc_check<MipStartDomainRules>("MipStartDomainRules");
    omc_check<MipStartDive>("MipStartDive");
    omc_check<MipStartScipRepair>("MipStartScipRepair");
    omc_check<MipStartUnservedGuard>("MipStartUnservedGuard");
    omc_check<MipUnservedCheck>("MipUnservedCheck");
    omc_check<MipStartInject>("MipStartInject");
    omc_check<MipStartSkipProven>("MipStartSkipProven");
  }
  SUBCASE("solver and matrix")
  {
    omc_check<SolverOptions>("SolverOptions");
    omc_check<LpMatrixOptions>("LpMatrixOptions");
    omc_check<LpValidationOptions>("LpValidationOptions");
  }
  SUBCASE("the other groups")
  {
    omc_check<GasOptions>("GasOptions");
    omc_check<ReserveMarketOptions>("ReserveMarketOptions");
    omc_check<SanityOptions>("SanityOptions");
    omc_check<PamplLimits>("PamplLimits");
    omc_check<ResourceLimits>("ResourceLimits");
    omc_check<InputOptions>("InputOptions");
    omc_check<IntegrityOptions>("IntegrityOptions");
  }
}

TEST_CASE("sddp_options.lp_debug_passes survives the file merge")  // NOLINT
{
  SddpOptions base;
  SddpOptions file;
  file.lp_debug_passes = "backward";
  base.merge(std::move(file));
  CHECK(base.lp_debug_passes.value_or("") == "backward");
  base.merge(SddpOptions {});
  CHECK(base.lp_debug_passes.value_or("") == "backward");
}
