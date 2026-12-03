// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_int32_boundaries.cpp
 * @brief     Regression tests for int32 index / uid boundaries: output uid
 *            suffix parsing, signed LP-index lookups, PAMPL uid exhaustion,
 *            constraint range expansion and flat-LP decompress metadata
 * @date      2026-12-03
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_scaling.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/pampl_parser.hpp>

using namespace gtopt;

namespace
{
constexpr auto kInt32Max = std::numeric_limits<std::int32_t>::max();
constexpr auto kInt32Min = std::numeric_limits<std::int32_t>::min();
}  // namespace

TEST_CASE("parse_uid_suffix parses straight into int32")  // NOLINT
{
  CHECK(detail::parse_uid_suffix("uid:42") == 42);
  CHECK(detail::parse_uid_suffix("uid:0") == 0);
  CHECK(detail::parse_uid_suffix("uid:2147483647") == kInt32Max);

  SUBCASE("overflow is rejected, never truncated")
  {
    CHECK(detail::parse_uid_suffix("uid:2147483648") == -1);
    CHECK(detail::parse_uid_suffix("uid:4294967338") == -1);  // 2^32 + 42
    // 20 digits: beyond int64 too (signed-overflow UB in the old parser).
    CHECK(detail::parse_uid_suffix("uid:99999999999999999999") == -1);
  }

  SUBCASE("malformed names")
  {
    CHECK(detail::parse_uid_suffix("uid:") == -1);
    CHECK(detail::parse_uid_suffix("uid:-1") == -1);
    CHECK(detail::parse_uid_suffix("uid:+7") == -1);
    CHECK(detail::parse_uid_suffix("uid:12a") == -1);
    CHECK(detail::parse_uid_suffix("gen:12") == -1);
    CHECK(detail::parse_uid_suffix("") == -1);
  }
}

TEST_CASE("cost_scale_type_at range-checks the signed index")  // NOLINT
{
  const std::array types {
      ConstraintScaleType::Energy,
      ConstraintScaleType::Raw,
  };
  const std::span<const ConstraintScaleType> view {types};

  CHECK(cost_scale_type_at(view, ColIndex {0}) == ConstraintScaleType::Energy);
  CHECK(cost_scale_type_at(view, ColIndex {1}) == ConstraintScaleType::Raw);
  CHECK(cost_scale_type_at(view, RowIndex {1}) == ConstraintScaleType::Raw);

  SUBCASE("past the end defaults to Power")
  {
    CHECK(cost_scale_type_at(view, ColIndex {2}) == ConstraintScaleType::Power);
    CHECK(cost_scale_type_at(view, RowIndex {kInt32Max})
          == ConstraintScaleType::Power);
  }

  SUBCASE("negative index defaults to Power, never wraps to size_t")
  {
    CHECK(cost_scale_type_at(view, ColIndex {-1})
          == ConstraintScaleType::Power);
    CHECK(cost_scale_type_at(view, RowIndex {kInt32Min})
          == ConstraintScaleType::Power);
  }

  SUBCASE("empty table")
  {
    CHECK(cost_scale_type_at({}, ColIndex {0}) == ConstraintScaleType::Power);
  }
}

TEST_CASE("PAMPL uid exhaustion is detected before narrowing")  // NOLINT
{
  SUBCASE("the largest uid is still assigned")
  {
    const auto result = PamplParser::parse("generator('g').generation <= 5;\n",
                                           Uid {kInt32Max});
    REQUIRE(result.constraints.size() == 1);
    CHECK(result.constraints[0].uid == kInt32Max);
    CHECK(result.constraints[0].name.find("2147483647") != std::string::npos);
  }

  SUBCASE("one constraint past the largest uid is an error")
  {
    CHECK_THROWS_WITH_AS(
        (void)PamplParser::parse("generator('g').generation <= 5;\n"
                                 "generator('h').generation <= 6;\n",
                                 Uid {kInt32Max}),
        doctest::Contains("uid overflow"),
        std::invalid_argument);
  }
}

