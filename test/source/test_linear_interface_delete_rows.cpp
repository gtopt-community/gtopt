// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_linear_interface_delete_rows.cpp
 * @brief     LinearInterface::delete_rows keeps the per-row scales aligned
 */

#include <array>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

using namespace gtopt;

namespace
{

/// x ≥ @p lowb with the row scale @p scale.
[[nodiscard]] RowIndex lidr_add(LinearInterface& li,
                                ColIndex x,
                                double lowb,
                                double scale)
{
  SparseRow r {
      .lowb = lowb,
      .uppb = LinearProblem::DblMax,
      .scale = scale,
  };
  r[x] = 1.0;
  return li.add_row(r);
}

}  // namespace

TEST_CASE(
    "LinearInterface::delete_rows keeps the row scales aligned")  // NOLINT
{
  LinearInterface li;
  const auto x = li.add_col(SparseCol {
      .uppb = 100.0,
  });
  const auto r0 = lidr_add(li, x, 1.0, 1.0);
  const auto r1 = lidr_add(li, x, 2.0, 10.0);
  const auto r2 = lidr_add(li, x, 3.0, 100.0);
  const auto r3 = lidr_add(li, x, 4.0, 1000.0);
  REQUIRE(li.get_numrows() == 4);
  REQUIRE(li.get_row_low()[r2] == doctest::Approx(3.0));
  const double scale2 = li.get_row_scale(r2);
  const double scale3 = li.get_row_scale(r3);

  SUBCASE("a row in the middle")
  {
    const std::array<int, 1> del {static_cast<int>(r1)};
    li.delete_rows(del);
    REQUIRE(li.get_numrows() == 3);
    const auto low = li.get_row_low();
    CHECK(low[r0] == doctest::Approx(1.0));
    CHECK(low[RowIndex {1}] == doctest::Approx(3.0));
    CHECK(low[RowIndex {2}] == doctest::Approx(4.0));
    CHECK(li.get_row_scale(RowIndex {1}) == doctest::Approx(scale2));
    CHECK(li.get_row_scale(RowIndex {2}) == doctest::Approx(scale3));
  }
  SUBCASE("two non-adjacent rows")
  {
    const std::array<int, 2> del {static_cast<int>(r0), static_cast<int>(r2)};
    li.delete_rows(del);
    REQUIRE(li.get_numrows() == 2);
    const auto low = li.get_row_low();
    CHECK(low[RowIndex {0}] == doctest::Approx(2.0));
    CHECK(low[RowIndex {1}] == doctest::Approx(4.0));
    CHECK(li.get_row_scale(RowIndex {1}) == doctest::Approx(scale3));
  }
  SUBCASE("the last row leaves the others untouched")
  {
    const std::array<int, 1> del {static_cast<int>(r3)};
    li.delete_rows(del);
    REQUIRE(li.get_numrows() == 3);
    CHECK(li.get_row_low()[r2] == doctest::Approx(3.0));
    CHECK(li.get_row_scale(r2) == doctest::Approx(scale2));
  }
}
