// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_constraint_parser_numbers.cpp
 * @brief     Numeric-literal grammar of the constraint lexer and PAMPL
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression for scientific notation being truncated at the exponent:
 * `generator('g1').generation <= 1e-06` used to parse as `<= 1`.  Every
 * numeric literal must follow the full floating-point grammar
 * (`12`, `1.5`, `.5`, `2.5e3`, `1e-06`, `1E+3`) and a malformed literal
 * (`1e`, `2e+`, `1.2.3`) must be rejected with a clear message.
 */

#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/pampl_parser.hpp>

using namespace gtopt;

namespace
{

void reject_with(std::string_view expr, std::string_view needle)
{
  CAPTURE(expr);
  try {
    (void)ConstraintParser::parse(std::string {expr});
    FAIL("expression parsed but should have been rejected");
  } catch (const ConstraintParseError& e) {
    const std::string msg = e.what();
    CAPTURE(msg);
    CHECK(msg.find(needle) != std::string::npos);
  }
}

}  // namespace

TEST_CASE("scan_numeric_literal grammar")  // NOLINT
{
  const auto end_of = [](std::string_view s)
  { return scan_numeric_literal(s, 0).value_or(9999); };

  CHECK(end_of("12") == 2);
  CHECK(end_of("1.5") == 3);
  CHECK(end_of("1.") == 2);
  CHECK(end_of(".5") == 2);
  CHECK(end_of("2.5e3") == 5);
  CHECK(end_of("1e-06") == 5);
  CHECK(end_of("1E+3") == 4);
  CHECK(end_of("1.e5") == 4);
  CHECK(end_of("3e2*x") == 3);
  CHECK(end_of("1..5") == 1);  // range, not a decimal point
  CHECK(end_of("1.5..3") == 3);

  CHECK_FALSE(scan_numeric_literal("1e", 0).has_value());
  CHECK_FALSE(scan_numeric_literal("2e+", 0).has_value());
  CHECK_FALSE(scan_numeric_literal("2E-x", 0).has_value());
  CHECK_FALSE(scan_numeric_literal("1.2.3", 0).has_value());
  CHECK_FALSE(scan_numeric_literal(".", 0).has_value());
  CHECK_FALSE(scan_numeric_literal("e1", 0).has_value());

  CHECK(parse_numeric_literal("1e-06").value_or(0.0) == doctest::Approx(1e-06));
  CHECK(parse_numeric_literal(".5").value_or(0.0) == doctest::Approx(0.5));
  CHECK_FALSE(parse_numeric_literal("1e999").has_value());
  CHECK_FALSE(parse_numeric_literal("1.5x").has_value());
}

TEST_CASE("ConstraintParser scientific notation in RHS")  // NOLINT
{
  SUBCASE("negative exponent")
  {
    const auto e =
        ConstraintParser::parse("generator('g1').generation <= 1e-06");
    CHECK(e.constraint_type == ConstraintType::LESS_EQUAL);
    CHECK(e.rhs == doctest::Approx(1e-06).epsilon(1e-12));
    CHECK(e.rhs < 1e-5);
  }
  SUBCASE("uppercase E and explicit plus")
  {
    const auto e =
        ConstraintParser::parse("generator('g1').generation >= 1E+3");
    CHECK(e.rhs == doctest::Approx(1000.0));
  }
  SUBCASE("fraction with exponent")
  {
    const auto e =
        ConstraintParser::parse("generator('g1').generation = 2.5e-2");
    CHECK(e.rhs == doctest::Approx(0.025));
  }
  SUBCASE("leading dot")
  {
    const auto e = ConstraintParser::parse("generator('g1').generation <= .5");
    CHECK(e.rhs == doctest::Approx(0.5));
  }
  SUBCASE("negative RHS with exponent")
  {
    const auto e =
        ConstraintParser::parse("generator('g1').generation >= -3e2");
    CHECK(e.rhs == doctest::Approx(-300.0));
  }
}

TEST_CASE("ConstraintParser scientific notation in coefficients")  // NOLINT
{
  const auto e = ConstraintParser::parse(
      "2.5e3 * generator('g1').generation - 1e-3 * generator('g2').generation"
      " + .5 * generator('g3').generation <= 10");
  REQUIRE(e.terms.size() == 3);
  CHECK(e.terms[0].coefficient == doctest::Approx(2500.0));
  CHECK(e.terms[1].coefficient == doctest::Approx(-1e-3));
  CHECK(e.terms[2].coefficient == doctest::Approx(0.5));
  CHECK(e.rhs == doctest::Approx(10.0));

  SUBCASE("coefficient profile")
  {
    const auto p = ConstraintParser::parse(
        "[1e-3, 2E2, .25] * generator('g1').generation <= 1");
    REQUIRE(p.terms.size() == 1);
    const auto prof = p.terms[0].coeff_profile.value_or(std::vector<double> {});
    REQUIRE(prof.size() == 3);
    CHECK(prof[0] == doctest::Approx(1e-3));
    CHECK(prof[1] == doctest::Approx(200.0));
    CHECK(prof[2] == doctest::Approx(0.25));
  }
}

