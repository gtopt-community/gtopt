// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_limits.cpp
 * @brief     Untrusted-input hardening of the PAMPL and constraint
 *            expression parsers: limits at / below / above their
 *            boundary, malformed-input classes, line:column diagnostics
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/pampl_limits.hpp>
#include <gtopt/pampl_parser.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// A valid single-variable constraint body.
constexpr std::string_view kVar = "generator('g').generation";

[[nodiscard]] std::string expr_with(std::string_view lhs_prefix,
                                    std::string_view tail = " <= 1")
{
  return std::string {lhs_prefix} + std::string {kVar} + std::string {tail};
}

[[nodiscard]] PamplLimits disabled()
{
  return PamplLimits {
      .enable = false,
  };
}

/// Message of the exception thrown by @p fn (empty when none).
template<typename Fn>
[[nodiscard]] std::string error_of(const Fn& fn)
{
  try {
    fn();
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

[[nodiscard]] PamplParseError pampl_error_of(std::string_view src,
                                             const PamplLimits& limits = {})
{
  try {
    (void)PamplParser::parse(src, Uid {1}, limits);
  } catch (const PamplParseError& e) {
    return e;
  }
  FAIL("expected a PamplParseError");
  return {"", "", 0, 0};
}

}  // namespace

// ─── PamplLimits defaults and switches ──────────────────────────────────────

TEST_CASE("PamplLimits defaults and the master switch")  // NOLINT
{
  const PamplLimits on {};
  CHECK(on.effective_enable());
  CHECK(on.effective_max_file_bytes() == 64U * 1024U * 1024U);
  CHECK(on.effective_max_statements() == 1'000'000U);
  CHECK(on.effective_max_expression_tokens() == 1'000'000U);
  CHECK(on.effective_max_nesting_depth() == 256);
  CHECK(on.effective_max_identifier_length() == 256U);
  CHECK(on.effective_max_string_length() == 4096U);
  CHECK(on.effective_max_expansion_size() == 1'000'000U);
  CHECK(on.effective_max_abs_value() == doctest::Approx(1e15));
  CHECK(on.effective_reject_reserved_names());
  CHECK(on.effective_reject_trivial_constraints());
  CHECK(on.effective_require_utf8());

  const auto off = disabled();
  constexpr auto kMax = std::numeric_limits<std::size_t>::max();
  CHECK(off.effective_max_file_bytes() == kMax);
  CHECK(off.effective_max_statements() == kMax);
  CHECK(off.effective_max_expression_tokens() == kMax);
  CHECK(off.effective_max_identifier_length() == kMax);
  CHECK(off.effective_max_string_length() == kMax);
  // The expansion cap survives the master switch (a few bytes of
  // `0..2147483647` must not allocate gigabytes).
  constexpr auto kHardExp =
      static_cast<std::size_t>(PamplLimits::hard_max_expansion_size);
  CHECK(off.effective_max_expansion_size() == kHardExp);
  CHECK(std::isinf(off.effective_max_abs_value()));
  CHECK_FALSE(off.effective_reject_reserved_names());
  CHECK_FALSE(off.effective_reject_trivial_constraints());
  CHECK_FALSE(off.effective_require_utf8());
  // The stack guard survives the master switch.
  CHECK(off.effective_max_nesting_depth() == 256);

  SUBCASE("expansion size is clamped to the hard max")
  {
    CHECK(
        PamplLimits {.max_expansion_size = PamplLimits::hard_max_expansion_size}
            .effective_max_expansion_size()
        == kHardExp);
    CHECK(PamplLimits {.max_expansion_size =
                           PamplLimits::hard_max_expansion_size - 1}
              .effective_max_expansion_size()
          == kHardExp - 1);
    CHECK(PamplLimits {.max_expansion_size = std::numeric_limits<Int>::max()}
              .effective_max_expansion_size()
          == kHardExp);
  }

  SUBCASE("nesting depth is clamped to [1, hard max]")
  {
    CHECK(PamplLimits {.max_nesting_depth = 0}.effective_max_nesting_depth()
          == 1);
    CHECK(
        PamplLimits {.max_nesting_depth = 100'000}.effective_max_nesting_depth()
        == PamplLimits::hard_max_nesting_depth);
  }
  SUBCASE("a non-positive size limit means the default")
  {
    CHECK(PamplLimits {.max_statements = 0}.effective_max_statements()
          == 1'000'000U);
    CHECK(PamplLimits {.max_abs_value = -1.0}.effective_max_abs_value()
          == doctest::Approx(1e15));
  }
  SUBCASE("merge keeps unset fields")
  {
    PamplLimits a {.max_statements = 5};
    a.merge(PamplLimits {.max_string_length = 7});
    CHECK(a.max_statements.value_or(0) == 5);
    CHECK(a.max_string_length.value_or(0) == 7);
  }
}

// ─── Constraint expression parser ───────────────────────────────────────────

TEST_CASE(
    "ConstraintParser rejects input after a complete constraint")  // NOLINT
{
  for (const std::string& src :
       {
           expr_with("", " = 1 = 2"),
           expr_with("", " <= 5 junk"),
           expr_with("", " <= 5 >= 3"),
           expr_with("", " <= 5, foo(1)"),
           expr_with("", " <= 5,"),
           expr_with("", " <= 5, for(stage in {1}) extra"),
           expr_with("", " <= 5 4 generator('h').generation"),
       })
  {
    CAPTURE(src);
    CHECK_THROWS_AS((void)ConstraintParser::parse(src), ConstraintParseError);
  }
  // Still valid.
  CHECK_NOTHROW((void)ConstraintParser::parse(expr_with("", " <= 5")));
  CHECK_NOTHROW(
      (void)ConstraintParser::parse(expr_with("", " <= 5, for(stage in {1})")));
  CHECK_NOTHROW(
      (void)ConstraintParser::parse(expr_with("", " <= 5 for(stage in {1})")));
  CHECK_NOTHROW((void)ConstraintParser::parse(expr_with("1 <= ", " <= 5")));
}

TEST_CASE("ConstraintParser rejects a dimension given twice")  // NOLINT
{
  const auto msg = error_of(
      []
      {
        (void)ConstraintParser::parse(
            expr_with("", " <= 1, for(stage in {1}, stage in {2})"));
      });
  CHECK(msg.find("given twice") != std::string::npos);
}

TEST_CASE("ConstraintParser bounds if-condition set ranges")  // NOLINT
{
  // Pre-fix this looped 2^31 times (signed overflow at the end) and
  // allocated 8 GiB.
  const auto start = std::chrono::steady_clock::now();
  const auto msg = error_of(
      []
      {
        (void)ConstraintParser::parse(
            "if stage in {0..2147483647} then (generator('g').generation) "
            "<= 5");
      });
  CHECK(msg.find("condition set too large") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds {10});

  const PamplLimits lim {.max_expansion_size = 10};
  const auto at = [&](std::string_view set)
  {
    return std::format("if stage in {} then (generator('g').generation) <= 5",
                       set);
  };
  CHECK_NOTHROW((void)ConstraintParser::parse("", at("{1..9}"), lim));
  CHECK_NOTHROW((void)ConstraintParser::parse("", at("{1..10}"), lim));
  CHECK_THROWS_AS((void)ConstraintParser::parse("", at("{1..11}"), lim),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse("", at("{1..10, 20}"), lim),
                  ConstraintParseError);
  // Limits disabled: the hard expansion cap still holds (fuzz-found
  // OOM: `if stage in {10..2147483647 ...`).
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", at("{10..2147483647}"), disabled()),
      ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      "", at("{1..3, 0..2147483647}"), disabled()),
                  ConstraintParseError);
  // An empty range stays empty (no wrap-around).
  CHECK_NOTHROW((void)ConstraintParser::parse("", at("{5..1}"), lim));

  const auto r = ConstraintParser::parse(
      "", at("{2147483646..2147483647}"), PamplLimits {});
  REQUIRE(r.terms.size() == 1);
  REQUIRE(r.terms.front().if_expr);
  CHECK(r.terms.front().if_expr->cond.front().set_values
        == std::vector<gtopt::uid_t> {2147483646, 2147483647});
}

