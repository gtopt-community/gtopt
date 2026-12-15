// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_daw_utf8.cpp
 * @brief     Raw invalid UTF-8 in JSON input is refused at load time
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link 3.31 copies the raw bytes of a JSON string into the
 * parsed `std::string` without a UTF-8 check, and its writer decodes them
 * with an unchecked UTF-8 iterator: a name that ends in a truncated
 * sequence (`"...\xE2"`) makes `to_json` read past the end of the string
 * buffer (ASan heap-buffer-overflow in `daw::utf8::unchecked::next`), and
 * a lead byte followed by ASCII swallows that ASCII.  Every name and file
 * reference of a planning file reaches that writer (`--json-file`, the
 * pre-solve snapshot), so `validate_json_utf8` refuses invalid UTF-8 in
 * every JSON loader, also under `--json-lenient`.  `\u` escapes stay
 * accepted (they are ASCII text).
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/unit_registry.hpp>
#include <gtopt/units.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// A planning document whose system name holds @p raw (raw bytes).
std::string utf8_system_named(std::string_view raw)
{
  return std::string {R"({"system": {"name": ")"} + std::string {raw}
  + R"("}})";
}

/// The parse error of @p doc, or nullopt when it parses.
std::optional<std::string> utf8_parse_error(std::string_view doc)
{
  try {
    (void)parse_planning_json(doc);
  } catch (const std::exception& ex) {
    return std::string {ex.what()};
  }
  return std::nullopt;
}

/// Sets GTOPT_JSON_LENIENT for the scope (tests run single-threaded).
struct Utf8LenientScope
{
  Utf8LenientScope()
  {
    platform::set_env(std::string {k_json_lenient_env}, "1");
  }
  ~Utf8LenientScope() { platform::unset_env(std::string {k_json_lenient_env}); }
  Utf8LenientScope(const Utf8LenientScope&) = delete;
  Utf8LenientScope(Utf8LenientScope&&) = delete;
  Utf8LenientScope& operator=(const Utf8LenientScope&) = delete;
  Utf8LenientScope& operator=(Utf8LenientScope&&) = delete;
};

/// Minimal json_data_contract for the raw-daw canary below.
struct Utf8Canary
{
  std::string name;
};

}  // namespace

namespace daw::json
{
template<>
struct json_data_contract<Utf8Canary>
{
  using type = json_member_list<json_string<"name">>;
};
}  // namespace daw::json

TEST_CASE("validate_json_utf8 finds the first invalid byte"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  SUBCASE("valid text")
  {
    CHECK_FALSE(validate_json_utf8(R"({"a": "plain ascii"})"));
    // U+00F1, U+20AC, U+1F600 as raw UTF-8
    CHECK_FALSE(
        validate_json_utf8("{\"a\": \"\xC3\xB1 \xE2\x82\xAC "
                           "\xF0\x9F\x98\x80\"}"));
    // escapes are ASCII: not this check's business
    CHECK_FALSE(validate_json_utf8(R"({"a": "ñ \ud800"})"));
    CHECK_FALSE(validate_json_utf8(""));
  }

  SUBCASE("truncated sequence at the end of a string")
  {
    const std::string doc = utf8_system_named("ab\xE2");
    const auto err = validate_json_utf8(doc);
    REQUIRE(err.has_value());
    const auto at = doc.find('\xE2');
    CHECK(err.value_or("").contains(std::format("byte offset {}", at)));
    CHECK(err.value_or("").contains("invalid UTF-8 byte 0xe2"));
    CHECK(err.value_or("").contains("line 1, column"));
  }

  SUBCASE("each malformed class")
  {
    for (const std::string_view bad :
         {
             std::string_view {"\x80"},  // stray continuation
             std::string_view {"\xC3"},  // truncated 2-byte
             std::string_view {"\xC3"
                               "a"},  // lead + ASCII
             std::string_view {"\xC0\x80"},  // overlong NUL
             std::string_view {"\xE0\x80\x80"},  // overlong 3-byte
             std::string_view {"\xED\xA0\x80"},  // encoded surrogate
             std::string_view {"\xF4\x90\x80\x80"},  // above U+10FFFF
             std::string_view {"\xFF"},  // never valid
             std::string_view {"\xF0\x9F\x98"},  // truncated 4-byte
         })
    {
      CAPTURE(bad);
      CHECK(validate_json_utf8(utf8_system_named(bad)).has_value());
    }
  }

  SUBCASE("line and column of a later line")
  {
    const std::string doc = "{\n  \"system\": {\"name\": \"x\xFF\"}}";
    CHECK(validate_json_utf8(doc).value_or("").contains("line 2, column 24"));
  }

  SUBCASE("redacted: position only")
  {
    const auto err =
        validate_json_utf8(utf8_system_named("\xFF"), /*redact=*/true);
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("byte offset"));
    CHECK_FALSE(err.value_or("").contains("0xff"));
  }
}

