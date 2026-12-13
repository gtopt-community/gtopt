// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// `active` (OptActive = scalar | array | file schedule of IntBool) takes
// JSON booleans: `true` / `false` map to 1 / 0, as a scalar and as array
// elements (mixed with 0 / 1).  Strict parsing of everything else stays:
// `"active": "yes"` is refused with a clear message, `1.5` / `null`
// elements and the other fields keep their types.  The planning JSON
// gtopt re-emits writes the integers back.

#include <exception>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json_schema.hpp>
#include <gtopt/planning.hpp>

using namespace gtopt;

namespace
{

/// One-line planning document with `"active": <value>` on line l1.
[[nodiscard]] std::string tab_doc(std::string_view active)
{
  std::string doc = R"({
    "system": {
      "name": "active_bool",
      "bus_array": [{ "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" }],
      "line_array": [
        { "uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2",
          "tmax_ab": 100, "tmax_ba": 100, "active": )";
  doc += active;
  doc += R"( }
      ]
    }
  })";
  return doc;
}

[[nodiscard]] OptActive tab_active(std::string_view active)
{
  const auto planning = parse_planning_json(tab_doc(active));
  REQUIRE(planning.system.line_array.size() == 1);
  return planning.system.line_array.front().active;
}

/// The parsed `active` of l1; an unset field fails the test.
[[nodiscard]] Active tab_value(std::string_view active)
{
  const auto a = tab_active(active);
  REQUIRE(a.has_value());
  return a.value_or(Active {IntBool {-7}});
}

[[nodiscard]] std::string tab_error(std::string_view active)
{
  try {
    std::ignore = parse_planning_json(tab_doc(active));
  } catch (const std::exception& ex) {
    return ex.what();
  }
  return {};
}

}  // namespace

TEST_CASE("active accepts JSON booleans")  // NOLINT
{
  SUBCASE("scalar true / false / 0 / 1")
  {
    for (const auto& [text, want] :
         std::vector<std::pair<std::string, int>> {
             {"true", 1},
             {"false", 0},
             {"1", 1},
             {"0", 0},
         })
    {
      CAPTURE(text);
      const auto a = tab_value(text);
      REQUIRE(std::holds_alternative<IntBool>(a));
      CHECK(std::get<IntBool>(a) == want);
    }
  }

  SUBCASE("arrays: booleans, integers and mixed")
  {
    const auto check_array =
        [](std::string_view text, const std::vector<IntBool>& want)
    {
      CAPTURE(text);
      const auto a = tab_value(text);
      REQUIRE(std::holds_alternative<std::vector<IntBool>>(a));
      CHECK(std::get<std::vector<IntBool>>(a) == want);
    };
    check_array("[true, false]", {1, 0});
    check_array("[1, 0, 1]", {1, 0, 1});
    check_array("[0, true, 1, false]", {0, 1, 1, 0});
    check_array("[]", {});
  }

  SUBCASE("file schedule names still parse")
  {
    const auto a = tab_value(R"("line_active")");
    REQUIRE(std::holds_alternative<FileSched>(a));
    CHECK(std::get<FileSched>(a) == "line_active");
  }

  SUBCASE("unset stays unset")
  {
    const auto planning = parse_planning_json(R"({"system": {"name": "x",
      "line_array": [{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2}]}})");
    CHECK_FALSE(planning.system.line_array.front().active.has_value());
  }
}