TEST_CASE("ConstraintParser index set expansion limit")  // NOLINT
{
  const PamplLimits lim {.max_expansion_size = 4};
  const auto with = [](std::string_view set)
  { return expr_with("", std::format(" <= 1, for(block in {})", set)); };
  CHECK_NOTHROW((void)ConstraintParser::parse("", with("1..3"), lim));
  CHECK_NOTHROW((void)ConstraintParser::parse("", with("1..4"), lim));
  CHECK_THROWS_AS((void)ConstraintParser::parse("", with("1..5"), lim),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse("", with("{1..4, 9}"), lim),
                  ConstraintParseError);
  CHECK_NOTHROW((void)ConstraintParser::parse("", with("1..5"), disabled()));
  // The hard cap holds with the limits disabled (fuzz-found OOM:
  // `for(scenario = 120..2147483647 ...`, `for(scene = 0..2147483647`).
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", with("120..2147483647"), disabled()),
      ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse("",
                                                "battery('B').energy >= 1, "
                                                "for(scenario = 0..2147483647)",
                                                disabled()),
                  ConstraintParseError);
  // Bare range without an upper bound is a caret diagnostic now.
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", with("1.. stage"), PamplLimits {}),
      ConstraintParseError);
}

TEST_CASE("ConstraintParser rejects non-finite numbers")  // NOLINT
{
  for (const std::string& src :
       {
           expr_with("1e200 * 1e200 * "),
           expr_with("", " <= 1e200 * 1e200 - 1e200 * 1e200"),
           expr_with("", " <= 1e300 * 1e300"),
           expr_with("", " <= max(1e300 * 1e300 - 1e300 * 1e300, 1)"),
           expr_with("", " <= 1 / 1e-300 * 1e300 * 1e300"),
           expr_with("[1, 2] * 1e300 * 1e300 * "),
       })
  {
    CAPTURE(src);
    // Even with every limit off: NaN / Inf would poison the LP.
    const auto msg =
        error_of([&] { (void)ConstraintParser::parse("", src, disabled()); });
    CHECK(msg.find("finite") != std::string::npos);
  }
}

