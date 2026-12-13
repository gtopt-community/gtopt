// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_daw_audit_regress.cpp
 * @brief     Regressions from the daw_json_link audit of 2026-11-29
 *            (internal audit, findings D-01 .. D-13)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every finding is mitigated on the gtopt side: memory findings by
 * json_document() / the policies (the memory side is also checked by the
 * ASan nightly and the fuzz corpus replay), wrong-value findings by the
 * strict JSON check (json_strict.hpp), which `--json-lenient` /
 * GTOPT_JSON_LENIENT=1 turns off.
 */

#include <cmath>
#include <cstdlib>
#include <exception>
#include <format>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json/json_user_constraint.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/unit_registry.hpp>

using namespace gtopt;

namespace
{

/// Parse a planning document; nullopt when it is rejected.
std::optional<Planning> try_parse(std::string_view doc)
{
  try {
    return parse_planning_json(doc);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool rejected(std::string_view doc)
{
  return !try_parse(doc).has_value();
}

/// The strict-check message for @p doc ("" when it passes).
std::string strict_error(std::string_view doc,
                         JsonStrictRoot root = JsonStrictRoot::planning)
{
  return validate_json_strict(doc, root).value_or("");
}

bool contains(std::string_view text, std::string_view part)
{
  return text.contains(part);
}

/// Sets GTOPT_JSON_LENIENT for the scope (tests run single-threaded).
struct LenientScope
{
  LenientScope() { platform::set_env(std::string {k_json_lenient_env}, "1"); }
  ~LenientScope() { platform::unset_env(std::string {k_json_lenient_env}); }
  LenientScope(const LenientScope&) = delete;
  LenientScope(LenientScope&&) = delete;
  LenientScope& operator=(const LenientScope&) = delete;
  LenientScope& operator=(LenientScope&&) = delete;
};

/// Exact-size heap copy without a trailing NUL, so ASan sees any read
/// past the end of the view.
struct ExactBuffer
{
  explicit ExactBuffer(std::string_view text)
      : data(text.begin(), text.end())
  {
  }
  [[nodiscard]] std::string_view view() const
  {
    return {data.data(), data.size()};
  }
  std::vector<char> data;  ///< capacity == size: nothing behind the view
};

}  // namespace

// ---- mitigated -----------------------------------------------------------

TEST_CASE("daw audit D-01: truncated literal of a cached member"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // daw's zero-terminated mode (a std::string document) skipped `t` / `f`
  // as four / five bytes without looking, past the NUL and the buffer.
  // json_document() parses a view, where the skip is checked.
  CHECK(rejected(R"({"options": {"output_usage_metrics": t)"));
  CHECK(rejected(R"({"options": {"output_usage_metrics": tr)"));
  CHECK(rejected(R"({"options": {"use_uid_fname": fa)"));
  CHECK(rejected(R"({"options": {"use_uid_fname": fals)"));
  // A full literal still parses.
  const auto ok = try_parse(R"({"options": {"output_usage_metrics": true}})");
  REQUIRE(ok.has_value());
  CHECK((ok && ok->options.output_usage_metrics.value_or(false)));
}

TEST_CASE("daw audit D-02: registries read only inside their view"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // A number that ends a non-NUL-terminated view made daw's digit scanner
  // read one byte past it.  The registries now parse an owned copy.
  const ExactBuffer names {R"({"version": 1)"};
  CHECK_THROWS_AS(NamesRegistry {names.view()}, std::runtime_error);
  const ExactBuffer units {R"({"version": 12)"};
  CHECK_THROWS_AS(UnitRegistry {units.view()}, std::runtime_error);
}

TEST_CASE("daw audit D-10: data after the top-level object"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // Two concatenated documents: the second one used to be dropped.
  CHECK(rejected(R"({"options": {"annual_discount_rate": 0.1}})"
                 R"( {"options": {"annual_discount_rate": 0.9}})"));
  CHECK(rejected(R"({"options": {"annual_discount_rate": 0.1}} ]] x)"));
  // Trailing whitespace and hash comments stay valid.
  const auto ok = try_parse(
      "{\"options\": {\"annual_discount_rate\": 0.1}}  \n# trailing note\n");
  REQUIRE(ok.has_value());
  CHECK((ok
         && ok->options.annual_discount_rate.value_or(-1.0)
             == doctest::Approx(0.1)));
}

TEST_CASE("daw audit D-13: hash comment running to the end"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // daw skipped a `#` comment after `[` with an unbounded newline search;
  // json_document() now guarantees a trailing newline.
  CHECK(rejected(R"({"options": {}, "simulation": {"block_array": [#x)"));
  CHECK(rejected(R"({"options": {"annual_discount_rate": 1, #x)"));
  // A final comment without a newline is still a valid document.
  const auto ok =
      try_parse(R"({"options": {"annual_discount_rate": 0.1}} # end)");
  REQUIRE(ok.has_value());
  CHECK((ok
         && ok->options.annual_discount_rate.value_or(-1.0)
             == doctest::Approx(0.1)));
  std::string text = "{}";
  CHECK(json_document(text) == "{}\n");
  CHECK(json_document(text) == "{}\n");  // idempotent
}

TEST_CASE("daw audit D-08: user-constraint JSON numbers"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // A quoted number cached out of order came back as ~1e-7 under daw's
  // fast real parser; BoundedParsePolicy now parses reals precisely.
  std::string doc =
      R"([{"name": "c", "penalty": "8760", "uid": 1, "expression": "x"}])";
  std::optional<double> penalty;
  try {
    const auto ucs = daw::json::from_json<std::vector<UserConstraint>>(
        json_document(doc), BoundedParsePolicy);
    REQUIRE(ucs.size() == 1);
    penalty = ucs.front().penalty;
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // Rejecting the quoted number is acceptable too.
  }
  if (penalty.has_value()) {
    CHECK(*penalty == doctest::Approx(8760.0));
  }
  // Long significands: exact under IEEE754Precise.
  std::string longnum = R"([{"uid": 1, "name": "c", "expression": "x",)"
                        R"( "penalty": 99999999999999999999}])";
  const auto ucs = daw::json::from_json<std::vector<UserConstraint>>(
      json_document(longnum), BoundedParsePolicy);
  REQUIRE(ucs.size() == 1);
  CHECK(ucs.front().penalty.value_or(0.0) == doctest::Approx(1e20));
}

// ---- wrong values: rejected by the strict JSON check --------------------

TEST_CASE("daw audit D-03: integer overflow is rejected"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // daw wraps silently: 4294967297 -> 1, 2147483648 -> -2147483648.
  CHECK(rejected(R"({"system": {"bus_array": [{"uid": 4294967297,)"
                 R"( "name": "b1"}]}})"));
  CHECK(rejected(R"({"system": {"bus_array": [{"uid": 2147483648,)"
                 R"( "name": "b1"}]}})"));
  CHECK(rejected(R"({"system": {"bus_array": [{"uid": -2147483649,)"
                 R"( "name": "b1"}]}})"));
  CHECK(rejected(R"({"system": {"bus_array": [{"uid": 1e3,)"
                 R"( "name": "b1"}]}})"));
  // The limits themselves are valid.
  const auto ok = try_parse(R"({"system": {"bus_array": [{"uid": 2147483647,)"
                            R"( "name": "b1"}, {"uid": -2147483648,)"
                            R"( "name": "b2"}]}})");
  REQUIRE(ok.has_value());
  CHECK((ok && ok->system.bus_array.size() == 2
         && ok->system.bus_array.front().uid == Uid {2147483647}));
}

TEST_CASE("daw audit D-04: cached integer holding a non-integer"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // Parsed from cached bounds: 1.5 -> 85, "12abc" -> 17451.
  CHECK(rejected(R"({"options": {"output_round_decimals": 1.5,)"
                 R"( "input_directory": "in"}})"));
  CHECK(rejected(R"({"options": {"output_round_decimals": "12abc",)"
                 R"( "input_directory": "in"}})"));
}

TEST_CASE(  // NOLINT
    "daw audit D-05/D-06: cached string or bool of the wrong type"
    * doctest::test_suite("daw_regression"))
{
  CHECK(rejected(R"({"options": {"output_directory": [1,2],)"
                 R"( "input_directory": "in"}})"));
  CHECK(rejected(R"({"options": {"output_directory": {"a": 1},)"
                 R"( "input_directory": "in"}})"));
  CHECK(rejected(R"({"options": {"output_usage_metrics": "tx",)"
                 R"( "input_directory": "in"}})"));
  CHECK(rejected(R"({"options": {"annual_discount_rate": "0.1",)"
                 R"( "input_directory": "in"}})"));
}

namespace
{

/// A planning document with @p lit in a scalar option, a scalar field
/// schedule (`capacity`) and the arrays of doubles of `gcost` / `lmax`.
std::string d07_doc(std::string_view lit)
{
  return std::format(
      R"({{"options": {{"annual_discount_rate": {0}}},)"
      R"( "system": {{"bus_array": [{{"uid": 1, "name": "b1"}}],)"
      R"( "generator_array": [{{"uid": 1, "name": "g1", "bus": 1,)"
      R"( "capacity": {0}, "gcost": [[1.5, {0}]]}}],)"
      R"( "demand_array": [{{"uid": 1, "name": "d1", "bus": 1,)"
      R"( "lmax": [[{0}, 2.0]]}}]}}}})",
      lit);
}

/// The four values of `d07_doc` as parsed (NaN when absent).
std::vector<double> d07_values(const Planning& p)
{
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  const auto& g = p.system.generator_array.at(0);
  const auto& d = p.system.demand_array.at(0);
  const auto gcost = g.gcost.value_or(RealFieldSched2 {nan});
  const auto lmax = d.lmax.value_or(RealFieldSched2 {nan});
  using Vec2 = std::vector<std::vector<double>>;
  return {
      p.options.annual_discount_rate.value_or(nan),
      std::get<double>(g.capacity.value_or(RealFieldSched {nan})),
      std::get<Vec2>(gcost).at(0).at(1),
      std::get<Vec2>(lmax).at(0).at(0),
  };
}

/// 1 followed by @p zeros zeros: an integer literal (no exponent).
std::string big_integer(std::size_t zeros)
{
  return "1" + std::string(zeros, '0');
}

}  // namespace

TEST_CASE("daw audit D-07: out-of-range numbers are rejected"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // daw 3.31 (IEEE754Precise) maps overflow AND underflow to +-inf:
  // 1e-400 -> +inf, -1e-400 -> -inf.  gtopt rejects literals
  // outside the double range, in every number field and array.
  for (const auto& lit :
       std::vector<std::string> {
           "1e-400",
           "-1e-400",
           "2e-324",
           "1e309",
           "-1e309",
           "1.8e308",
           "1E+400",
           big_integer(400),
       })
  {
    CAPTURE(lit);
    const auto doc = d07_doc(lit);
    CHECK(rejected(doc));
    const auto err = strict_error(doc);
    CHECK(contains(err, "outside the range of a double"));
    CHECK(contains(err, "options.annual_discount_rate"));
  }

  // Only the second occurrence, inside an array, is out of range.
  const auto in_array =
      std::format(R"({{"system": {{"bus_array": [{{"uid": 1, "name": "b1"}}],)"
                  R"( "demand_array": [{{"uid": 1, "name": "d1", "bus": 1,)"
                  R"( "lmax": [[1.0, {}]]}}]}}}})",
                  "-1e-400");
  CHECK(rejected(in_array));
  CHECK(contains(strict_error(in_array), "demand_array[0].lmax[0][1]"));

  // parse_planning_json() names the source; the hint is the strict one.
  try {
    (void)parse_planning_json(d07_doc("1e-400"));
    FAIL("expected a number range error");
  } catch (const std::invalid_argument& ex) {
    const std::string_view what = ex.what();
    CHECK(contains(what, "<input>"));
    CHECK(contains(what, "1e-400 is outside the range of a double"));
  }
}

TEST_CASE("daw audit D-07: in-range extremes parse exactly"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // Subnormals, the largest finite magnitudes and zero written with an
  // exponent stay accepted and keep their value (never +-inf, never 0
  // for a nonzero subnormal).
  struct Case
  {
    std::string lit;
    double expect;
  };
  for (const auto& [lit, expect] :
       std::vector<Case> {
           {
               .lit = "1e-320",
               .expect = 1e-320,
           },
           {
               .lit = "-1e-320",
               .expect = -1e-320,
           },
           {
               .lit = "4.9e-324",
               .expect = 4.9e-324,
           },
           {
               .lit = "1e308",
               .expect = 1e308,
           },
           {
               .lit = "-1e308",
               .expect = -1e308,
           },
           {
               .lit = "1.7976931348623157e308",
               .expect = 1.7976931348623157e308,
           },
           {
               .lit = "0e-400",
               .expect = 0.0,
           },
           {
               .lit = "1e-300",
               .expect = 1e-300,
           },
           {
               .lit = big_integer(300),
               .expect = 1e300,
           },
       })
  {
    CAPTURE(lit);
    const auto doc = d07_doc(lit);
    CHECK(strict_error(doc).empty());
    const auto p = try_parse(doc);
    REQUIRE(p.has_value());
    if (!p) {
      continue;
    }
    for (const double v : d07_values(*p)) {
      CHECK(std::isfinite(v));
      if (expect == 0.0) {
        CHECK(v == doctest::Approx(0.0));
      } else {
        CHECK(std::signbit(v) == std::signbit(expect));
        CHECK(v / expect == doctest::Approx(1.0).epsilon(1e-3));
      }
      if (std::fpclassify(expect) == FP_SUBNORMAL) {
        CHECK(std::fpclassify(v) == FP_SUBNORMAL);
      }
    }
  }
}

TEST_CASE("daw audit D-07: number range check under --json-lenient"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  const LenientScope lenient;
  REQUIRE(json_lenient());
  for (const std::string_view lit : {"1e-400", "-1e-400", "1e309", "-1e309"}) {
    CAPTURE(lit);
    const auto doc = d07_doc(lit);
    CHECK(rejected(doc));
    const auto err =
        validate_json_input(doc, JsonStrictRoot::planning).value_or("");
    CHECK(contains(err, "outside the range of a double"));
    CHECK(contains(err, "number range check"));
  }
  const auto p = try_parse(d07_doc("1e-320"));
  REQUIRE(p.has_value());
  if (p) {
    for (const double v : d07_values(*p)) {
      CHECK(std::fpclassify(v) == FP_SUBNORMAL);
    }
  }
  // The other strict checks stay off (a duplicate key is accepted).
  CHECK_FALSE(rejected(R"({"options": {"annual_discount_rate": 0.1,)"
                       R"( "annual_discount_rate": 0.2}})"));
}

TEST_CASE("daw audit D-07: lexical number range pass"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  CHECK_FALSE(validate_json_numbers(R"({"a": [1, -2.5e3, 1e308, 1e-320]})"));
  // Strings and comments are skipped; the position is 1-based.
  CHECK_FALSE(validate_json_numbers(
      "# 1e-400 in a comment\n{\"name\": \"x1e-400\", \"k\": \"1e999\"}"));
  CHECK_FALSE(validate_json_numbers(R"({"esc": "a\"1e-400", "v": 1})"));
  const auto err =
      validate_json_numbers("{\n  \"a\": [1,\n  -1e-400]}").value_or("");
  CHECK(contains(err, "line 3, column 3"));
  CHECK(contains(err, "-1e-400 is outside the range of a double"));
  const auto redacted =
      validate_json_numbers(R"({"a": 1e999})", /*redact=*/true).value_or("");
  CHECK(contains(redacted, "line 1, column 7"));
  CHECK_FALSE(contains(redacted, "1e999"));
  CHECK(validate_json_numbers(big_integer(400)).has_value());
  CHECK_FALSE(validate_json_numbers(big_integer(300)).has_value());

  // User-constraint JSON (no `#` comments) goes through the same check.
  constexpr std::string_view uc =
      R"([{"uid": 1, "name": "c", "expression": "x", "penalty": 1e-400}])";
  CHECK(contains(
      validate_json_input(uc, JsonStrictRoot::user_constraints).value_or(""),
      "outside the range of a double"));
}

TEST_CASE("daw audit D-07: --set rejects an out-of-range number"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  auto planning = parse_planning_json(R"({"options": {}})");
  CHECK_FALSE(apply_set_options(planning, {"annual_discount_rate=1e-400"}));
  CHECK_FALSE(apply_set_options(planning, {"annual_discount_rate=1e309"}));
  CHECK_FALSE(planning.options.annual_discount_rate.has_value());
  REQUIRE(apply_set_options(planning, {"annual_discount_rate=1e-320"}));
  CHECK(std::fpclassify(planning.options.annual_discount_rate.value_or(0.0))
        == FP_SUBNORMAL);
}

TEST_CASE("daw audit D-09: invalid number and escape tokens"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  CHECK(rejected(R"({"options": {"annual_discount_rate": -}})"));
  CHECK(rejected(R"({"options": {"annual_discount_rate": 1.}})"));
  CHECK(rejected(R"({"options": {"annual_discount_rate": 01}})"));
  CHECK(rejected(R"({"options": {"annual_discount_rate": .5}})"));
  CHECK(rejected(R"({"options": {"output_directory": "a\xb"}})"));
  CHECK(rejected(R"({"options": {"output_directory": "\u12G4"}})"));
  CHECK(rejected(R"({"options": {"output_directory": "a\u0000b"}})"));
  CHECK(rejected(R"({"options": {"output_directory": "\ud800"}})"));
  CHECK(rejected(R"({"options": {"output_directory": "\udc00x"}})"));
  CHECK(rejected("{\"options\": {\"output_directory\": \"a\tb\"}}"));
  CHECK(rejected(R"({"options": {"output_usage_metrics": truex}})"));
  // Valid escapes, a surrogate pair and UTF-8 text still parse.
  const auto ok = try_parse(
      R"({"options": {"output_directory": "a\u00e9\ud83d\ude00\n/é"}})");
  REQUIRE(ok.has_value());
  CHECK((ok && ok->options.output_directory.has_value()));
}

TEST_CASE("daw audit D-11: duplicate member names"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  CHECK(rejected(R"({"options": {"annual_discount_rate": 0.1,)"
                 R"( "annual_discount_rate": 0.2}})"));
  // Also past the small-object fast path (> 16 members).
  std::string doc = R"({"options": {)";
  for (int i = 0; i < 20; ++i) {
    doc += std::format(R"("k{}": {}, )", i, i);
  }
  doc += R"("k3": 1}})";
  CHECK(contains(strict_error(doc), R"(duplicate member "k3")"));
}

TEST_CASE("daw audit D-12: unknown directive kind"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  CHECK(rejected(R"({"system": {"user_constraint_array": [{"uid": 1,)"
                 R"( "name": "c", "expression": "x",)"
                 R"( "directive": {"kind": "bogus"}}]}})"));
  const auto err = strict_error(R"([{"uid": 1, "name": "c", "expression": "x",)"
                                R"( "directive": {"kind": "bogus"}}])",
                                JsonStrictRoot::user_constraints);
  CHECK(contains(err, "[0].directive.kind"));
  CHECK(contains(err, R"(unknown value "bogus")"));
}

TEST_CASE("strict JSON check: messages name the path and the value"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  const auto err = strict_error(
      "{\"system\": {\"bus_array\": [{\"uid\": 1, \"name\": \"a\"},\n"
      " {\"uid\": 4294967297, \"name\": \"b\"}]}}");
  CHECK(contains(err, "system.bus_array[1].uid"));
  CHECK(contains(err, "4294967297"));
  CHECK(contains(err, "line 2"));
  CHECK(contains(err, "out of range"));

  const auto type_err =
      strict_error(R"({"options": {"output_directory": [1, 2]}})");
  CHECK(contains(type_err, "options.output_directory"));
  CHECK(contains(type_err, "expected a string, got an array ([1, 2])"));

  // parse_planning_json() reports the source and the lenient hint.
  try {
    (void)parse_planning_json(R"({"options": {"use_uid_fname": 1}})");
    FAIL("expected a strict-check error");
  } catch (const std::invalid_argument& ex) {
    const std::string_view what = ex.what();
    CHECK(contains(what, "<input>"));
    CHECK(contains(what, "options.use_uid_fname"));
    CHECK(contains(what, "--json-lenient"));
  }
}

TEST_CASE("strict JSON check: valid input parses as before"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // Field schedules (number / array / file name), nulls, comments,
  // nested arrays and unknown-to-the-check names are untouched.
  constexpr std::string_view doc = R"(# header comment
{
  "options": {"annual_discount_rate": 0.1, "output_round_decimals": 4},
  "simulation": {"block_array": [{"uid": 1, "duration": 1}]},
  "system": {
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100},
      {"uid": 2, "name": "g2", "bus": "b1", "gcost": [[1.5, 2e1]],
       "capacity": "gcap"}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": [[50]]}]
  }
}
)";
  CHECK(strict_error(doc).empty());
  CHECK_FALSE(rejected(doc));

