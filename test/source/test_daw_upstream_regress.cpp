// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_daw_upstream_regress.cpp
 * @brief     Permanent regression suite for every daw_json_link defect
 *            found by the gtopt audits (D-01 .. D-16) and reported
 *            upstream (beached/daw_json_link)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Run the whole suite with `gtoptTests -ts=daw_regression`.
 *
 * Two kinds of checks:
 *
 * 1. **Mitigation** (gtopt side, must always pass): the input that
 *    triggers the daw defect is rejected or handled by gtopt.  These live
 *    in the files below and carry the `daw_regression` suite too:
 *
 * | Audit | Upstream | Mitigation test (file) |
 * |-------|----------|-----------------------------------------------------------|
 * | D-01  | --       | "daw audit D-01*" (test_daw_audit_regress.cpp) | | D-02
 * | #509     | "daw audit D-02*" (test_daw_audit_regress.cpp)            | |
 * D-03  | #510     | "daw audit D-03*", "daw D-16*" (test_daw_int_range.cpp) |
 * | D-04  | #511     | "daw audit D-04*" | | D-05/6| #511     | "daw audit
 * D-05/D-06*"                                    | | D-07  | (#686)   | "daw
 * audit D-07*"                                         | | D-08  | #511     |
 * "daw audit D-08*"                                         | | D-09  | #512 |
 * "daw audit D-09*", "validate_json_syntax*",               | |       | |
 * "json_value readers*" (test_json_value_syntax.cpp)        | | D-10  | -- |
 * "daw audit D-10*" (policy MustVerifyEndOfDataIsValid)     | | D-11  | -- |
 * "daw audit D-11*"                                         | | D-12  | -- |
 * "daw audit D-12*" (gtopt contract)                        | | D-13  | -- |
 * "daw audit D-13*" (json_document() sentinel newline)      | | D-14  | #513 |
 * "daw regression #513*" (this file; 3.36+ only)            | | D-15  |
 * #474/#514| "JSON reals parse exactly*" (test_json_real_parse_exact)  | | D-16
 * | #510     | "daw D-16*" (test_daw_int_range.cpp)                      | | --
 * | #507     | "daw regression #507*" (this file)                        | | --
 * | #508     | "daw known-bounds*" (test_daw_known_bounds.cpp)           |
 *
 * 2. **Upstream canaries** (this file): the RAW daw behaviour at the
 *    pinned version (3.31.0), under gtopt's own StrictParsePolicy and
 *    json_document() input, with no gtopt check in between.  They pin
 *    today's wrong values.  When daw is bumped and a defect is fixed, the
 *    canary fails with a message naming the upstream issue: review the
 *    gtopt mitigation (keep it unless the fix is in every version we
 *    allow), then update the canary to the fixed behaviour.  Memory
 *    defects (D-01, D-02/#509, D-13, #507, #508) have no raw canary: the
 *    raw call is undefined behaviour; ASan / the fuzz corpus cover them.
 */

#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>

using namespace gtopt;

// The probe types live in a named namespace: gtoptTests is a unity build,
// and bare anonymous-namespace names would clash with other test files.
namespace daw_upstream_regress
{
namespace
{

// Member `a` follows `z` in the contract.  A document that writes `a`
// first makes daw cache `a` while it searches for `z`, then parse `a`
// from its known bounds (the path that skips the type checks).
struct IntProbe
{
  int z {};
  int a {};
};
struct U64Probe
{
  int z {};
  std::uint64_t a {};
};
struct BoolProbe
{
  int z {};
  bool a {};
};
struct RealProbe
{
  int z {};
  double a {};
};
struct StrProbe
{
  int z {};
  std::string a;
};

enum class Order : unsigned char
{
  in_order,  ///< `{"z":0,"a":X}`: `a` parsed in contract order
  cached,  ///< `{"a":X,"z":0}`: `a` parsed from cached (known) bounds
};

/// Raw daw parse of member `a` holding @p literal; nullopt when daw throws.
template<class Probe>
auto raw_parse(std::string_view literal, Order order)
    -> std::optional<decltype(Probe {}.a)>
{
  std::string text = order == Order::cached
      ? std::string {R"({"a":)"} + std::string {literal} + R"(,"z":0})"
      : std::string {R"({"z":0,"a":)"} + std::string {literal} + "}";
  try {
    return daw::json::from_json<Probe>(json_document(text), StrictParsePolicy)
        .a;
  } catch (const daw::json::json_exception&) {
    return std::nullopt;
  }
}

constexpr std::array both_orders {
    Order::in_order,
    Order::cached,
};

/// Planning parse through gtopt; true when gtopt rejects @p doc.
bool gtopt_rejects(std::string_view doc)
{
  try {
    [[maybe_unused]] const auto p = parse_planning_json(doc);
    return false;
  } catch (const std::exception&) {
    return true;
  }
}

}  // namespace
}  // namespace daw_upstream_regress

namespace daw::json
{
template<>
struct json_data_contract<daw_upstream_regress::IntProbe>
{
  using type = json_member_list<json_number<"z", int>, json_number<"a", int>>;
};
template<>
struct json_data_contract<daw_upstream_regress::U64Probe>
{
  using type =
      json_member_list<json_number<"z", int>, json_number<"a", std::uint64_t>>;
};
template<>
struct json_data_contract<daw_upstream_regress::BoolProbe>
{
  using type = json_member_list<json_number<"z", int>, json_bool<"a">>;
};
template<>
struct json_data_contract<daw_upstream_regress::RealProbe>
{
  using type =
      json_member_list<json_number<"z", int>, json_number<"a", double>>;
};
template<>
struct json_data_contract<daw_upstream_regress::StrProbe>
{
  using type = json_member_list<json_number<"z", int>, json_string<"a">>;
};
}  // namespace daw::json

using daw_upstream_regress::BoolProbe;
using daw_upstream_regress::both_orders;
using daw_upstream_regress::gtopt_rejects;
using daw_upstream_regress::IntProbe;
using daw_upstream_regress::Order;
using daw_upstream_regress::raw_parse;
using daw_upstream_regress::RealProbe;
using daw_upstream_regress::StrProbe;
using daw_upstream_regress::U64Probe;

// ---- sanity: valid input parses exactly in both orders -------------------

TEST_CASE("daw regression: valid values parse in both member orders"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  for (const auto order : both_orders) {
    CHECK(raw_parse<IntProbe>("2147483647", order).value_or(0) == 2147483647);
    CHECK(raw_parse<IntProbe>("-2147483648", order).value_or(0)
          == std::numeric_limits<int>::min());
    CHECK(raw_parse<U64Probe>("18446744073709551615", order).value_or(0)
          == std::numeric_limits<std::uint64_t>::max());
    CHECK(raw_parse<BoolProbe>("true", order).value_or(false));
    CHECK(raw_parse<RealProbe>("2.5", order).value_or(0.0) == 2.5);
    CHECK(raw_parse<StrProbe>(R"("ab")", order).value_or("") == "ab");
  }
}

// ---- upstream canaries (raw daw at the pin) --------------------------------

TEST_CASE("daw regression #510 (D-03/D-16): integer members wrap"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  constexpr std::string_view fixed =
      "daw no longer wraps this integer (upstream #510 fixed in the pinned "
      "version?): keep the gtopt integer range check (validate_json_integers, "
      "'daw D-16*') and update this canary";
  for (const auto order : both_orders) {
    CHECK_MESSAGE(raw_parse<IntProbe>("2147483648", order).value_or(0)
                      == std::numeric_limits<int>::min(),
                  fixed);
    CHECK_MESSAGE(raw_parse<IntProbe>("-2147483649", order).value_or(0)
                      == std::numeric_limits<int>::max(),
                  fixed);
    CHECK_MESSAGE(raw_parse<IntProbe>("4294967297", order).value_or(0) == 1,
                  fixed);
    CHECK_MESSAGE(
        raw_parse<IntProbe>("18446744073709551617", order).value_or(0) == 1,
        fixed);
    CHECK_MESSAGE(
        raw_parse<U64Probe>("18446744073709551617", order).value_or(0) == 1,
        fixed);
    CHECK_MESSAGE(raw_parse<U64Probe>("99999999999999999999", order).value_or(0)
                      == 7766279631452241919ULL,
                  fixed);
    // RFC 8259 forbids leading zeros; daw takes them.
    CHECK_MESSAGE(raw_parse<U64Probe>("007", order).value_or(0) == 7, fixed);
    CHECK_MESSAGE(raw_parse<IntProbe>("-01", order).value_or(0) == -1, fixed);
  }
  // The gtopt side rejects every one of them (see 'daw D-16*').
  CHECK(gtopt_rejects(R"({"system": {"bus_array": [{"uid": 4294967297,)"
                      R"( "name": "b1"}]}})"));
}

TEST_CASE(
    "daw regression #511 (D-04): cached int skips the type check"  // NOLINT
    * doctest::test_suite("daw_regression"))
{
  constexpr std::string_view fixed =
      "daw now type-checks a cached integer (upstream #511 fixed in the pinned "
      "version?): keep the strict JSON check ('daw audit D-04*') and update "
      "this canary";
  // In contract order daw refuses them ...
  CHECK_FALSE(raw_parse<IntProbe>("1e2", Order::in_order).has_value());
  CHECK_FALSE(raw_parse<IntProbe>("1.5", Order::in_order).has_value());
  CHECK_FALSE(raw_parse<IntProbe>(R"("12abc")", Order::in_order).has_value());
  // ... from cached bounds it returns garbage.
  CHECK_MESSAGE(raw_parse<IntProbe>("1e2", Order::cached).value_or(0) == 632,
                fixed);
  CHECK_MESSAGE(raw_parse<IntProbe>("1.5", Order::cached).value_or(0) == 85,
                fixed);
  CHECK_MESSAGE(
      raw_parse<IntProbe>(R"("12abc")", Order::cached).value_or(0) == 17451,
      fixed);
  CHECK_MESSAGE(
      raw_parse<IntProbe>(R"("4294967297")", Order::cached).value_or(0) == 1,
      fixed);
}

TEST_CASE(  // NOLINT
    "daw regression #511 (D-05/D-06/D-08): cached bool, real and string skip "
    "the type check"
    * doctest::test_suite("daw_regression"))
{
  constexpr std::string_view fixed =
      "daw now type-checks this cached member (upstream #511 fixed in the "
      "pinned version?): keep the strict JSON check ('daw audit D-05/D-06*', "
      "'daw audit D-08*') and update this canary";
  // bool: a quoted "t..." / "f..." reads as true / false.
  CHECK_FALSE(raw_parse<BoolProbe>(R"("tx")", Order::in_order).has_value());
  CHECK_MESSAGE(raw_parse<BoolProbe>(R"("tx")", Order::cached).value_or(false),
                fixed);
  CHECK_MESSAGE(raw_parse<BoolProbe>(R"("fx")", Order::cached).has_value(),
                fixed);
  CHECK_MESSAGE(
      raw_parse<BoolProbe>(R"("true")", Order::cached).value_or(false), fixed);
  // real: a quoted number or "-Infinity" is taken.
  CHECK_FALSE(raw_parse<RealProbe>(R"("8760")", Order::in_order).has_value());
  CHECK_MESSAGE(
      raw_parse<RealProbe>(R"("8760")", Order::cached).value_or(0.0) == 8760.0,
      fixed);
  const auto ninf = raw_parse<RealProbe>(R"("-Infinity")", Order::cached);
  CHECK_MESSAGE((ninf && std::isinf(*ninf) && *ninf < 0.0), fixed);
  // string: any value's text is taken as the string.
  CHECK_FALSE(raw_parse<StrProbe>("[1,2]", Order::in_order).has_value());
  CHECK_MESSAGE(
      raw_parse<StrProbe>("[1,2]", Order::cached).value_or("") == "[1,2]",
      fixed);
  CHECK_MESSAGE(
      raw_parse<StrProbe>("true", Order::cached).value_or("") == "true", fixed);
  CHECK_MESSAGE(
      raw_parse<StrProbe>("8760", Order::cached).value_or("") == "8760", fixed);
  CHECK_MESSAGE(
      raw_parse<StrProbe>(R"({"a":1})", Order::cached).value_or("") == "{",
      fixed);
}

TEST_CASE(
    "daw regression #512 (D-09): lenient number and escape tokens"  // NOLINT
    * doctest::test_suite("daw_regression"))
{
  constexpr std::string_view fixed =
      "daw now refuses this token (upstream #512 fixed in the pinned "
      "version?): keep the strict JSON check and validate_json_syntax ('daw "
      "audit D-09*', 'validate_json_syntax*') and update this canary";
  for (const auto order : both_orders) {
    CHECK_MESSAGE(raw_parse<IntProbe>("-", order).value_or(1) == 0, fixed);
    const auto minus = raw_parse<RealProbe>("-", order);
    CHECK_MESSAGE((minus && *minus == 0.0), fixed);
    CHECK_MESSAGE(raw_parse<RealProbe>("1.", order).value_or(0.0) == 1.0,
                  fixed);
    // Non-hex \u digits, a lone low surrogate and \u0000 are accepted.
    CHECK_MESSAGE(raw_parse<StrProbe>(R"("\u12G4")", order).has_value(), fixed);
    CHECK_MESSAGE(raw_parse<StrProbe>(R"("\udc00")", order).has_value(), fixed);
    CHECK_MESSAGE(raw_parse<StrProbe>(R"("\u0000")", order).has_value(), fixed);
  }
  CHECK(gtopt_rejects(R"({"options": {"annual_discount_rate": -}})"));
  CHECK(gtopt_rejects(R"({"options": {"output_directory": "\u12G4"}})"));
}

TEST_CASE(
    "daw regression D-07: IEEE754Precise maps underflow to infinity"  // NOLINT
    * doctest::test_suite("daw_regression"))
{
  constexpr std::string_view fixed =
      "daw no longer maps 1e-400 to infinity (D-07 fixed in the pinned "
      "version, as in 3.36+?): keep the gtopt number range check ('daw audit "
      "D-07*') and update this canary";
  for (const auto order : both_orders) {
    const auto under = raw_parse<RealProbe>("1e-400", order);
    CHECK_MESSAGE((under && std::isinf(*under)), fixed);
  }
  CHECK(gtopt_rejects(R"({"options": {"annual_discount_rate": 1e-400}})"));
}

TEST_CASE(  // NOLINT
    "daw regression #474/#514 (D-15) and #513 (D-14): reals exact at the pin"
    * doctest::test_suite("daw_regression"))
{
  // 3.31.0 parses long significands and quoted cached reals as above;
  // 3.36+ mis-parses them (#513, #514): a bump must keep these exact.
  constexpr std::string_view regressed =
      "real parsed inexactly: a daw bump brought back #474/#514 (D-15); stay "
      "on 3.31.0 or fix the bump ('JSON reals parse exactly*')";
  for (const auto order : both_orders) {
    CHECK_MESSAGE(
        raw_parse<RealProbe>("0.00089999999999999998", order).value_or(0.0)
            == 0.00089999999999999998,
        regressed);
    CHECK_MESSAGE(
        raw_parse<RealProbe>("0.050000000000000003", order).value_or(0.0)
            == 0.050000000000000003,
        regressed);
    CHECK_MESSAGE(raw_parse<RealProbe>("123456789012345678901234567890", order)
                          .value_or(0.0)
                      == 123456789012345678901234567890.0,
                  regressed);
  }
  // #513: a quoted number in a cached real is garbage on 3.36 .. 3.38.1.
  // At the pin it reads 8760 (the #511 type-check gap); once #511 is fixed
  // daw rejects it.  Anything else is the #513 garbage.
  const auto quoted = raw_parse<RealProbe>(R"("8760")", Order::cached);
  CHECK_MESSAGE((!quoted || *quoted == 8760.0),
                "cached quoted real parsed to garbage: a daw bump brought back "
                "#513 (D-14)");
  CHECK(gtopt_rejects(R"({"options": {"annual_discount_rate": "0.1",)"
                      R"( "input_directory": "in"}})"));
}

// ---- mitigations with no other home ----------------------------------------

TEST_CASE(  // NOLINT
    "daw regression #507: parse errors in the first 50 bytes are reported "
    "inside the document"
    * doctest::test_suite("daw_regression"))
{
  // daw's to_formatted_string started its context window one byte before
  // the document for an error in its first 50 bytes; gtopt renders the
  // message itself (format_json_error).  Exact-size heap buffers, so ASan
  // flags any read outside them.
  for (const std::string_view doc :
       {
           std::string_view {"{ this is not valid JSON }"},
           std::string_view {"x"},
           std::string_view {"{"},
           std::string_view {R"({"options": [)"},
       })
  {
    const std::vector<char> exact(doc.begin(), doc.end());
    const std::string_view view {exact.data(), exact.size()};
    std::string message;
    try {
      [[maybe_unused]] const auto p = parse_planning_json(view);
    } catch (const std::exception& e) {
      message = e.what();
    }
    CHECK_FALSE(message.empty());
  }
}