TEST_CASE("active keeps strict parsing of non-boolean values")  // NOLINT
{
  SUBCASE("boolean words as strings are refused with a clear message")
  {
    for (const std::string_view word :
         {R"("yes")", R"("no")", R"("true")", R"("False")", R"("off")"})
    {
      CAPTURE(word);
      const auto err = tab_error(word);
      CHECK(err.contains("not a valid integer/boolean schedule value"));
      CHECK(err.contains("true / false or 1 / 0"));
    }
  }

  SUBCASE("non-integer numbers and other literals are refused")
  {
    for (const std::string_view bad :
         {
             "1.5",
             "[1, 1.5]",
             "[1, null]",
             R"([1, "yes"])",
             "[[true]]",
             "{}",
             "tru",
             "[true, fals]",
         })
    {
      CAPTURE(bad);
      CHECK_FALSE(tab_error(bad).empty());
    }
  }

  SUBCASE("the strict validator names the accepted types")
  {
    const auto err =
        validate_json_strict(tab_doc("[1, 2.5]"), JsonStrictRoot::planning);
    REQUIRE(err.has_value());
    const auto msg = err.value_or("");
    CHECK(msg.contains("integer"));
    CHECK(msg.contains("2.5"));
  }

  SUBCASE("an out-of-range integer literal is an error")
  {
    // 2^31 does not fit IntBool (int32): from_chars reports
    // result_out_of_range, the literal converter refuses it.
    for (const std::string_view bad :
         {"[2147483648]", "[1, -2147483649]", "[true, 99999999999]"})
    {
      CAPTURE(bad);
      CHECK_FALSE(tab_error(bad).empty());
      const auto err =
          validate_json_strict(tab_doc(bad), JsonStrictRoot::planning);
      REQUIRE(err.has_value());
      CHECK(err.value_or("").contains("out of range"));
    }
    // The int32 bounds themselves parse (any integer is kept, see
    // IntBoolLiteralConverter).
    const auto a = tab_value("[2147483647, -2147483648]");
    REQUIRE(std::holds_alternative<std::vector<IntBool>>(a));
    CHECK(std::get<std::vector<IntBool>>(a)
          == std::vector<IntBool> {2147483647, -2147483647 - 1});
  }

  SUBCASE("the strict validator accepts booleans and integers")
  {
    for (const std::string_view good :
         {"[true, 0]", "[0, true, 1, false]", "true", "1", "[]"})
    {
      CAPTURE(good);
      const auto err =
          validate_json_strict(tab_doc(good), JsonStrictRoot::planning);
      CHECK(err.value_or("") == "");  // prints the message on failure
    }
  }

  SUBCASE("booleans do not leak into other numeric fields")
  {
    auto doc = tab_doc("1");
    const auto pos = doc.find(R"("tmax_ab": 100)");
    REQUIRE(pos != std::string::npos);
    doc.replace(pos,
                std::string_view {R"("tmax_ab": 100)"}.size(),
                R"("tmax_ab": true)");
    bool threw = false;
    try {
      std::ignore = parse_planning_json(doc);
    } catch (const std::exception&) {
      threw = true;
    }
    CHECK(threw);
  }
}

TEST_CASE("active booleans round-trip as integers")  // NOLINT
{
  const auto planning = parse_planning_json(tab_doc("[true, false, 1]"));
  const auto text = planning_to_json_string(planning);
  CHECK(text.contains(R"("active":[1,0,1])"));
  // Other boolean options (use_kirchhoff, ...) legitimately serialize as
  // true/false; only the active field must stay integer.
  CHECK_FALSE(text.contains(R"("active":true)"));
  CHECK_FALSE(text.contains(R"("active":false)"));
  CHECK_FALSE(text.contains(R"("active":[true)"));
  CHECK_FALSE(text.contains(R"("active":[false)"));

  const auto again = parse_planning_json(text);
  const auto& a = again.system.line_array.front().active;
  REQUIRE(a.has_value());
  const auto av = a.value_or(Active {IntBool {-7}});
  REQUIRE(std::holds_alternative<std::vector<IntBool>>(av));
  CHECK(std::get<std::vector<IntBool>>(av) == std::vector<IntBool> {1, 0, 1});

  const auto scalar = parse_planning_json(tab_doc("false"));
  const auto stext = planning_to_json_string(scalar);
  CHECK(stext.contains(R"("active":0)"));
  const auto again2 = parse_planning_json(stext);
  CHECK(std::get<IntBool>(
            again2.system.line_array.front().active.value_or(IntBool {1}))
        == 0);
}

TEST_CASE("active: the JSON schema allows integer or boolean")  // NOLINT
{
  // The array elements of an IntBool schedule are a custom literal: the
  // schema emitter renders it as ["integer", "boolean"], and the scalar
  // alternatives keep "integer" and "boolean".
  const auto schema = dump_json_schema();
  REQUIRE_FALSE(schema.empty());
  CHECK(schema.contains(
      R"({"type": "array", "items": {"type": ["integer", "boolean"]}})"));
  CHECK(schema.contains(R"({"type": "boolean"})"));
}
