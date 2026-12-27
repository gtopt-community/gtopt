// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_bound.cpp
 * @brief     Proven lower bound: its checks, the gap, the LP dual objective
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstddef>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cuopt_solution_cache.hpp>
#include <gtopt/solver_bound.hpp>

using namespace gtopt;

TEST_CASE("check_solver_bound: refuses what is not a bound")  // NOLINT
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();

  SUBCASE("nothing, not finite, or a solver infinity")
  {
    CHECK_FALSE(check_solver_bound({}, 10.0).bound.has_value());
    for (const double v : {inf, -inf, nan, 1e20, -1e20, 1e50, -1e75}) {
      CAPTURE(v);
      const auto c = check_solver_bound(SolverBound {.value = v}, 10.0);
      CHECK_FALSE(c.bound.has_value());
      CHECK_FALSE(c.above_objective);
    }
  }
  SUBCASE("a bound below the objective is kept as it is")
  {
    const SolverBound b {
        .value = 9.0,
        .from_mip = true,
    };
    const auto c = check_solver_bound(b, 10.0);
    CHECK(c.bound == std::optional {b});
    // No point yet (stopped before the first incumbent): kept.
    CHECK(check_solver_bound(b, {}).bound == std::optional {b});
    CHECK(check_solver_bound(b, nan).bound == std::optional {b});
  }
  SUBCASE("above the objective: round-off is clamped, more is refused")
  {
    const auto near = check_solver_bound(
        SolverBound {
            .value = 1000.0 + 1e-5,
            .from_mip = true,
        },
        1000.0);
    CHECK(near.bound.value_or(SolverBound {}).value == doctest::Approx(1000.0));
    CHECK(near.bound.value_or(SolverBound {.value = 1e9}).value <= 1000.0);
    CHECK_FALSE(near.above_objective);
    for (const bool approximate : {false, true}) {
      const auto far = check_solver_bound(
          SolverBound {
              .value = 1001.0,
              .from_mip = true,
              .approximate = approximate,
          },
          1000.0);
      CHECK_FALSE(far.bound.has_value());
      CHECK(far.above_objective);
    }
  }
  SUBCASE("an unbounded MIP reported optimal with bound 0")
  {
    // min -x - y, x - y = 1, x integer: cuOpt without presolve returned
    // OPTIMAL, bound 0, gap 0 and this objective.
    const auto c = check_solver_bound(
        SolverBound {
            .value = 0.0,
            .from_mip = true,
            .approximate = true,
        },
        -2.0e7);
    CHECK_FALSE(c.bound.has_value());
    CHECK(c.above_objective);
  }
  SUBCASE("interior LP point below its own dual: the smaller one")
  {
    const auto c = check_solver_bound(
        SolverBound {
            .value = -157.0,
            .from_mip = false,
            .approximate = true,
        },
        -192.0);
    CHECK_FALSE(c.above_objective);
    CHECK(c.bound.value_or(SolverBound {}).value == doctest::Approx(-192.0));
  }
}

TEST_CASE("check_solver_bound: the error of an approximate bound")  // NOLINT
{
  const auto error = [](SolverBound b, std::optional<double> objective)
  {
    const auto c = check_solver_bound(b, objective);
    REQUIRE(c.bound.has_value());
    return c.bound.value_or(SolverBound {}).error;
  };

  SUBCASE("an exact bound has none")
  {
    CHECK(error({.value = 900.0}, 1000.0) == doctest::Approx(0.0));
    CHECK(error({.value = 900.0, .error = 5.0}, 1000.0)
          == doctest::Approx(0.0));
  }
  SUBCASE("LP: the distance between the two objectives, on either side")
  {
    CHECK(error({.value = 998.0, .approximate = true}, 1000.0)
          == doctest::Approx(2.0));
    // The bound itself is clamped to 1000; the error is still 2.
    CHECK(error({.value = 1002.0, .approximate = true}, 1000.0)
          == doctest::Approx(2.0));
  }
  SUBCASE("never below the relative floor")
  {
    CHECK(error({.value = 1e6, .approximate = true}, 1e6)
          == doctest::Approx(1.0));
    CHECK(error({.value = 1e6, .approximate = true}, {})
          == doctest::Approx(1.0));
    CHECK(error({.value = 0.0, .approximate = true}, 0.0)
          == doctest::Approx(k_approximate_bound_error));
  }
  SUBCASE("MIP: the gap of the tree is not an error of its bound")
  {
    CHECK(error({.value = 9e5, .from_mip = true, .approximate = true}, 1e6)
          == doctest::Approx(1.0));
  }
  SUBCASE("what the backend knows is added")
  {
    CHECK(error({.value = 998.0, .approximate = true, .error = 3.0}, 1000.0)
          == doctest::Approx(5.0));
  }
}

