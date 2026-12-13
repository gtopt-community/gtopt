// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_set_overlay_json.cpp
 * @brief     `--set` overlays are written by daw_json_link (escaping)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `apply_set_options` builds a `{"options": {...}}` overlay from the
 * dotted key and the value.  It used to concatenate the key into the JSON
 * text unescaped (a `"` in a key added members of the user's choice) and
 * quoted the string retry without escaping; an array index that
 * overflowed read as 0, and a huge one allocated one placeholder per
 * index..
 */

#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] Planning empty_planning()
{
  return parse_planning_json(R"({"options": {}})");
}

}  // namespace

TEST_CASE("--set string values keep quotes, backslashes, controls")  // NOLINT
{
  for (const std::string& value :
       {
           std::string {R"(a"b)"},
           std::string {R"(a\b)"},
           std::string {R"(\")"},
           std::string {"tab\there"},
           std::string {"line\nbreak"},
           std::string {"bell\x07"
                        "x\x1f"},
           std::string {"caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80"},
           std::string {R"(x","input_directory":"evil)"},
           std::string {R"(A)"},
           std::string {"007"},
           std::string {"1."},
           std::string {"+5"},
           std::string {"inf"},
           std::string {""},
       })
  {
    CAPTURE(value);
    auto planning = empty_planning();
    REQUIRE(apply_set_options(planning, {"output_directory=" + value}));
    CHECK(planning.options.output_directory.value_or("<unset>") == value);
    CHECK_FALSE(planning.options.input_directory.has_value());
  }
}

TEST_CASE("--set a number-looking value in a string member")  // NOLINT
{
  // A JSON number goes in bare; a string member then takes the retry,
  // which daw now quotes and escapes.
  auto planning = empty_planning();
  REQUIRE(apply_set_options(planning, {"output_directory=1e5"}));
  CHECK(planning.options.output_directory.value_or("") == "1e5");
  REQUIRE(apply_set_options(planning, {"output_directory=-12"}));
  CHECK(planning.options.output_directory.value_or("") == "-12");
}

TEST_CASE("--set keys are escaped, never spliced")  // NOLINT
{
  for (const std::string& key :
       {
           std::string {R"(output_directory":"x","input_directory)"},
           std::string {R"(output_directory\)"},
           std::string {"output_\x01directory"},
           std::string {"output_directory\n"},
           std::string {"output_directory\xc3\xa9"},
           std::string {R"(model_options"}, "x": {"y)"},
       })
  {
    CAPTURE(key);
    auto planning = empty_planning();
    // One member with that (unknown) name: refused, nothing else set.
    CHECK_FALSE(apply_set_options(planning, {key + "=evil"}));
    CHECK_FALSE(planning.options.output_directory.has_value());
    CHECK_FALSE(planning.options.input_directory.has_value());
  }
}

TEST_CASE("--set numbers and literals still go in bare")  // NOLINT
{
  auto planning = empty_planning();
  REQUIRE(apply_set_options(planning,
                            {
                                "annual_discount_rate=1e-3",
                                "output_round_decimals=3",
                                "model_options.use_kirchhoff=false",
                                "demand_fail_cost=-1",
                            }));
  CHECK(planning.options.annual_discount_rate.value_or(0.0)
        == doctest::Approx(1e-3));
  CHECK(planning.options.output_round_decimals.value_or(-1) == 3);
  CHECK_FALSE(planning.options.model_options.use_kirchhoff.value_or(true));
  CHECK(planning.options.model_options.demand_fail_cost.value_or(0.0)
        == doctest::Approx(-1.0));
  // Not a JSON number: a string, refused by a number member.
  for (const std::string_view bad : {"+5", "1.", ".5", "0x10", "inf", "1e"}) {
    CAPTURE(bad);
    CHECK_FALSE(apply_set_options(
        planning, {"annual_discount_rate=" + std::string {bad}}));
  }
  CHECK(planning.options.annual_discount_rate.value_or(0.0)
        == doctest::Approx(1e-3));
}

TEST_CASE("--set array indices: placeholders and the index limit")  // NOLINT
{
  auto planning = empty_planning();
  REQUIRE(apply_set_options(
      planning,
      {"cascade_options.level_array.2.sddp_options.max_iterations=15"}));
  const auto& levels = planning.options.cascade_options.level_array;
  REQUIRE(levels.size() == 3);
  CHECK(levels.back()
            .sddp_options.value_or(CascadeLevelMethod {})
            .max_iterations.value_or(-1)
        == 15);

  for (const std::string_view key :
       {
           "cascade_options.level_array.4097.sddp_options.max_iterations",
           "cascade_options.level_array.99999999999999999999.sddp_options"
           ".max_iterations",
       })
  {
    CAPTURE(key);
    auto p = empty_planning();
    CHECK_FALSE(apply_set_options(p, {std::string {key} + "=1"}));
    CHECK(p.options.cascade_options.level_array.empty());
  }
}