  // Trailing commas, which daw accepts, stay accepted.
  constexpr std::string_view trailing =
      R"({"system": {"bus_array": [{"uid": 1, "name": "b1",},],},})";
  CHECK(strict_error(trailing).empty());
  CHECK(strict_error(R"([{"uid": 1, "name": "c", "expression": "x",},])",
                     JsonStrictRoot::user_constraints)
            .empty());
  CHECK_FALSE(rejected(trailing));
}

TEST_CASE("strict JSON check: redacted message"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  const auto err =
      validate_json_strict(R"({"options": {"use_single_bus": SECRET}})",
                           JsonStrictRoot::planning,
                           /*redact=*/true);
  REQUIRE(err.has_value());
  CHECK(contains(err.value_or(""), "line 1, column 32"));
  CHECK_FALSE(contains(err.value_or(""), "use_single_bus"));
  CHECK_FALSE(contains(err.value_or(""), "SECRET"));
}

TEST_CASE("strict JSON check: --json-lenient restores the old parse"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  constexpr std::string_view dup =
      R"({"options": {"annual_discount_rate": 0.1,)"
      R"( "annual_discount_rate": 0.2}})";
  CHECK_FALSE(json_lenient());
  CHECK(rejected(dup));
  const LenientScope lenient;
  CHECK(json_lenient());
  const auto p = try_parse(dup);
  REQUIRE(p.has_value());
  CHECK((p
         && p->options.annual_discount_rate.value_or(-1.0)
             == doctest::Approx(0.2)));  // daw: last wins
}

TEST_CASE("strict JSON check: concurrent first use of both roots"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  // Both roots come from one thread-safe static initialiser: a first
  // planning check racing a first user-constraint check must not touch the
  // (unsynchronised) shape builder concurrently.  Run this case alone
  // (`-tc`) under ThreadSanitizer to exercise a true first use.
  constexpr int k_threads = 8;
  std::vector<std::string> errors(k_threads);
  {
    std::vector<std::jthread> pool;
    pool.reserve(k_threads);
    for (int t = 0; t < k_threads; ++t) {
      pool.emplace_back(
          [t, &errors]
          {
            errors[static_cast<std::size_t>(t)] = (t % 2 == 0)
                ? strict_error(
                      R"({"system": {"bus_array": [{"uid": 1, "name": "b1"}]}})")
                : strict_error(
                      R"([{"uid": 1, "name": "c", "expression": "x"}])",
                      JsonStrictRoot::user_constraints);
          });
    }
  }
  for (const auto& e : errors) {
    CHECK(e.empty());
  }
}
