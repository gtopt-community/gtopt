// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_hardening_regress.cpp
 * @brief     Reproducers of the PAMPL / constraint-parser weaknesses found
 *            by the 2026-12 hardening audit (default limits only, so the
 *            same file shows the pre-fix failures)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <chrono>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/pampl_parser.hpp>

using namespace gtopt;

TEST_CASE("hardening regress - if-condition range is bounded")  // NOLINT
{
  // Pre-fix: one push_back per value (2^31 for 0..INT_MAX, with signed
  // overflow of the loop counter at the end).  1e8 keeps the pre-fix run
  // finite (~400 MB) yet far above the expansion limit.
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("if stage in {0..100000000} then "
                                    "(generator('g').generation) <= 5"),
      std::invalid_argument);
}

TEST_CASE("hardening regress - trailing input is not dropped")  // NOLINT
{
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("generator('g').generation = 1 = 2"),
      std::invalid_argument);
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      "generator('g').generation <= 5 generator('h').load"),
                  std::invalid_argument);
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse("generator('g').generation <= 5, foo(1)"),
      std::invalid_argument);
}

TEST_CASE("hardening regress - non-finite coefficients")  // NOLINT
{
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      "1e200 * 1e200 * generator('g').generation <= 1"),
                  std::invalid_argument);
  CHECK_THROWS_AS(
      (void)ConstraintParser::parse(
          "generator('g').generation <= 1e200 * 1e200 - 1e200 * 1e200"),
      std::invalid_argument);
}

TEST_CASE("hardening regress - constant-only constraint")  // NOLINT
{
  CHECK_THROWS_AS((void)ConstraintParser::parse("0 >= 1"),
                  std::invalid_argument);
}

TEST_CASE("hardening regress - control character in a name")  // NOLINT
{
  CHECK_THROWS_AS((void)ConstraintParser::parse(
                      std::string {"generator('a\x1b[2Jb').generation <= 1"}),
                  std::invalid_argument);
}

TEST_CASE("hardening regress - PAMPL semicolon in a comment")  // NOLINT
{
  // Pre-fix: the commented-out constraint became a live bare constraint.
  const auto r = PamplParser::parse(
      "constraint c: generator('a').generation <= 10 "
      "# was; generator('b').generation <= 3\n;\n");
  CHECK(r.constraints.size() == 1);
}

TEST_CASE("hardening regress - PAMPL value list without commas")  // NOLINT
{
  // Pre-fix: read as rhs [30, 60] — a typo silently changed the RHS.
  CHECK_THROWS_AS(
      (void)PamplParser::parse(
          "constraint c rhs [40 -10 60]: generator('g').generation <= 0;"),
      std::invalid_argument);
}

TEST_CASE("hardening regress - PAMPL value checks")  // NOLINT
{
  CHECK_THROWS_AS((void)PamplParser::parse("param a = 1 / 0;"),
                  std::invalid_argument);
  CHECK_THROWS_AS((void)PamplParser::parse("param a = 0 / 0;"),
                  std::invalid_argument);
  // Pre-fix: penalty -5 silently made the constraint hard.
  CHECK_THROWS_AS(
      (void)PamplParser::parse(
          "constraint c penalty -5: generator('g').generation <= 1;"),
      std::invalid_argument);
}

TEST_CASE("hardening regress - PAMPL duplicates")  // NOLINT
{
  // Pre-fix: `b` read the first `a` (1), the LP the last one (2).
  CHECK_THROWS_AS(
      (void)PamplParser::parse("param a = 1; param b = a; param a = 2;"),
      std::invalid_argument);
  CHECK_THROWS_AS(
      (void)PamplParser::parse("constraint c: generator('g').generation <= 1;\n"
                               "constraint c: generator('h').generation <= 2;"),
      std::invalid_argument);
  // Pre-fix: declared, then silently dropped.
  CHECK_THROWS_AS((void)PamplParser::parse("constraint c: ;"),
                  std::invalid_argument);
}

TEST_CASE("hardening regress - PAMPL byte-order mark")  // NOLINT
{
  const auto r = PamplParser::parse(
      "\xEF\xBB\xBF"
      "constraint c: generator('g').generation <= 1;");
  REQUIRE(r.constraints.size() == 1);
  CHECK(r.constraints.front().name == "c");
}

TEST_CASE("hardening regress - PAMPL stage set is not quadratic")  // NOLINT
{
  constexpr int kN = 100'000;
  std::string src = "set S within stage :=";
  for (int i = 0; i < kN; ++i) {
    src += std::format(" {}", i);
  }
  src += ";";
  const auto start = std::chrono::steady_clock::now();
  const auto r = PamplParser::parse(src);
  const auto secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  MESSAGE("100k-element set parsed in " << secs << " s");
  CHECK(r.sets.front().elements.size() == kN);
  CHECK(secs < 5.0);
}

TEST_CASE("hardening regress - fuzz OOM: if-range in a broken input")  // NOLINT
{
  // libFuzzer (fuzz_constraint_expr, limits disabled) found these as
  // out-of-memory inputs: the range is expanded before the syntax error
  // later in the input is reached.
  for (const char* src :
       {
           "if stage in {10..2147483647m",
           "if stage in {1..4,10..2147483647 7} a",
           "if stage in {0..1555555555)5555=5ifs",
       })
  {
    CHECK_THROWS_AS((void)ConstraintParser::parse(src), std::invalid_argument);
  }
}
