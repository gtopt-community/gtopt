// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_point_check.cpp
 * @brief     Check of the point cuOpt returns for a MIP, no GPU needed
 */

#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cuopt_point_check.hpp>
#include <gtopt/cuopt_solution_read.hpp>

using namespace gtopt;

namespace
{

constexpr double cpc_inf = std::numeric_limits<double>::infinity();

/// A model with one row over continuous or integer columns.
struct CpcModel
{
  std::vector<double> col_lb;
  std::vector<double> col_ub;
  std::vector<double> row_lb;
  std::vector<double> row_ub;
  std::vector<std::vector<std::pair<int, double>>> rows;
  bool integer {false};

  [[nodiscard]] CuOptPointCheck check(
      const std::vector<double>& x, const CuOptPointTolerances& tol = {}) const
  {
    return cuopt_check_point(
        col_lb,
        col_ub,
        row_lb,
        row_ub,
        rows,
        [this](std::size_t) { return integer; },
        x,
        tol);
  }
};

}  // namespace

TEST_CASE("cuOpt point check - a row over fixed columns")  // NOLINT
{
  // x fixed at 1 and x >= 2; y in [0, 5] and y >= 1.
  const CpcModel m {
      .col_lb = {1.0, 0.0},
      .col_ub = {1.0, 5.0},
      .row_lb = {1.0, 2.0},
      .row_ub = {cpc_inf, cpc_inf},
      .rows = {{{1, 1.0}}, {{0, 1.0}}},
      .integer = true,
  };
  const auto r = m.check({1.0, 1.0});
  CHECK_FALSE(r.ok());
  CHECK(r.refused.fault == CuOptPointFault::row);
  CHECK(r.refused.index == 1);
  CHECK(r.refused.violation == doctest::Approx(1.0));
  CHECK(cuopt_point_violation_text(r.refused).starts_with("row 1 by 1 "));

  // An empty row is a row too.
  auto empty = m;
  empty.rows[1].clear();
  CHECK(empty.check({1.0, 1.0}).refused.fault == CuOptPointFault::row);
}

TEST_CASE("cuOpt point check - a big coefficient on a binary")  // NOLINT
{
  // x binary, -1e6 x <= -7: a presolve that rounds the bound 7e-6 down
  // returns x = 0.
  const CpcModel m {
      .col_lb = {0.0},
      .col_ub = {1.0},
      .row_lb = {-cpc_inf},
      .row_ub = {-7.0},
      .rows = {{{0, -1e6}}},
      .integer = true,
  };
  const auto r = m.check({0.0});
  CHECK(r.refused.fault == CuOptPointFault::row);
  CHECK(r.refused.violation == doctest::Approx(7.0));
  CHECK(m.check({1.0}).ok());
}

TEST_CASE("cuOpt point check - rows within the tolerance pass")  // NOLINT
{
  const CpcModel m {
      .col_lb = {0.0, 0.0},
      .col_ub = {10.0, 10.0},
      .row_lb = {5.0},
      .row_ub = {cpc_inf},
      .rows = {{{0, 1.0}, {1, 1.0}}},
  };
  CHECK(m.check({2.0, 3.0}).ok());
  const auto at_tolerance = m.check({2.0, 3.0 - 1e-6});
  CHECK(at_tolerance.ok());
  CHECK(at_tolerance.tolerated.fault == CuOptPointFault::none);

  // Beyond 1e-6 but within it on a row cuOpt scaled by 1/256: accepted, and
  // told apart.
  const auto scaled = m.check({2.0, 3.0 - 2.5e-4});
  CHECK(scaled.ok());
  CHECK(scaled.tolerated.fault == CuOptPointFault::row);
  CHECK(scaled.tolerated.violation * 1e4 == doctest::Approx(2.5));
  CHECK_FALSE(m.check({2.0, 3.0 - 2.6e-4}).ok());

  // Scaling off: cuOpt's own tolerance.
  CHECK(m.check({2.0, 3.0 - 1e-6}, {.row_scale = 1.0}).ok());
  CHECK_FALSE(m.check({2.0, 3.0 - 1e-5}, {.row_scale = 1.0}).ok());

  // The limit follows the tolerances of the solve.
  CHECK(m.check({2.0, 3.0 - 2.6e-4}, {.absolute = 1e-5}).ok());
  CHECK_FALSE(m.check({2.0, 3.0 - 1e-6}, {.absolute = 1e-9}).ok());
  CHECK(m.check({2.0, 3.0 - 1e-3}, {.relative = 1e-3}).ok());
}