TEST_CASE("ConstraintParser coefficient magnitude limit")  // NOLINT
{
  CHECK_NOTHROW((void)ConstraintParser::parse(expr_with("1e15 * ")));
  CHECK_THROWS_AS((void)ConstraintParser::parse(expr_with("1.5e15 * ")),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse(expr_with("", " <= 1e16")),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse(expr_with("1e10 * 1e10 * ")),
                  ConstraintParseError);
  // Intermediate values may exceed the bound when the result does not.
  CHECK_NOTHROW(
      (void)ConstraintParser::parse(expr_with("1e10 * 1e10 / 1e10 * ")));
  CHECK_NOTHROW(
      (void)ConstraintParser::parse("", expr_with("1e300 * "), disabled()));

  const PamplLimits lim {.max_abs_value = 10.0};
  CHECK_NOTHROW((void)ConstraintParser::parse("", expr_with("10 * "), lim));
  CHECK_NOTHROW((void)ConstraintParser::parse("", expr_with("-10 * "), lim));
  CHECK_THROWS_AS((void)ConstraintParser::parse("", expr_with("10.5 * "), lim),
                  ConstraintParseError);
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", expr_with("", " <= -11"), lim),
      ConstraintParseError);
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", expr_with("[1, 11] * "), lim),
      ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      "", "abs(20 * generator('g').generation) <= 1", lim),
                  ConstraintParseError);
}

TEST_CASE("ConstraintParser rejects trivial constant constraints")  // NOLINT
{
  for (const std::string src : {"0 >= 1", "5 <= 3", "1 = 1", "2 * 3 <= 7"}) {
    CAPTURE(src);
    CHECK_THROWS_AS((void)ConstraintParser::parse(src), ConstraintParseError);
    CHECK_NOTHROW((void)ConstraintParser::parse("", src, disabled()));
    CHECK_NOTHROW((void)ConstraintParser::parse(
        "", src, PamplLimits {.reject_trivial_constraints = false}));
  }
  // A param-only constraint is not trivial (the value is known later).
  CHECK_NOTHROW((void)ConstraintParser::parse("cap <= 5"));
  // Inverted range.
  const auto msg = error_of(
      [] { (void)ConstraintParser::parse(expr_with("5 <= ", " <= 3")); });
  CHECK(msg.find("exceeds its upper bound") != std::string::npos);
  CHECK_NOTHROW((void)ConstraintParser::parse(expr_with("3 <= ", " <= 3")));
}

TEST_CASE("ConstraintParser string literal hygiene")  // NOLINT
{
  for (const char bad : {'\0', '\x01', '\x1b', '\n', '\x7f'}) {
    CAPTURE(static_cast<int>(bad));
    std::string src = "generator('a";
    src += bad;
    src += "b').generation <= 1";
    const auto msg =
        error_of([&] { (void)ConstraintParser::parse("", src, disabled()); });
    CHECK(msg.find("control character") != std::string::npos);
    // The diagnostic never echoes a raw control byte.
    CHECK(std::ranges::none_of(msg,
                               [](char c)
                               {
                                 const auto u = static_cast<unsigned char>(c);
                                 return (u < 0x20 && c != '\n') || u == 0x7f;
                               }));
  }
  CHECK_NOTHROW(
      (void)ConstraintParser::parse("generator('a\tb').generation <= 1"));
  // Escaped quote and a ';' inside a name are plain characters.
  const auto r =
      ConstraintParser::parse(R"(generator('a\'b;c').generation <= 1)");
  const auto& el = r.terms.front().element;
  CHECK((el && el->element_id == "a'b;c"));
}

TEST_CASE("ConstraintParser identifier and string length limits")  // NOLINT
{
  // 10 = "generation", the longest keyword-like identifier used here.
  const PamplLimits lim {.max_identifier_length = 10, .max_string_length = 4};
  CHECK_NOTHROW((void)ConstraintParser::parse(
      "", "generator('abcd').generation <= p234567890", lim));
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      "", "generator('abcd').generation <= p2345678901", lim),
                  ConstraintParseError);
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      "", "generator('abcde').generation <= p", lim),
                  ConstraintParseError);

  // Defaults: 256 / 4096.
  const std::string id256(256, 'x');
  const std::string id257(257, 'x');
  CHECK_NOTHROW((void)ConstraintParser::parse(expr_with("", " <= " + id256)));
  CHECK_THROWS_AS((void)ConstraintParser::parse(expr_with("", " <= " + id257)),
                  ConstraintParseError);
  const std::string s4096(4096, 's');
  CHECK_NOTHROW((void)ConstraintParser::parse("generator('" + s4096
                                              + "').generation <= 1"));
  CHECK_THROWS_AS((void)ConstraintParser::parse("generator('" + s4096
                                                + "s').generation <= 1"),
                  ConstraintParseError);
  CHECK_NOTHROW((void)ConstraintParser::parse(
      "", expr_with("", " <= " + id257), disabled()));
}