TEST_CASE("detail::expand_range expands in int32")  // NOLINT
{
  std::vector<std::int32_t> out;

  SUBCASE("ordinary and empty ranges")
  {
    CHECK(detail::expand_range(out, 3, 5, 100));
    CHECK(out == std::vector<std::int32_t> {3, 4, 5});
    CHECK(detail::expand_range(out, 9, 8, 100));  // empty: no-op
    CHECK(out.size() == 3);
  }

  SUBCASE("a range ending at INT32_MAX stops there (no overflow)")
  {
    CHECK(detail::expand_range(out, kInt32Max - 1, kInt32Max, 100));
    CHECK(out == std::vector<std::int32_t> {kInt32Max - 1, kInt32Max});
  }

  SUBCASE("negative bounds")
  {
    CHECK(detail::expand_range(out, -2, 0, 100));
    CHECK(out == std::vector<std::int32_t> {-2, -1, 0});
  }

  SUBCASE("too large: refused, output unchanged")
  {
    out = {7};
    CHECK_FALSE(detail::expand_range(out, 0, kInt32Max, 1000));
    // 2^32 values: the count is exact in 32-bit unsigned arithmetic.
    CHECK_FALSE(detail::expand_range(out, kInt32Min, kInt32Max, 1000));
    // The limit counts what is already in the output.
    CHECK_FALSE(detail::expand_range(out, 1, 3, 3));
    CHECK(out == std::vector<std::int32_t> {7});
    CHECK(detail::expand_range(out, 1, 2, 3));
    CHECK(out.size() == 3);
  }

  SUBCASE("both grammar sites use it")
  {
    CHECK_NOTHROW((void)ConstraintParser::parse(
        "if stage in {2147483646..2147483647} then "
        "(generator('g').generation) <= 5"));
    CHECK_THROWS_AS(
        (void)ConstraintParser::parse("if stage in {0..2147483647} then "
                                      "(generator('g').generation) <= 5"),
        std::invalid_argument);
  }
}

TEST_CASE("decompress_flat_lp validates int32 metadata before allocating")
{
  FlatLinearProblem flp;
  flp.ncols = 2;
  flp.nrows = 1;
  flp.matbeg = {0, 1, 2};
  flp.matind = {0, 0};
  flp.matval = {1.0, 2.0};
  flp.colint = {1};
  flp.collb = {0.0, 0.0};
  flp.colub = {10.0, 20.0};
  flp.objval = {1.0, 1.0};
  flp.rowlb = {0.0};
  flp.rowub = {5.0};

  auto buf = compress_flat_lp(flp, CompressionCodec::zstd);
  REQUIRE_FALSE(buf.empty());
  REQUIRE(flp.matbeg.empty());

  const auto check_rejected = [&]
  {
    CHECK_THROWS_WITH_AS(decompress_flat_lp(flp, buf),
                         doctest::Contains("invalid flat-LP metadata"),
                         std::runtime_error);
    CHECK(flp.matbeg.empty());
    CHECK(flp.collb.empty());
  };

  SUBCASE("valid metadata round-trips")
  {
    decompress_flat_lp(flp, buf);
    CHECK(flp.matbeg.size() == 3);
    CHECK(flp.colint.size() == 1);
  }

  SUBCASE("negative ncols")
  {
    flp.ncols = -1;
    check_rejected();
  }

  SUBCASE("negative nrows")
  {
    flp.nrows = kInt32Min;
    check_rejected();
  }

  SUBCASE("nnz beyond int32")
  {
    buf.flp_nnz = static_cast<std::size_t>(kInt32Max) + 1;
    check_rejected();
  }

  SUBCASE("more integer columns than columns")
  {
    buf.flp_colint_count = 3;
    check_rejected();
  }
}