TEST_CASE("bound_gap: absolute and relative, empty without a bound")  // NOLINT
{
  CHECK_FALSE(bound_gap({}, 1.0).has_value());
  CHECK_FALSE(bound_gap(1.0, {}).has_value());
  CHECK_FALSE(
      bound_gap(std::numeric_limits<double>::quiet_NaN(), 1.0).has_value());

  const auto gap = bound_gap(-200.0, -210.0).value_or(BoundGap {});
  CHECK(gap.abs == doctest::Approx(10.0));
  CHECK(gap.rel.value_or(-1.0) == doctest::Approx(0.05));
  // Never negative.
  CHECK(bound_gap(1.0, 1.5).value_or(BoundGap {.abs = -1.0}).abs
        == doctest::Approx(0.0));
  // A zero objective has a relative gap only when the bound is 0 too.
  CHECK(bound_gap(0.0, 0.0).value_or(BoundGap {}).rel.value_or(-1.0)
        == doctest::Approx(0.0));
  const auto open = bound_gap(0.0, -3.0).value_or(BoundGap {});
  CHECK(open.abs == doctest::Approx(3.0));
  CHECK_FALSE(open.rel.has_value());
}

namespace
{

/// min 2 x + 3 y + 100  s.t.  x + y >= 4,  0 <= x <= 3,  0 <= y <= y_max.
/// Optimum x = 3, y = 1: 109, with row dual 3 and c - A'y = (-1, 0).
struct SbDualCase
{
  double row_upper {std::numeric_limits<double>::infinity()};
  double y_max {std::numeric_limits<double>::infinity()};
  std::vector<double> primal {3.0, 1.0};
  double dual_tol {1e-7};

  [[nodiscard]] std::optional<LpDualBound> bound(
      std::vector<double> row_dual) const
  {
    const std::vector<double> row_lb {4.0};
    const std::vector<double> row_ub {row_upper};
    const std::vector<double> col_lb {0.0, 0.0};
    const std::vector<double> col_ub {3.0, y_max};
    const std::vector<double> cost {2.0, 3.0};
    return lp_dual_objective(
        LpDualPoint {
            .row_lb = row_lb,
            .row_ub = row_ub,
            .col_lb = col_lb,
            .col_ub = col_ub,
            .cost = cost,
            .row_dual = row_dual,
            .primal = primal,
            .offset = 100.0,
            .dual_tol = dual_tol,
        },
        [](auto&& visit)
        {
          visit(std::size_t {0}, std::size_t {0}, 1.0);
          visit(std::size_t {0}, std::size_t {1}, 1.0);
        });
  }
};

constexpr double sb_optimum = 109.0;

/// The value of a bound, or @p none.
[[nodiscard]] double sb_value(const std::optional<LpDualBound>& bound,
                              double none = 1e9)
{
  return bound.value_or(LpDualBound {.value = none}).value;
}

[[nodiscard]] bool sb_estimated(const std::optional<LpDualBound>& bound)
{
  return bound.value_or(LpDualBound {}).estimated;
}

/// min cost_x x + other_cost z  s.t.  x + z >= 0 (dual 0, so d = cost),
/// 0 <= z <= 1, x in [x_lb, x_ub]: the reduced cost of x is given.
struct SbColumnCase
{
  double cost_x {0.0};
  double x_lb {0.0};
  double x_ub {std::numeric_limits<double>::infinity()};
  double x {0.0};
  double other_cost {0.0};

