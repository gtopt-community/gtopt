// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_daw_known_bounds.cpp
 * @brief     Regression: a string member holding a non-string value must
 *            not make daw_json_link scan past the value (StrictParsePolicy,
 *            json_parse_policy.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <exception>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>

using namespace gtopt;

namespace
{

/// Parse @p doc; on success return the parsed `output_directory`, on a
/// parse error return "<error>".
std::string output_directory_of(std::string_view doc)
{
  try {
    const auto planning = parse_planning_json(doc);
    return planning.options.output_directory.value_or("<unset>");
  } catch (const std::exception&) {
    return "<error>";
  }
}

}  // namespace

TEST_CASE("daw known-bounds string scan stays inside the value"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // A string option holding a number, parsed from its cached bounds (a
  // member declared ahead of it is searched first).  With daw's
  // compile-time scanner the parse looked on for a closing quote: past the
  // number into the next member ("8760,"), or off the end of the buffer.
  SUBCASE("followed by another member")
  {
    const auto dir = output_directory_of(
        R"({"options": {"output_directory": 8760, "input_directory": "in"}})");
    CHECK(dir.find(',') == std::string::npos);
    CHECK(dir.find('"') == std::string::npos);
    CHECK((dir == "8760" || dir == "<error>"));
  }
  SUBCASE("last member of the document")
  {
    const auto dir =
        output_directory_of(R"({"options": {"output_directory": 8760}})");
    CHECK((dir == "8760" || dir == "<error>"));
  }
  SUBCASE("truncated right after the value")
  {
    // Must fail cleanly (no read past the end; ASan builds and the fuzz
    // corpus replay check the memory side).
    CHECK(output_directory_of(R"({"options": {"output_directory": 8760)")
          == "<error>");
  }
  SUBCASE("real strings are unchanged")
  {
    CHECK(
        output_directory_of(
            R"({"options": {"output_directory": "a\"b", "input_directory": "in"}})")
        == "a\"b");
    CHECK(output_directory_of(R"({"options": {"output_directory": "x\ny"}})")
          == "x\ny");
  }
}
