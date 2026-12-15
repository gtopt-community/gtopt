// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_utf8.cpp
 * @brief     JSON diagnostics never cut a multibyte UTF-8 character
 *
 * The strict check quotes at most 40 bytes of an offending value, and
 * daw's error under --json-lenient the 50 bytes before the error
 * position: with Spanish names there ("Ñuble", "Concepción") both cut
 * inside a character before, so the message was not valid UTF-8.
 * (Invalid UTF-8 input itself is refused by validate_json_utf8,
 *, fix/json-invalid-utf8.)
 */

#include <filesystem>
#include <fstream>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/utf8_names.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace json_utf8_test  // unique outer namespace (unity-build safe)
{
namespace
{

/// Set GTOPT_JSON_LENIENT for the lifetime of the object.
struct LenientScope
{
  LenientScope()
  {
    (void)platform::set_env(std::string {k_json_lenient_env}, "1");
  }
  LenientScope(const LenientScope&) = delete;
  LenientScope(LenientScope&&) = delete;
  LenientScope& operator=(const LenientScope&) = delete;
  LenientScope& operator=(LenientScope&&) = delete;
  ~LenientScope()
  {
    (void)platform::unset_env(std::string {k_json_lenient_env});
  }
};

}  // namespace
}  // namespace json_utf8_test

using namespace json_utf8_test;

TEST_CASE("json utf8 - strict check excerpt never cuts a character")  // NOLINT
{
  // the excerpt of a wrongly typed value is capped at 40 bytes: a run of
  // 2-byte "Ñ" starting after the quote put the cut inside one
  for (const auto* pad : {"", "a"}) {
    CAPTURE(pad);
    std::string value = pad;
    for (int i = 0; i < 30; ++i) {
      value += "\u00d1";
    }
    const std::string text = R"({"system": {"bus_array": [{"uid": ")" + value
        + R"(", "name": "b"}]}})";
    const auto err = validate_json_strict(text, JsonStrictRoot::planning);
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("..."));
    CHECK_FALSE(find_invalid_utf8(err.value_or("")).has_value());
  }
}

TEST_CASE(
    "json utf8 - lenient parse error context never cuts a character")  // NOLINT
{
  // daw's error context is the 50 bytes before the error position: with
  // a run of "Ñ" there, one padding started it inside a character
  const auto dir = gtopt::test::unique_test_dir("json_utf8_ctx");
  for (const auto* pad : {"", "a", "aa"}) {
    CAPTURE(pad);
    // the padding goes AFTER the run: it shifts the window start
    // relative to the characters
    std::string name;
    for (int i = 0; i < 40; ++i) {
      name += "\u00d1";
    }
    name += pad;
    const auto path = (dir / "bad.json").string();
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      // a type error right after the name (bus_array is no number): daw
      // reports it, the strict check is off under GTOPT_JSON_LENIENT
      out << R"({"system": {"name": ")" << name << R"(", "bus_array": 7}})";
    }
    const LenientScope lenient;
    const auto r = parse_planning_files({path});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("near line: 1 col: "));
    CHECK_FALSE(find_invalid_utf8(r.error()).has_value());
  }
  std::filesystem::remove_all(dir);
}