  [[nodiscard]] std::optional<LpDualBound> bound() const
  {
    const std::vector<double> row_lb {0.0};
    const std::vector<double> row_ub {std::numeric_limits<double>::infinity()};
    const std::vector<double> col_lb {x_lb, 0.0};
    const std::vector<double> col_ub {x_ub, 1.0};
    const std::vector<double> cost {cost_x, other_cost};
    const std::vector<double> row_dual {0.0};
    const std::vector<double> primal {x, 0.0};
    return lp_dual_objective(
        LpDualPoint {
            .row_lb = row_lb,
            .row_ub = row_ub,
            .col_lb = col_lb,
            .col_ub = col_ub,
            .cost = cost,
            .row_dual = row_dual,
            .primal = primal,
            .offset = 100.0,
        },
        [](auto&& visit)
        {
          visit(std::size_t {0}, std::size_t {0}, 1.0);
          visit(std::size_t {0}, std::size_t {1}, 1.0);
        });
  }
};

}  // namespace

TEST_CASE("lp_dual_objective: any row dual gives a lower bound")  // NOLINT
{
  const SbDualCase lp;
  CHECK(sb_value(lp.bound({3.0})) == doctest::Approx(sb_optimum));
  CHECK_FALSE(sb_estimated(lp.bound({3.0})));
  // A worse dual point is a weaker bound, not an error.
  CHECK(sb_value(lp.bound({2.0})) == doctest::Approx(108.0));
  CHECK(sb_value(lp.bound({0.0})) == doctest::Approx(100.0));
  // Every column bounded: valid for whatever dual, however wrong.
  const SbDualCase boxed {.y_max = 10.0};
  for (const double y : {-50.0, -1.0, 0.5, 2.9, 3.0, 3.1, 7.0, 1e4}) {
    CAPTURE(y);
    const auto value = boxed.bound({y});
    REQUIRE(value.has_value());
    CHECK(sb_value(value) <= sb_optimum + 1e-9);
    CHECK_FALSE(sb_estimated(value));
  }
  // Sizes that do not match, and NaN.
  CHECK_FALSE(lp.bound({}).has_value());
  CHECK_FALSE(lp.bound({3.0, 0.0}).has_value());
  CHECK_FALSE(SbDualCase {.primal = {3.0}}.bound({3.0}).has_value());
  CHECK_FALSE(lp.bound({std::numeric_limits<double>::quiet_NaN()}).has_value());
}

TEST_CASE("lp_dual_objective: a row dual of the wrong sign")  // NOLINT
{
  // Infinite side: the dual counts as 0, still a valid bound (x = y = 0).
  CHECK(sb_value(SbDualCase {}.bound({-1.0})) == doctest::Approx(100.0));
  // Finite side: priced there, 100 - 20 = 80, and not at the side nearest
  // to the primal (100 - 4 = 96).
  CHECK(sb_value(SbDualCase {.row_upper = 20.0}.bound({-1.0}))
        == doctest::Approx(80.0));
}