TEST_CASE("cuOpt point check - equality and ranged rows")  // NOLINT
{
  CpcModel m {
      .col_lb = {-cpc_inf},
      .col_ub = {cpc_inf},
      .row_lb = {4.0},
      .row_ub = {4.0},
      .rows = {{{0, 2.0}}},
  };
  CHECK(m.check({2.0}).ok());
  CHECK_FALSE(m.check({2.01}).ok());
  CHECK_FALSE(m.check({1.99}).ok());

  m.row_ub = {6.0};
  CHECK(m.check({2.5}).ok());
  CHECK_FALSE(m.check({3.01}).ok());

  // A solver's own infinity is no bound, and adds no relative margin.
  m.row_ub = {1e30};
  CHECK(m.check({1e6}).ok());
  CHECK_FALSE(m.check({1.99}).ok());
}

TEST_CASE("cuOpt point check - round-off of large coefficients")  // NOLINT
{
  // 1e15 * x0 - 1e15 * x1 with x0 = x1: exactly 0, and one unit in the
  // last place of x0 moves the row by about 0.2.
  const CpcModel m {
      .col_lb = {0.0, 0.0},
      .col_ub = {10.0, 10.0},
      .row_lb = {0.0},
      .row_ub = {0.0},
      .rows = {{{0, 1e15}, {1, -1e15}}},
  };
  constexpr double eps = std::numeric_limits<double>::epsilon();
  CHECK(m.check({1.0, 1.0}).ok());
  CHECK(m.check({1.0 + eps, 1.0}).ok());
  CHECK_FALSE(m.check({1.0 + 1e-10, 1.0}).ok());
}

TEST_CASE("cuOpt point check - integrality")  // NOLINT
{
  // Big-M row w - 1000 u <= 0, u integer 1e-5 above 1 as cuOpt returned it:
  // the row holds for that value (it would be off by 0.01 with u = 1).
  const CpcModel m {
      .col_lb = {0.0, 0.0},
      .col_ub = {2000.0, 2.0},
      .row_lb = {-cpc_inf},
      .row_ub = {0.0},
      .rows = {{{0, 1.0}, {1, -1000.0}}},
      .integer = true,
  };
  CHECK(m.check({1000.0, 1.0}).ok());
  CHECK(m.check({0.0, 1.0 + 0.9e-5}).ok());
  const auto fractional = m.check({0.0, 0.5});
  CHECK(fractional.refused.fault == CuOptPointFault::integrality);
  CHECK(fractional.refused.index == 1);
  CHECK_FALSE(m.check({0.0, 1.0 + 2e-5}).ok());

  auto continuous = m;
  continuous.integer = false;
  CHECK(continuous.check({1000.0 + 0.009, 1.0 + 0.9e-5}).ok());
  CHECK(continuous.check({1000.0 + 0.009, 1.0}).refused.fault
        == CuOptPointFault::row);
}

TEST_CASE("cuOpt point check - column bounds and sizes")  // NOLINT
{
  const CpcModel m {
      .col_lb = {0.0, 1.0},
      .col_ub = {cpc_inf, 3.0},
      .row_lb = {-cpc_inf},
      .row_ub = {cpc_inf},
      .rows = {{{0, 1.0}, {1, 1.0}}},
  };
  CHECK(m.check({7.0, 3.0}).ok());
  CHECK(m.check({-0.9e-5, 3.0 + 0.9e-5}).ok());
  CHECK_FALSE(m.check({0.0, 3.0 + 2e-5}).ok());
  const auto above = m.check({7.0, 3.5});
  CHECK(above.refused.fault == CuOptPointFault::column_bound);
  CHECK(above.refused.index == 1);
  CHECK(above.refused.violation == doctest::Approx(0.5));
  CHECK(m.check({-0.5, 2.0}).refused.index == 0);

  // A value that is not finite breaks the bounds of its column.
  for (const double v : {cpc_inf, std::numeric_limits<double>::quiet_NaN()}) {
    const auto r = m.check({v, 2.0});
    CHECK(r.refused.fault == CuOptPointFault::column_bound);
    CHECK(r.refused.index == 0);
  }

  CHECK(m.check({1.0}).refused.fault == CuOptPointFault::size);
}

TEST_CASE("cuOpt MIP - termination codes that claim a point")  // NOLINT
{
  CHECK(cuopt_mip_claims_point(1));  // optimal
  CHECK(cuopt_mip_claims_point(8));  // feasible found
  for (const int code : {0, 2, 3, 4, 5, 6, 7, 9, 10, 11}) {
    CAPTURE(code);
    CHECK_FALSE(cuopt_mip_claims_point(code));
  }
  // A numerical error is neither an incumbent nor read at all.
  static_assert(!cuopt_mip_claims_point(k_cuopt_term_numerical_error));
  static_assert(
      !cuopt_termination_has_readable_solution(k_cuopt_term_numerical_error));
}
