// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_audit_parsers.cpp
 * @brief     The small text parsers of the cut-audit / splice options
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `parse_cut_row_type` (the `type` cell of a cut CSV),
 * `parse_cut_verify_mode` / `cut_verify_mode_name`, `parse_splice_mode`
 * and `parse_target_discount_mode`: exact spellings only, everything else
 * rejected.
 */

#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>

using namespace gtopt;
using namespace gtopt::cuts;

TEST_CASE("parse_cut_row_type: optimality, feasibility, unset")  // NOLINT
{
  SUBCASE("empty or blank cell: unset (optimality row)")
  {
    for (const auto* text : {"", "   ", "\t"}) {
      const auto t = parse_cut_row_type(text);
      REQUIRE(t.has_value());
      CHECK_FALSE(t->has_value());
    }
  }

  SUBCASE("optimality spellings")
  {
    for (const auto* text : {"optimality", "0", "  optimality  "}) {
      const auto t = parse_cut_row_type(text);
      REQUIRE(t.has_value());
      CHECK(t->value_or(-1) == 0);
    }
  }

  SUBCASE("feasibility spellings")
  {
    for (const auto* text : {"feasibility", "1", " 1 "}) {
      const auto t = parse_cut_row_type(text);
      REQUIRE(t.has_value());
      CHECK(t->value_or(-1) == cut_row_feasibility);
    }
  }

  SUBCASE("anything else is an error naming the value")
  {
    for (const auto* text : {"2", "Optimality", "feas", "-1"}) {
      const auto t = parse_cut_row_type(text);
      REQUIRE_FALSE(t.has_value());
      CHECK(t.error().contains(text));
    }
  }
}

TEST_CASE("parse_cut_verify_mode / cut_verify_mode_name")  // NOLINT
{
  for (const auto mode :
       {CutVerifyMode::off, CutVerifyMode::warn, CutVerifyMode::strict})
  {
    const auto name = cut_verify_mode_name(mode);
    CHECK(parse_cut_verify_mode(name) == mode);
  }
  CHECK(cut_verify_mode_name(CutVerifyMode::strict) == "strict");
  CHECK_FALSE(parse_cut_verify_mode("").has_value());
  CHECK_FALSE(parse_cut_verify_mode("STRICT").has_value());
  CHECK_FALSE(parse_cut_verify_mode("on").has_value());
}

TEST_CASE("parse_splice_mode and parse_target_discount_mode")  // NOLINT
{
  CHECK(parse_splice_mode("off") == SpliceMode::off);
  CHECK(parse_splice_mode("auto") == SpliceMode::automatic);
  CHECK_FALSE(parse_splice_mode("automatic").has_value());
  CHECK_FALSE(parse_splice_mode("").has_value());

  CHECK(parse_target_discount_mode("stage") == true);
  CHECK(parse_target_discount_mode("annual") == false);
  CHECK_FALSE(parse_target_discount_mode("yearly").has_value());
}