TEST_CASE("ConstraintParser token and nesting limits")  // NOLINT
{
  // `generator ( 'g' ) . generation <= 1` = 8 tokens, + END.
  const auto src = expr_with("");
  CHECK_NOTHROW(
      (void)ConstraintParser::parse("", src, {.max_expression_tokens = 9}));
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", src, {.max_expression_tokens = 8}),
      ConstraintParseError);

  const auto nested = [](int depth)
  {
    return std::string(static_cast<std::size_t>(depth), '(')
        + std::string {kVar} + std::string(static_cast<std::size_t>(depth), ')')
        + " <= 1";
  };
  // depth d parens = d + 1 parse_unary levels.
  CHECK_NOTHROW(
      (void)ConstraintParser::parse("", nested(4), {.max_nesting_depth = 5}));
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", nested(5), {.max_nesting_depth = 5}),
      ConstraintParseError);
  // Disabled limits keep the default stack guard.
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("", nested(100'000), disabled()),
      ConstraintParseError);
  std::string minus(100'000, '-');
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse(minus + std::string {kVar} + " <= 1"),
      ConstraintParseError);
}

TEST_CASE("ConstraintParser UTF-8 validation")  // NOLINT
{
  CHECK_NOTHROW(
      (void)ConstraintParser::parse("generator('Peñuelas').generation <= 1"));
  for (const std::string& bad :
       {
           std::string {"\xff"},
           std::string {"\xc3"},  // truncated
           std::string {"\xc0\xaf"},  // overlong '/'
           std::string {"\xed\xa0\x80"},  // surrogate
           std::string {"\xf4\x90\x80\x80"},  // > U+10FFFF
       })
  {
    const auto src = "generator('a" + bad + "').generation <= 1";
    CAPTURE(src);
    CHECK_THROWS_AS((void)ConstraintParser::parse(src), ConstraintParseError);
    CHECK_NOTHROW((void)ConstraintParser::parse("", src, disabled()));
  }
  CHECK_FALSE(find_invalid_utf8("ascii € 😀").has_value());
  CHECK(find_invalid_utf8("ab\x80").value_or(99) == 2);
}

TEST_CASE("ConstraintParser diagnostics are sanitized and aligned")  // NOLINT
{
  try {
    (void)ConstraintParser::parse(expr_with("", " <= \x1b[31m"));
    FAIL("expected an error");
  } catch (const ConstraintParseError& e) {
    const std::string what = e.what();
    CHECK(what.find('\x1b') == std::string::npos);
    CHECK(what.find("\\x1B") != std::string::npos);
  }
  // A comment no longer shifts the reported column.
  try {
    (void)ConstraintParser::parse(
        "generator('g').generation # note\n  <= junk junk");
    FAIL("expected an error");
  } catch (const ConstraintParseError& e) {
    const std::string src = "generator('g').generation # note\n  <= junk junk";
    CHECK(e.column() == src.rfind("junk"));
  }
}

TEST_CASE("is_reserved_name")  // NOLINT
{
  for (const auto* w : {"sum",
                        "for",
                        "if",
                        "all",
                        "stage",
                        "block",
                        "options",
                        "generator",
                        "reservoir",
                        "simple_commitment",
                        "month"})
  {
    CAPTURE(w);
    CHECK(ConstraintParser::is_reserved_name(w));
  }
  for (const auto* w : {"cap", "pct_elec", "gen", "Sum", "stage1"}) {
    CAPTURE(w);
    CHECK_FALSE(ConstraintParser::is_reserved_name(w));
  }
}

// ─── PAMPL parser ───────────────────────────────────────────────────────────

TEST_CASE(
    "PAMPL semicolon inside a comment does not end the statement")  // NOLINT
{
  // Pre-fix: the commented-out text after `# old;` became a live bare
  // constraint uc_2 — a silently corrupted LP.
  const auto src = std::string {"constraint c: "} + std::string {kVar}
      + " <= 10 # old; generator('b').generation <= 3\n;\n";
  const auto r = PamplParser::parse(src);
  REQUIRE(r.constraints.size() == 1);
  CHECK(r.constraints[0].name == "c");
  CHECK(r.constraints[0].expression.find("<= 10") != std::string::npos);

  // `//` comments too, and a ';' in the middle of a multi-line expression.
  const auto r2 = PamplParser::parse(
      "constraint d: generator('g').generation // a; b\n <= 4;");
  REQUIRE(r2.constraints.size() == 1);
  CHECK(ConstraintParser::parse(r2.constraints[0].expression).rhs
        == doctest::Approx(4.0));
}

