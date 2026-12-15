// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_daw_int_range.cpp
 * @brief     Integer range of every JSON input path (daw audit D-16,
 *)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link 3.31 .. 3.38.1 does not range-check integer members:
 * `json_number<int>` wraps `4294967297` to 1 and `2147483648` to
 * INT_MIN, a `std::size_t` member wraps `18446744073709551617` to 1 and
 * takes `007` as 7, and a member parsed from cached bounds (written
 * before an earlier contract member) reads `1e2` as 632 and the quoted
 * `"4294967297"` as 1.  The strict JSON check (json_strict.hpp) rejects
 * all of them; these tests pin that the integer part of the check also
 * stays on under `--json-lenient`, where a wrapped `uid` would silently
 * collide with another element.  Also the `--set solver_options.<int>`
 * setters, which used `std::stoi` (`threads=1.5` set 1).
 */

#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/platform/process.hpp>

using namespace gtopt;

namespace
{

/// Parse a planning document; nullopt when it is rejected.
std::optional<Planning> int_range_try_parse(std::string_view doc)
{
  try {
    return parse_planning_json(doc);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool int_range_rejected(std::string_view doc)
{
  return !int_range_try_parse(doc).has_value();
}

/// Sets GTOPT_JSON_LENIENT for the scope (tests run single-threaded).
struct IntRangeLenientScope
{
  IntRangeLenientScope()
  {
    platform::set_env(std::string {k_json_lenient_env}, "1");
  }
  ~IntRangeLenientScope()
  {
    platform::unset_env(std::string {k_json_lenient_env});
  }
  IntRangeLenientScope(const IntRangeLenientScope&) = delete;
  IntRangeLenientScope(IntRangeLenientScope&&) = delete;
  IntRangeLenientScope& operator=(const IntRangeLenientScope&) = delete;
  IntRangeLenientScope& operator=(IntRangeLenientScope&&) = delete;
};

/// Two buses; the second one's uid is @p uid.  daw reads `4294967297` as
/// 1: two buses with uid 1.
std::string two_buses(std::string_view uid)
{
  return std::string {R"({"system": {"bus_array": [{"uid": 1, "name": "b1"},)"}
  + R"( {"uid": )" + std::string {uid} + R"(, "name": "b2"}]}})";
}

/// A stage whose `count_block` (`std::size_t`) is @p count.
std::string stage_count(std::string_view count)
{
  return std::string {
             R"({"simulation": {"stage_array": [{"uid": 1, "first_block": 0,)"}
  + R"( "count_block": )" + std::string {count} + "}]}}";
}

/// `output_round_decimals` (an `int`) written before `input_directory`,
/// which precedes it in the contract: daw parses it from cached bounds.
std::string cached_option(std::string_view value)
{
  return std::string {R"({"options": {"output_round_decimals": )"}
  + std::string {value} + R"(, "input_directory": "in"}})";
}

}  // namespace

TEST_CASE("daw D-16: strict check rejects integer wraps"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  REQUIRE_FALSE(json_lenient());

  SUBCASE("32-bit uid")
  {
    for (const std::string_view uid :
         {
             "4294967297",
             "4294967303",
             "2147483648",
             "-2147483649",
             "18446744073709551617",
             "99999999999999999999",
             "1e2",
             "1.0",
             "-01",
             "\"4294967297\"",
         })
    {
      CAPTURE(uid);
      CHECK(int_range_rejected(two_buses(uid)));
    }
    const auto ok = int_range_try_parse(two_buses("2147483647"));
    REQUIRE(ok.has_value());
    CHECK((ok && ok->system.bus_array.back().uid == Uid {2147483647}));
    CHECK_FALSE(int_range_rejected(two_buses("-2147483648")));
  }

  SUBCASE("64-bit unsigned count")
  {
    for (const std::string_view count :
         {
             "18446744073709551616",
             "18446744073709551617",
             "99999999999999999999",
             "007",
             "-0",
             "-1",
             "1e2",
         })
    {
      CAPTURE(count);
      CHECK(int_range_rejected(stage_count(count)));
    }
    const auto ok = int_range_try_parse(stage_count("18446744073709551615"));
    REQUIRE(ok.has_value());
    CHECK((ok
           && ok->simulation.stage_array.front().count_block
               == std::size_t {18446744073709551615ULL}));
  }

  SUBCASE("cached int member")
  {
    for (const std::string_view v :
         {
             "1e2",
             "1E2",
             "1.5",
             "4294967297",
             "\"4294967297\"",
             "\"12abc\"",
         })
    {
      CAPTURE(v);
      CHECK(int_range_rejected(cached_option(v)));
    }
    const auto ok = int_range_try_parse(cached_option("4"));
    REQUIRE(ok.has_value());
    CHECK((ok && ok->options.output_round_decimals.value_or(-1) == 4));
  }

  SUBCASE("message: path, value and type")
  {
    const auto err =
        validate_json_strict(two_buses("4294967297"), JsonStrictRoot::planning)
            .value_or("");
    CHECK(err.contains("system.bus_array[1].uid"));
    CHECK(err.contains("4294967297"));
    CHECK(err.contains("32-bit integer"));
    const auto neg =
        validate_json_strict(stage_count("-0"), JsonStrictRoot::planning)
            .value_or("");
    CHECK(neg.contains("unsigned 64-bit integer"));
  }
}

TEST_CASE("daw D-16: --json-lenient keeps the integer range check"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  const IntRangeLenientScope lenient;
  REQUIRE(json_lenient());

  SUBCASE("uid 4294967297 does not alias uid 1")
  {
    CHECK(int_range_rejected(two_buses("4294967297")));
    CHECK(int_range_rejected(two_buses("2147483648")));
    CHECK(int_range_rejected(two_buses("-2147483649")));
    CHECK(int_range_rejected(two_buses("18446744073709551617")));
    const auto err =
        validate_json_input(two_buses("4294967297"), JsonStrictRoot::planning)
            .value_or("");
    CHECK(err.contains("system.bus_array[1].uid"));
    CHECK(err.contains("integer range check"));
    const auto ok = int_range_try_parse(two_buses("2"));
    REQUIRE(ok.has_value());
    CHECK((ok && ok->system.bus_array.back().uid == Uid {2}));
  }

  SUBCASE("size_t count")
  {
    CHECK(int_range_rejected(stage_count("18446744073709551617")));
    CHECK(int_range_rejected(stage_count("007")));
    CHECK_FALSE(int_range_rejected(stage_count("3")));
  }

  SUBCASE("cached int: 1e2 is not 632, \"4294967297\" is not 1")
  {
    for (const std::string_view v :
         {
             "1e2",
             "1.5",
             "\"4294967297\"",
             "\"12abc\"",
         })
    {
      CAPTURE(v);
      CHECK(int_range_rejected(cached_option(v)));
    }
  }

  SUBCASE("other strict checks stay off")
  {
    // A duplicate name, a malformed escape and a `1.` real token are
    // daw's to judge; the walk goes on to the integer members after them.
    constexpr std::string_view noisy =
        R"({"options": {"annual_discount_rate": 1.,)"
        R"( "annual_discount_rate": 0.2, "output_directory": "a\qb"},)"
        R"( "system": {"bus_array": [{"uid": 1, "name": "b1"},)"
        R"( {"uid": 4294967297, "name": "b2"}]}})";
    const auto err =
        validate_json_integers(noisy, JsonStrictRoot::planning).value_or("");
    CHECK(err.contains("system.bus_array[1].uid"));
    constexpr std::string_view dup_only =
        R"({"options": {"annual_discount_rate": 0.1,)"
        R"( "annual_discount_rate": 0.2}})";
    CHECK_FALSE(
        validate_json_integers(dup_only, JsonStrictRoot::planning).has_value());
    CHECK_FALSE(int_range_rejected(dup_only));
    // A real member of the wrong JSON type is not an integer failure.
    CHECK_FALSE(validate_json_integers(
                    R"({"options": {"annual_discount_rate": "0.1"}})",
                    JsonStrictRoot::planning)
                    .has_value());
  }

  SUBCASE("user constraints and the syntax root")
  {
    const auto err = validate_json_input(R"([{"uid": 4294967297, "name": "c",)"
                                         R"( "expression": "x"}])",
                                         JsonStrictRoot::user_constraints)
                         .value_or("");
    CHECK(err.contains("integer range check"));
    CHECK_FALSE(
        validate_json_integers(R"({"uid": 4294967297})", JsonStrictRoot::syntax)
            .has_value());
  }

  SUBCASE("--set overlay")
  {
    auto planning = parse_planning_json(R"({"options": {}})");
    CHECK_FALSE(
        apply_set_options(planning, {"output_round_decimals=4294967297"}));
    CHECK_FALSE(planning.options.output_round_decimals.has_value());
    REQUIRE(apply_set_options(planning, {"output_round_decimals=3"}));
    CHECK(planning.options.output_round_decimals.value_or(-1) == 3);
  }
}

TEST_CASE("--set solver_options integers and reals parse whole"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  auto planning = parse_planning_json(R"({"options": {}})");
  const auto& so = planning.options.solver_options;

  // std::stoi / std::stod stopped at the first unused character.
  for (const std::string_view bad :
       {
           "solver_options.threads=1.5",
           "solver_options.threads=4e3",
           "solver_options.threads=4abc",
           "solver_options.threads=2147483648",
           "solver_options.threads=",
           "solver_options.log_level=1.0",
           "solver_options.max_fallbacks=-",
           "solver_options.algorithm=2.5",
           "solver_options.time_limit=60s",
           "solver_options.mip_gap=0.01%",
           "sddp_options.forward_solver_options.threads=8x",
       })
  {
    CAPTURE(bad);
    CHECK_FALSE(apply_set_options(planning, {std::string {bad}}));
  }
  CHECK(so.threads == 0);
  CHECK_FALSE(so.time_limit.has_value());

  REQUIRE(apply_set_options(planning,
                            {
                                "solver_options.threads=+4",
                                "solver_options.log_level=-1",
                                "solver_options.time_limit=1e3",
                                "solver_options.mip_gap=0.01",
                            }));
  CHECK(so.threads == 4);
  CHECK(so.log_level == -1);
  CHECK(so.time_limit.value_or(0.0) == doctest::Approx(1000.0));
  CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.01));
}