TEST_CASE("ConstraintParser scientific notation in range bounds")  // NOLINT
{
  const auto e = ConstraintParser::parse(
      "-1.5E-1 <= generator('g1').generation <= 1.2e+2");
  CHECK(e.constraint_type == ConstraintType::RANGE);
  CHECK(e.lower_bound.value_or(0.0) == doctest::Approx(-0.15));
  CHECK(e.upper_bound.value_or(0.0) == doctest::Approx(120.0));
}

TEST_CASE("ConstraintParser identifiers e1 / E are not numbers")  // NOLINT
{
  // `e1` and `E` start with a letter: identifiers (named params), never
  // an exponent of the preceding number.
  const auto e = ConstraintParser::parse(
      "2 * e1 + 3 * E + generator('g1').generation <= 1e1");
  CHECK(e.rhs == doctest::Approx(10.0));
  REQUIRE(e.terms.size() == 3);
  CHECK(e.terms[0].coefficient == doctest::Approx(2.0));
  CHECK(e.terms[1].coefficient == doctest::Approx(3.0));
}

TEST_CASE("ConstraintParser rejects malformed numbers")  // NOLINT
{
  reject_with("generator('g1').generation <= 1e", "malformed number '1e'");
  reject_with("generator('g1').generation <= 2e+", "malformed number '2e+'");
  reject_with("generator('g1').generation <= 2E-x", "malformed number '2E-'");
  reject_with("generator('g1').generation <= 1.2.3",
              "more than one decimal point");
  reject_with("generator('g1').generation <= 1e999", "out of the double");
  reject_with("1e * generator('g1').generation <= 1", "malformed number");
}

TEST_CASE("ConstraintParser integer contexts reject fractions")  // NOLINT
{
  reject_with("generator(1.5).generation <= 1", "must be an integer");
  reject_with("generator(1e3).generation <= 1", "must be an integer");
  reject_with("generator('g1').generation <= 1, for(block in {1.5})",
              "invalid index '1.5'");
  reject_with("generator('g1').generation <= 1, for(block in 1e2)",
              "invalid index '1e2'");
  // Integer forms keep working.
  const auto ok = ConstraintParser::parse(
      "generator(3).generation <= 1, for(block in {1, 2..4})");
  REQUIRE(ok.terms.size() == 1);
  CHECK(ok.terms[0].element.value_or(ElementRef {}).element_id == "uid:3");
  CHECK(ok.domain.blocks.values.size() == 4);
}

TEST_CASE("PamplParser scientific notation")  // NOLINT
{
  SUBCASE("constraint RHS and coefficient")
  {
    const auto result = PamplParser::parse(
        "constraint tiny: 2.5e3 * generator('g1').generation <= 1e-06;");
    REQUIRE(result.constraints.size() == 1);
    const auto e = ConstraintParser::parse(result.constraints[0].expression);
    REQUIRE(e.terms.size() == 1);
    CHECK(e.terms[0].coefficient == doctest::Approx(2500.0));
    CHECK(e.rhs == doctest::Approx(1e-06).epsilon(1e-12));
    CHECK(e.rhs < 1e-5);
  }
  SUBCASE("penalty clause")
  {
    const auto result = PamplParser::parse(
        "constraint soft penalty 2.5E4: generator('g1').generation <= 1;");
    REQUIRE(result.constraints.size() == 1);
    CHECK(result.constraints[0].penalty.value_or(0.0)
          == doctest::Approx(25000.0));
  }
  SUBCASE("param values")
  {
    const auto result = PamplParser::parse(
        "param a = 1e-06;\n"
        "param b = -2.5E+3;\n"
        "param c = .5e1 * a;\n");
    REQUIRE(result.params.size() == 3);
    CHECK(result.params[0].value.value_or(0.0)
          == doctest::Approx(1e-06).epsilon(1e-12));
    CHECK(result.params[1].value.value_or(0.0) == doctest::Approx(-2500.0));
    CHECK(result.params[2].value.value_or(0.0)
          == doctest::Approx(5e-06).epsilon(1e-12));
  }
  SUBCASE("malformed param value is rejected")
  {
    CHECK_THROWS_WITH_AS((void)PamplParser::parse("param a = 1e;"),
                         doctest::Contains("malformed number '1e'"),
                         std::invalid_argument);
    CHECK_THROWS_WITH_AS((void)PamplParser::parse("param a = 2e+;"),
                         doctest::Contains("malformed number '2e+'"),
                         std::invalid_argument);
    CHECK_THROWS_WITH_AS((void)PamplParser::parse("param a = 1.2.3;"),
                         doctest::Contains("more than one decimal point"),
                         std::invalid_argument);
  }
}