TEST_CASE(
    "PAMPL semicolon inside a quoted name does not end the statement")  // NOLINT
{
  const auto r =
      PamplParser::parse("constraint c: generator('a;b').generation <= 1;");
  REQUIRE(r.constraints.size() == 1);
  CHECK(r.constraints[0].expression == "generator('a;b').generation <= 1");

  const auto e = pampl_error_of("constraint c: generator('a;b).generation;");
  CHECK(std::string {e.what()}.find("unterminated string")
        != std::string::npos);
  CHECK(e.line() == 1);
  CHECK(e.column() == 25);
}

TEST_CASE("PAMPL duplicate definitions are errors")  // NOLINT
{
  for (const auto* src :
       {
           "param a = 1; param a = 2;",
           "param a[month] = [1,1,1,1,1,1,1,1,1,1,1,1]; param a = 2;",
           "set S within stage := 1; param a{S} := 1 2; param a = 1;",
           "constraint c: generator('g').generation <= 1;\n"
           "constraint c: generator('h').generation <= 1;",
           "constraint uc_2: generator('g').generation <= 1;\n"
           "generator('h').generation <= 1;",
       })
  {
    CAPTURE(src);
    // Unconditional: also with the limits off.
    CHECK_THROWS_AS((void)PamplParser::parse(src, Uid {1}, disabled()),
                    PamplParseError);
  }
}

TEST_CASE("PAMPL reserved names")  // NOLINT
{
  for (const auto* src :
       {
           "param sum = 1;",
           "param generator = 1;",
           "param stage = 1;",
           "param penalty = 1;",
           "set for within stage := 1;",
           "var sum;",
       })
  {
    CAPTURE(src);
    const auto e = pampl_error_of(src);
    CHECK(std::string {e.what()}.find("reserved") != std::string::npos);
    CHECK_NOTHROW((void)PamplParser::parse(
        src, Uid {1}, PamplLimits {.reject_reserved_names = false}));
  }
}

TEST_CASE("PAMPL value expressions: division by zero and overflow")  // NOLINT
{
  for (const auto* src :
       {
           "param a = 1 / 0;",
           "param a = 0 / 0;",
           "param z = 0; param a = 5 / z;",
           "param a = 1 / (2 - 2);",
       })
  {
    CAPTURE(src);
    const auto msg =
        error_of([&] { (void)PamplParser::parse(src, Uid {1}, disabled()); });
    CHECK(msg.find("division by zero") != std::string::npos);
  }
  const auto msg = error_of(
      []
      {
        (void)PamplParser::parse(
            "param a = 1e300 * 1e300;", Uid {1}, disabled());
      });
  CHECK(msg.find("finite") != std::string::npos);

  // Magnitude limit at / above the boundary.
  CHECK_NOTHROW((void)PamplParser::parse("param a = 1e15;"));
  CHECK_NOTHROW((void)PamplParser::parse("param a = -1e15;"));
  CHECK_THROWS_AS((void)PamplParser::parse("param a = 2e15;"), PamplParseError);
  CHECK_THROWS_AS((void)PamplParser::parse("param a = 1e8 * 1e8;"),
                  PamplParseError);
  CHECK_NOTHROW((void)PamplParser::parse("param a = 1e8 * 1e8 / 1e8;"));
  CHECK_THROWS_AS((void)PamplParser::parse(
                      "set S within stage := 1; param a{S} := 1 1e16;"),
                  PamplParseError);
  CHECK_NOTHROW(
      (void)PamplParser::parse("param a = 1e300;", Uid {1}, disabled()));
}

TEST_CASE("PAMPL penalty must be a finite cost >= 0")  // NOLINT
{
  const auto e = pampl_error_of(
      "constraint c penalty -5: generator('g').generation <= 1;");
  CHECK(std::string {e.what()}.find("negative") != std::string::npos);
  CHECK(e.column() == 22);
  CHECK_THROWS_AS(
      (void)PamplParser::parse(
          "constraint c penalty 1/0: generator('g').generation <= 1;"),
      PamplParseError);
  // A bare `penalty 0` used to make the row HARD; 0 now always means 0,
  // so the mode must be spelled out (#1104).
  const auto e0 =
      pampl_error_of("constraint c penalty 0: generator('g').generation <= 1;");
  CHECK(std::string {e0.what()}.find("penalty soft") != std::string::npos);
  CHECK(e0.column() == 22);
}

