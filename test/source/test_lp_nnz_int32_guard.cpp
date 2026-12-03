// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_nnz_int32_guard.cpp
 * @brief     Guards against silent int32 overflow of LP nonzero counts
 *
 * The solver C APIs take 32-bit column starts, so `flatten()` sums the
 * per-column counts in 64 bits and fails past INT32_MAX instead of
 * wrapping.  The boundary is tested on the pure helpers with a handful
 * of huge per-column counts, never by allocating 2^31 entries.
 */

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_problem.hpp>

using namespace gtopt;

namespace
{
using idx_t = FlatLinearProblem::index_t;
constexpr idx_t kMax = std::numeric_limits<idx_t>::max();
}  // namespace

TEST_CASE("csc_starts_from_counts small exclusive prefix sum")  // NOLINT
{
  std::vector<idx_t> starts {
      2,
      0,
      3,
      1,
      -99,
  };  // last slot ignored
  const auto total = csc_starts_from_counts(starts);
  REQUIRE(total.has_value());
  CHECK(total.value_or(-1) == 6);
  CHECK(starts
        == std::vector<idx_t> {
            0,
            2,
            2,
            5,
            6,
        });
}

TEST_CASE("csc_starts_from_counts with no columns")  // NOLINT
{
  std::vector<idx_t> starts {
      42,
  };
  const auto total = csc_starts_from_counts(starts);
  REQUIRE(total.has_value());
  CHECK(total.value_or(-1) == 0);
  CHECK(starts.front() == 0);
}

TEST_CASE("csc_starts_from_counts at the int32 boundary")  // NOLINT
{
  SUBCASE("total INT32_MAX - 1 fits")
  {
    std::vector<idx_t> starts {
        kMax - 2,
        1,
        0,
    };
    const auto total = csc_starts_from_counts(starts);
    REQUIRE(total.has_value());
    CHECK(total.value_or(-1) == kMax - 1);
    CHECK(starts
          == std::vector<idx_t> {
              0,
              kMax - 2,
              kMax - 1,
          });
  }

  SUBCASE("total INT32_MAX fits")
  {
    std::vector<idx_t> starts {
        kMax - 1,
        1,
        0,
    };
    const auto total = csc_starts_from_counts(starts);
    REQUIRE(total.has_value());
    CHECK(total.value_or(-1) == kMax);
    CHECK(starts
          == std::vector<idx_t> {
              0,
              kMax - 1,
              kMax,
          });
  }

  SUBCASE("total INT32_MAX + 1 is rejected with the exact total")
  {
    const std::vector<idx_t> counts {
        kMax,
        1,
        0,
    };
    std::vector<idx_t> starts = counts;
    const auto total = csc_starts_from_counts(starts);
    REQUIRE_FALSE(total.has_value());
    CHECK(total.error() == std::int64_t {kMax} + 1);
    CHECK(starts == counts);  // left untouched
  }

  SUBCASE("many saturated columns: the 64-bit total does not wrap")
  {
    std::vector<idx_t> starts {
        kMax,
        kMax,
        kMax,
        kMax,
        0,
    };
    const auto total = csc_starts_from_counts(starts);
    REQUIRE_FALSE(total.has_value());
    CHECK(total.error() == 4 * std::int64_t {kMax});
  }
}

TEST_CASE("lp_nnz_overflow_message names the LP and its size")  // NOLINT
{
  const auto msg =
      lp_nnz_overflow_message(std::int64_t {kMax} + 1, 1234, 567, "lp_s1_p2");
  CHECK(msg.contains("'lp_s1_p2'"));
  CHECK(msg.contains("2147483648 nonzeros"));
  CHECK(msg.contains("32-bit limit (2147483647)"));
  CHECK(msg.contains("ncols=1234"));
  CHECK(msg.contains("nrows=567"));

  CHECK(lp_nnz_overflow_message(1, 1, 1, "").contains("'<unnamed>'"));
}

TEST_CASE("checked_lp_index at the int32 boundary")  // NOLINT
{
  const auto max_sz = static_cast<std::size_t>(kMax);
  CHECK(checked_lp_index(0, "rows", "here") == 0);
  CHECK(checked_lp_index(max_sz - 1, "rows", "here") == kMax - 1);
  CHECK(checked_lp_index(max_sz, "rows", "here") == kMax);
  CHECK_THROWS_AS(
      static_cast<void>(checked_lp_index(max_sz + 1, "nonzeros", "here")),
      std::overflow_error);
  try {
    static_cast<void>(
        checked_lp_index(max_sz + 1, "nonzeros", "LinearInterface::add_rows"));
    FAIL("expected std::overflow_error");
  } catch (const std::overflow_error& e) {
    const std::string what = e.what();
    CHECK(what.contains("LinearInterface::add_rows"));
    CHECK(what.contains("2147483648 nonzeros"));
    CHECK(what.contains("32-bit limit"));
  }
}

TEST_CASE("flatten still builds the same CSC starts")  // NOLINT
{
  LinearProblem lp("guard");
  const auto c0 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 1.0,
  });
  const auto c1 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 2.0,
  });
  const auto c2 = lp.add_col({
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 3.0,
  });

  auto r0 = SparseRow {
      .lowb = 1.0,
      .uppb = 5.0,
  };
  r0[c0] = 1.0;
  r0[c2] = 2.0;
  std::ignore = lp.add_row(std::move(r0));
  auto r1 = SparseRow {
      .lowb = 0.0,
      .uppb = 4.0,
  };
  r1[c0] = 3.0;
  r1[c1] = 4.0;
  r1[c2] = 5.0;
  std::ignore = lp.add_row(std::move(r1));

  const auto flat = lp.flatten({});
  CHECK(flat.ncols == 3);
  CHECK(flat.nrows == 2);
  CHECK(flat.matbeg
        == std::vector<idx_t> {
            0,
            2,
            3,
            5,
        });
  CHECK(flat.matind
        == std::vector<idx_t> {
            0,
            1,
            1,
            0,
            1,
        });
}