TEST_CASE("lp_dual_objective: reduced costs that are not c - A'y")  // NOLINT
{
  // A first-order solve at a loose tolerance: row dual 3.01, and reduced
  // costs (-1, 0) reported by the solver, 0.01 away from c - A'y.  Priced
  // with those: 100 + 3.01 * 4 - 1 * 3 = 109.04, ABOVE the optimum.
  constexpr double y = 3.01;
  constexpr double with_solver_costs = 100.0 + (y * 4.0) - (1.0 * 3.0);
  CHECK(with_solver_costs > sb_optimum);
  // With d = (-1.01, -0.01): 100 + 12.04 - 3.03 - 0.1.
  CHECK(sb_value(SbDualCase {.y_max = 10.0}.bound({y}))
        == doctest::Approx(108.91));
  // y unbounded: -0.01 is no round-off, nothing is proven, not even for a
  // solver tolerance that would allow it.
  CHECK_FALSE(SbDualCase {}.bound({y}).has_value());
  CHECK_FALSE(SbDualCase {.dual_tol = 1e-2}.bound({y}).has_value());
}

TEST_CASE("lp_dual_objective: a small wrong sign without a side")  // NOLINT
{
  // d_y = -1e-7 with y unbounded, inside 1e-7 times the scale 1 + 3 + 3.
  // Ignoring it would give 109 + 1e-7; twice its value is charged.
  constexpr double y = 3.0 + 1e-7;
  const auto value = SbDualCase {}.bound({y});
  REQUIRE(value.has_value());
  CHECK(sb_value(value) <= sb_optimum);
  CHECK(sb_value(value) == doctest::Approx(sb_optimum).epsilon(1e-8));
  // The point is a vertex, the bound is an estimate all the same.
  CHECK(sb_estimated(value));
  // Without a primal point there is nothing to charge: no bound.
  CHECK_FALSE(SbDualCase {.primal = {}}.bound({y}).has_value());
}

TEST_CASE("lp_dual_objective: round-off is charged and not reported")  // NOLINT
{
  // About 1000 units of epsilon, against a scale of 7.
  constexpr double y = 3.0 + (1000.0 * std::numeric_limits<double>::epsilon());
  const auto value = SbDualCase {}.bound({y});
  REQUIRE(value.has_value());
  CHECK(sb_value(value) == doctest::Approx(sb_optimum).epsilon(1e-12));
  CHECK_FALSE(sb_estimated(value));

  // Both sides of the threshold, on a column of scale 1.
  constexpr double unit =
      k_bound_roundoff_units * std::numeric_limits<double>::epsilon();
  const auto below = SbColumnCase {.cost_x = -0.5 * unit}.bound();
  REQUIRE(below.has_value());
  CHECK_FALSE(sb_estimated(below));
  const auto above = SbColumnCase {.cost_x = -2.0 * unit}.bound();
  REQUIRE(above.has_value());
  CHECK(sb_estimated(above));
}

TEST_CASE("lp_dual_objective: an unbounded column that is 0")  // NOLINT
{
  // x = 0 here, but its reduced cost is negative: the optimum may use it.
  const auto small = SbColumnCase {.cost_x = -5e-8}.bound();
  REQUIRE(small.has_value());
  CHECK((100.0 - sb_value(small)) * 1e7 == doctest::Approx(1.0).epsilon(1e-4));
  CHECK(sb_estimated(small));
  // The error is what was charged.
  CHECK(small.value_or(LpDualBound {}).error * 1e7 == doctest::Approx(1.0));
  // A larger value of x is charged as it is.
  const auto used = SbColumnCase {.cost_x = -5e-8, .x = 1000.0}.bound();
  REQUIRE(used.has_value());
  CHECK((100.0 - sb_value(used)) * 1e4 == doctest::Approx(1.0).epsilon(1e-4));
  // Beyond the tolerance: no bound.
  CHECK_FALSE(SbColumnCase {.cost_x = -1e-3}.bound().has_value());
}

TEST_CASE("lp_dual_objective: a cost elsewhere changes nothing")  // NOLINT
{
  // 1e-3 would be inside 1e-7 * max|c| with a penalty cost of 1e6.
  for (const double other : {0.0, 1.0, 1e6, 1e12}) {
    CAPTURE(other);
    CHECK_FALSE(SbColumnCase {.cost_x = -1e-3, .other_cost = other}
                    .bound()
                    .has_value());
    const auto small =
        SbColumnCase {.cost_x = -5e-8, .other_cost = other}.bound();
    REQUIRE(small.has_value());
    CHECK(sb_estimated(small));
  }
}