TEST_CASE("PAMPL penalty hard | soft words (#1104)")  // NOLINT
{
  SUBCASE("penalty soft 0 is a free slack")
  {
    const auto r = PamplParser::parse(
        "constraint c penalty soft 0: generator('g').generation <= 1;");
    const auto& uc = r.constraints.front();
    CHECK(uc.penalty_mode.value_or("") == "soft");
    CHECK(uc.penalty.value_or(-1.0) == doctest::Approx(0.0));
  }
  SUBCASE("penalty soft with an expression")
  {
    const auto r = PamplParser::parse(
        "param p = 10;\n"
        "constraint c penalty soft p * 2: generator('g').generation <= 1;");
    const auto& uc = r.constraints.front();
    CHECK(uc.penalty_mode.value_or("") == "soft");
    CHECK(uc.penalty.value_or(-1.0) == doctest::Approx(20.0));
  }
  SUBCASE("penalty hard has no cost")
  {
    const auto r = PamplParser::parse(
        "constraint c penalty hard: generator('g').generation <= 1;");
    const auto& uc = r.constraints.front();
    CHECK(uc.penalty_mode.value_or("") == "hard");
    CHECK_FALSE(uc.penalty.has_value());
  }
  SUBCASE("penalty hard followed by a cost is rejected")
  {
    CHECK_THROWS_AS(
        (void)PamplParser::parse(
            "constraint c penalty hard 5: generator('g').generation <= 1;"),
        PamplParseError);
  }
  SUBCASE("penalty soft without a cost is rejected")
  {
    CHECK_THROWS_AS(
        (void)PamplParser::parse(
            "constraint c penalty soft: generator('g').generation <= 1;"),
        PamplParseError);
  }
  SUBCASE("a plain positive penalty keeps its meaning (mode unset)")
  {
    const auto r = PamplParser::parse(
        "constraint c penalty 500: generator('g').generation <= 1;");
    const auto& uc = r.constraints.front();
    CHECK_FALSE(uc.penalty_mode.has_value());
    CHECK(uc.penalty.value_or(-1.0) == doctest::Approx(500.0));
  }
  SUBCASE("a param reference still works as the cost")
  {
    const auto r = PamplParser::parse(
        "param soft_floor = 7;\n"
        "constraint c penalty soft_floor: generator('g').generation <= 1;");
    CHECK(r.constraints.front().penalty.value_or(-1.0) == doctest::Approx(7.0));
  }
}

TEST_CASE("PAMPL value lists need commas")  // NOLINT
{
  // Pre-fix `rhs [40 -10 60]` silently read as the two entries [30, 60].
  CHECK_THROWS_AS(
      (void)PamplParser::parse(
          "constraint c rhs [40 -10 60]: generator('g').generation <= 0;"),
      PamplParseError);
  const auto r = PamplParser::parse(
      "constraint c rhs [40, -10, 60,]: generator('g').generation <= 0;");
  REQUIRE(r.constraints.front().rhs.has_value());
  CHECK_THROWS_AS((void)PamplParser::parse(
                      "param m[month] = [1 2 3 4 5 6 7 8 9 10 11 12];"),
                  PamplParseError);
  CHECK_NOTHROW((void)PamplParser::parse(
      "param m[month] = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12];"));
  CHECK_THROWS_AS((void)PamplParser::parse("param m[month] = [1, 2"),
                  PamplParseError);
  // A wrong count is still reported as such, also for huge lists.
  std::string big = "param m[month] = [";
  for (int i = 0; i < 100'000; ++i) {
    big += "1,";
  }
  big += "];";
  const auto msg = error_of([&] { (void)PamplParser::parse(big); });
  CHECK(msg.find("entries") != std::string::npos);
}

TEST_CASE("PAMPL errors carry line and column")  // NOLINT
{
  SUBCASE("statement error")
  {
    const auto e = pampl_error_of("param a = 1;\n\n  param a = 2;\n");
    CHECK(e.line() == 3);
    CHECK(e.column() == 9);
    CHECK(std::string {e.what()}.starts_with("PAMPL error at <pampl>:3:9:"));
    CHECK(e.message().find("duplicate param 'a'") != std::string::npos);
  }
  SUBCASE("expression error mapped to the file")
  {
    const auto e = pampl_error_of(
        "param a = 1;\nconstraint c:\n  generator('g').generation <= 5 "
        "junk;\n");
    CHECK(e.line() == 3);
    CHECK(e.column() == 34);
    CHECK(e.message().find("constraint 'c'") != std::string::npos);
  }
  SUBCASE("origin is the file path")
  {
    try {
      (void)PamplParser::parse(
          "param = 1;", Uid {1}, PamplLimits {}, "cases/x.pampl");
      FAIL("expected an error");
    } catch (const PamplParseError& e) {
      CHECK(std::string {e.what()}.starts_with(
          "PAMPL error at cases/x.pampl:1:7:"));
    }
  }
  SUBCASE("CRLF line endings count one line each")
  {
    const auto e = pampl_error_of("param a = 1;\r\nparam a = 2;\r\n");
    CHECK(e.line() == 2);
  }
  SUBCASE("inactive constraints are not validated")
  {
    CHECK_NOTHROW((void)PamplParser::parse(
        "inactive constraint c: generator('g').generation <= 5 junk;"));
  }
  SUBCASE("expression validation follows the master switch")
  {
    CHECK_NOTHROW((void)PamplParser::parse(
        "constraint c: generator('g').generation <= 5 junk;",
        Uid {1},
        disabled()));
  }
}