TEST_CASE("planning JSON with invalid UTF-8 is refused"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  SUBCASE("parse_planning_json, strict")
  {
    const auto err = utf8_parse_error(utf8_system_named("ab\xE2"));
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("invalid UTF-8"));
    CHECK(err.value_or("").contains("byte offset"));
  }

  SUBCASE("parse_planning_json, --json-lenient keeps the check")
  {
    const Utf8LenientScope lenient;
    const auto err = utf8_parse_error(utf8_system_named("ab\xE2"));
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("invalid UTF-8"));
    // validate_json_input (the --set overlays, user constraint files)
    const auto input_err = validate_json_input(utf8_system_named("ab\xE2"),
                                               JsonStrictRoot::planning);
    CHECK(input_err.value_or("").contains("stays on under --json-lenient"));
  }

  SUBCASE("a # comment must be UTF-8 too")
  {
    CHECK(utf8_parse_error("# caf\xE9\n{}").has_value());
  }

  SUBCASE("escapes and valid UTF-8 are accepted and round-trip")
  {
    const auto plan =
        parse_planning_json(utf8_system_named("Central \xC3\x91uble"));
    CHECK(plan.system.name == "Central \xC3\x91uble");
    CHECK(planning_to_json_string(plan).contains("Central \xC3\x91uble"));

    const auto esc = parse_planning_json(utf8_system_named(R"(Ñuble)"));
    CHECK(esc.system.name == "\xC3\x91uble");
  }

  SUBCASE("parse_planning_files names the file and the byte offset")
  {
    const auto dir = test::unique_test_dir("utf8_planning");
    const auto file = dir / "bad_utf8.json";
    const std::string doc = utf8_system_named("ieee_4b_\xE2");
    {
      std::ofstream out {file, std::ios::binary};
      out << doc;
    }
    const auto res = parse_planning_files({file.string()});
    REQUIRE_FALSE(res.has_value());
    const auto msg = res.has_value() ? std::string {} : res.error();
    CHECK(msg.contains("bad_utf8.json"));
    CHECK(msg.contains(std::format("byte offset {}", doc.find('\xE2'))));
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE("other JSON readers refuse invalid UTF-8"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  SUBCASE("user constraint files (check_json_strict)")
  {
    CHECK_THROWS_AS(check_json_strict(R"([{"uid": 1, "name": "uc)"
                                      "\xE2"
                                      R"(", "expression": "x"}])",
                                      JsonStrictRoot::user_constraints,
                                      "uc.json"),
                    std::invalid_argument);
  }

  SUBCASE("--set refuses invalid UTF-8 before serialising it")
  {
    // to_json_value() runs daw's writer on the raw argument: a truncated
    // sequence at the end over-read the argv copy before this check.
    Planning planning;
    CHECK_FALSE(apply_set_options(
        planning, {"output_directory=out_dir_long_enough_\xE2"}));
    CHECK_FALSE(planning.options.output_directory.has_value());
    CHECK(apply_set_options(planning, {"output_directory=sal\xC3\xB1"}));
    CHECK(planning.options.output_directory.value_or("") == "sal\xC3\xB1");
  }

  SUBCASE("json_value readers (validate_json_syntax)")
  {
    CHECK(validate_json_syntax("{\"k\": \"v\xC3\"}").has_value());
    CHECK_FALSE(validate_json_syntax("{\"k\": \"v\xC3\xB1\"}").has_value());
  }

  SUBCASE("cascade progress (validate_json_strict)")
  {
    CHECK(validate_json_strict("{\"k\": \"\xFF\"}",
                               JsonStrictRoot::cascade_progress)
              .has_value());
  }

  SUBCASE("registries")
  {
    const std::string_view bad = "{\"version\": 1, \"x\": \"\xE2\"}";
    CHECK_THROWS_WITH_AS(NamesRegistry {bad},
                         doctest::Contains("invalid UTF-8"),
                         std::runtime_error);
    CHECK_THROWS_WITH_AS(UnitRegistry {bad},
                         doctest::Contains("invalid UTF-8"),
                         std::runtime_error);
    CHECK_THROWS_WITH_AS(units::UnitCatalog {bad},
                         doctest::Contains("invalid UTF-8"),
                         std::runtime_error);
  }
}

// Canary on the RAW daw behaviour at the pin (no gtopt check): the parse
// keeps invalid UTF-8 bytes.  When a daw bump makes this fail, the parse
// validates UTF-8 itself; keep validate_json_utf8 anyway (the writer's
// unchecked iterator is the actual over-read) and update the canary.
TEST_CASE("daw canary: parse keeps raw invalid UTF-8"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  std::string doc = "{\"name\": \"abc\xE2\"}";
  const auto parsed =
      daw::json::from_json<Utf8Canary>(json_document(doc), StrictParsePolicy);
  CHECK(parsed.name == "abc\xE2");
}