TEST_CASE("lp_dual_objective: an infinite lower side")  // NOLINT
{
  // Mirrored: d > 0 selects the lower side, which is -infinity.
  constexpr double inf = std::numeric_limits<double>::infinity();
  const auto small =
      SbColumnCase {.cost_x = 5e-8, .x_lb = -inf, .x_ub = 0.0}.bound();
  REQUIRE(small.has_value());
  CHECK((100.0 - sb_value(small)) * 1e7 == doctest::Approx(1.0).epsilon(1e-4));
  CHECK(sb_estimated(small));
  const SbColumnCase large {.cost_x = 1e-3, .x_lb = -inf, .x_ub = 0.0};
  CHECK_FALSE(large.bound().has_value());
  // The finite side is exact, whatever the size of d.
  const auto exact =
      SbColumnCase {.cost_x = -1e-3, .x_lb = -inf, .x_ub = 0.0}.bound();
  CHECK(sb_value(exact) == doctest::Approx(100.0));
  CHECK(exact.value_or(LpDualBound {.error = 1.0}).error
        == doctest::Approx(0.0));
  CHECK_FALSE(sb_estimated(exact));
}

TEST_CASE("cuOpt LP bound comes from the duals, not from the primal")
// NOLINT
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  const std::vector<std::vector<std::pair<int, double>>> rows {
      {
          {0, 1.0},
          {1, 1.0},
      },
  };
  const std::vector<double> row_lb {4.0};
  const std::vector<double> row_ub {inf};
  const std::vector<double> col_lb {0.0, 0.0};
  const std::vector<double> col_ub {3.0, inf};
  const std::vector<double> cost {2.0, 3.0};
  CuOptSolutionCache cache;
  const auto bound = [&]
  {
    return cache.lp_bound(
        rows, row_lb, row_ub, col_lb, col_ub, cost, /*obj_offset=*/100.0);
  };

  // No duals: no bound.
  CHECK_FALSE(bound().has_value());

  cache.primal = {3.0, 1.0};
  cache.dual = {3.0};
  cache.obj = 109.0;
  const auto exact = bound().value_or(SolverBound {.approximate = true});
  CHECK(exact.value == doctest::Approx(109.0));
  CHECK_FALSE(exact.from_mip);
  CHECK_FALSE(exact.approximate);

  // The same vertex with round-off beyond the units allowed, on the column
  // without an upper side: the gap is closed, the bound is an estimate.
  cache.dual = {3.0 + 1e-8};
  const auto estimated = bound().value_or(SolverBound {});
  CHECK(estimated.value == doctest::Approx(109.0));
  CHECK_FALSE(duality_gap_is_open(cache.obj, estimated.value));
  CHECK(estimated.approximate);

  // An end at the relaxed tolerances is approximate whatever the gap.
  cache.dual = {3.0};
  cache.relaxed_tolerance = true;
  const auto relaxed = bound().value_or(SolverBound {});
  CHECK(relaxed.value == doctest::Approx(109.0));
  CHECK(relaxed.approximate);
  cache.relaxed_tolerance = false;
  CHECK_FALSE(bound().value_or(SolverBound {.approximate = true}).approximate);
  cache.relaxed_tolerance.reset();
  CHECK_FALSE(bound().value_or(SolverBound {.approximate = true}).approximate);

  // "Optimal" at a loose tolerance: the primal objective is not the bound.
  cache.dual = {2.0};
  cache.obj = 108.9;
  const auto loose = bound().value_or(SolverBound {});
  CHECK(loose.value == doctest::Approx(108.0));
  CHECK(loose.approximate);

  // Duals that leave a negative reduced cost on an unbounded column.
  cache.dual = {3.5};
  CHECK_FALSE(bound().has_value());
}