TEST_CASE("PAMPL byte-order mark and UTF-8")  // NOLINT
{
  const auto r = PamplParser::parse(
      "\xEF\xBB\xBF"
      "constraint c: generator('g').generation <= 1;");
  REQUIRE(r.constraints.size() == 1);
  CHECK(r.constraints[0].name == "c");

  const auto e = pampl_error_of("param a = 1;\n# caf\xe9\nparam b = 2;");
  CHECK(e.line() == 2);
  CHECK(e.column() == 6);
  CHECK_NOTHROW(
      (void)PamplParser::parse("param a = 1;\n# caf\xe9\nparam b = 2;",
                               Uid {1},
                               PamplLimits {.require_utf8 = false}));
  CHECK_NOTHROW((void)PamplParser::parse("# café ✓\nparam a = 1;"));
}

TEST_CASE("PAMPL string hygiene")  // NOLINT
{
  std::string src = "constraint c \"line1\nline2\": ";
  src += kVar;
  src += " <= 1;";
  const auto e = pampl_error_of(src);
  CHECK(e.message().find("control character") != std::string::npos);
  CHECK(e.line() == 1);

  const std::string long_desc(5000, 'd');
  CHECK_THROWS_AS(
      (void)PamplParser::parse("constraint c \"" + long_desc
                               + "\": generator('g').generation <= 1;"),
      PamplParseError);
  CHECK_NOTHROW(
      (void)PamplParser::parse("constraint c \"" + long_desc.substr(0, 4096)
                               + "\": generator('g').generation <= 1;"));
}

TEST_CASE("PAMPL size limits at and around the boundary")  // NOLINT
{
  const std::string src = "param a = 1;";  // 12 bytes
  SUBCASE("max_file_bytes")
  {
    CHECK_NOTHROW(
        (void)PamplParser::parse(src, Uid {1}, {.max_file_bytes = 13}));
    CHECK_NOTHROW(
        (void)PamplParser::parse(src, Uid {1}, {.max_file_bytes = 12}));
    CHECK_THROWS_AS(
        (void)PamplParser::parse(src, Uid {1}, {.max_file_bytes = 11}),
        PamplParseError);
  }
  SUBCASE("max_statements")
  {
    const std::string three = "param a = 1; param b = 2; var x, y;";
    CHECK_NOTHROW(
        (void)PamplParser::parse(three, Uid {1}, {.max_statements = 5}));
    CHECK_THROWS_AS(
        (void)PamplParser::parse(three, Uid {1}, {.max_statements = 4}),
        PamplParseError);
  }
  SUBCASE("max_identifier_length")
  {
    const std::string name(20, 'n');
    const auto decl = "param " + name + " = 1;";
    CHECK_NOTHROW(
        (void)PamplParser::parse(decl, Uid {1}, {.max_identifier_length = 20}));
    CHECK_THROWS_AS(
        (void)PamplParser::parse(decl, Uid {1}, {.max_identifier_length = 19}),
        PamplParseError);
  }
  SUBCASE("max_expansion_size: stage set and rhs list")
  {
    CHECK_NOTHROW((void)PamplParser::parse(
        "set S within stage := 1 2 3;", Uid {1}, {.max_expansion_size = 3}));
    CHECK_THROWS_AS((void)PamplParser::parse("set S within stage := 1 2 3 4;",
                                             Uid {1},
                                             {.max_expansion_size = 3}),
                    PamplParseError);
    CHECK_THROWS_AS(
        (void)PamplParser::parse(
            "constraint c rhs [1, 2, 3, 4]: generator('g').generation <= 0;",
            Uid {1},
            {.max_expansion_size = 3}),
        PamplParseError);
  }
  SUBCASE("max_nesting_depth in value expressions")
  {
    CHECK_NOTHROW((void)PamplParser::parse(
        "param a = ((1));", Uid {1}, {.max_nesting_depth = 3}));
    CHECK_THROWS_AS(
        (void)PamplParser::parse(
            "param a = (((1)));", Uid {1}, {.max_nesting_depth = 3}),
        PamplParseError);
  }
}

TEST_CASE("PAMPL large inputs stay linear")  // NOLINT
{
  // A membership scan per element made these quadratic (hours for 1e6).
  constexpr int kN = 200'000;
  std::string set = "set S within stage :=";
  std::string data = "param p{S} :=";
  std::string params;
  for (int i = 0; i < kN; ++i) {
    set += std::format(" {}", i);
    data += std::format(" {} 1", i);
    params += std::format("param q{} = {};\n", i, i % 7);
  }
  const auto start = std::chrono::steady_clock::now();
  const auto r = PamplParser::parse(set + ";\n" + data + ";\n" + params);
  CHECK(r.sets.front().elements.size() == kN);
  CHECK(r.params.size() == kN + 1);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds {60});
}

TEST_CASE("PAMPL uid range")  // NOLINT
{
  constexpr Uid kMax = std::numeric_limits<Uid>::max();
  const auto one = PamplParser::parse("generator('g').generation <= 1;", kMax);
  CHECK(one.constraints.front().uid == kMax);
  CHECK_THROWS_AS((void)PamplParser::parse("generator('g').generation <= 1;\n"
                                           "generator('h').generation <= 1;",
                                           kMax),
                  PamplParseError);
}

TEST_CASE("PAMPL header constraint with an empty expression")  // NOLINT
{
  CHECK_THROWS_AS((void)PamplParser::parse("constraint c: ;"), PamplParseError);
  CHECK_THROWS_AS((void)PamplParser::parse("constraint c:"), PamplParseError);
  // A bare ';' stays an empty statement.
  CHECK(PamplParser::parse(";;\n;").constraints.empty());
}

TEST_CASE("PAMPL never-crash on malformed input classes")  // NOLINT
{
  // Every malformed class is a std::invalid_argument, never a crash or
  // an endless loop.
  const std::vector<std::string> inputs {
      std::string {"constraint"},
      std::string {"constraint c"},
      std::string {"constraint c \"unterminated"},
      std::string {"param"},
      std::string {"param a ="},
      std::string {"param a[month] = ["},
      std::string {"param a{"},
      std::string {"set"},
      std::string {"set S within stage :="},
      std::string {"var"},
      std::string {"var ,"},
      std::string {"inactive"},
      std::string {"generator('g').generation <= 1"},
      std::string {"'"},
      std::string {"\"abc;"},
      std::string {"\0\0;", 3},
      std::string {"constraint c penalty: x <= 1;"},
      std::string {"constraint c rhs: x <= 1;"},
      std::string {"constraint c scope nope: x <= 1;"},
      std::string {"param a = --------;"},
      std::string {"param a = ((((((1;"},
      std::string {"set S within stage := -1;"},
      std::string {"set S within stage := 1.5;"},
      std::string {"set S within stage := 99999999999;"},
  };
  for (const auto& src : inputs) {
    CAPTURE(src);
    CHECK_THROWS_AS((void)PamplParser::parse(src), std::invalid_argument);
  }
}

TEST_CASE("PAMPL parse_file: size checked before reading")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("pampl_limits");
  const auto path = dir / "big.pampl";
  {
    std::ofstream out(path);
    out << "param a = 1;\n";
    out << std::string(100, '#') << "\n";
  }
  CHECK_NOTHROW((void)PamplParser::parse_file(path.string()));
  try {
    (void)PamplParser::parse_file(
        path.string(), Uid {1}, PamplLimits {.max_file_bytes = 50});
    FAIL("expected an error");
  } catch (const PamplParseError& e) {
    CHECK(std::string {e.what()}.find(path.string()) != std::string::npos);
    CHECK(std::string {e.what()}.find("max_file_bytes") != std::string::npos);
  }
  {
    std::ofstream out(path);
    out << "param a = 1;\nparam a = 2;\n";
  }
  try {
    (void)PamplParser::parse_file(path.string());
    FAIL("expected an error");
  } catch (const PamplParseError& e) {
    CHECK(std::string {e.what()}.find(path.string() + ":2:7")
          != std::string::npos);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "PAMPL committed files parse identically with and without limits")  // NOLINT
{
  // Round-trip guard: the hardening must not change the parse of any
  // valid PAMPL file shipped in the repository.
  const std::filesystem::path root =
      std::filesystem::path {GTOPT_TEST_CASES_DIR} / "..";
  std::size_t checked = 0;
  for (const auto* sub : {"cases", "scripts", "fuzz/corpus/pampl"}) {
    const auto dir = root / sub;
    if (!std::filesystem::exists(dir)) {
      continue;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir))
    {
      if (!entry.is_regular_file() || entry.path().extension() != ".pampl") {
        continue;
      }
      const auto p = entry.path().string();
      // generic_string: '/' separators on Windows too.
      if (const auto g = entry.path().generic_string();
          g.contains("/errors/") || g.contains("regress-"))
      {
        continue;  // intentionally malformed fixtures
      }
      CAPTURE(p);
      PamplParseResult legacy;
      try {
        legacy = PamplParser::parse_file(p, Uid {1}, disabled());
      } catch (const std::exception&) {
        continue;  // not a valid file to begin with
      }
      const auto hardened = PamplParser::parse_file(p);
      REQUIRE(hardened.constraints.size() == legacy.constraints.size());
      for (std::size_t i = 0; i < legacy.constraints.size(); ++i) {
        CHECK(hardened.constraints[i].name == legacy.constraints[i].name);
        CHECK(hardened.constraints[i].expression
              == legacy.constraints[i].expression);
        CHECK(hardened.constraints[i].uid == legacy.constraints[i].uid);
      }
      REQUIRE(hardened.params.size() == legacy.params.size());
      for (std::size_t i = 0; i < legacy.params.size(); ++i) {
        CHECK(hardened.params[i].name == legacy.params[i].name);
        CHECK(hardened.params[i].value == legacy.params[i].value);
        CHECK(hardened.params[i].monthly == legacy.params[i].monthly);
      }
      ++checked;
    }
  }
  CHECK(checked >= 5);
}
