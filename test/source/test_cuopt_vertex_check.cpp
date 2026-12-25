// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cuopt_vertex_check.hpp>

using namespace gtopt;

namespace
{

constexpr double inf = std::numeric_limits<double>::infinity();

// minimize    x2
// subject to  x0 +   x1 + x2 >= 1
//             x0 + 2*x1      <= 2
//             x0, x1, x2 >= 0
// The optimal face {x2 = 0, x0 + x1 >= 1, x0 + 2 x1 <= 2} is
// two-dimensional: barrier stops near its analytic centre, crossover must
// return a vertex (at most m = 2 of the 3 columns and 2 rows strictly
// inside their bounds).
struct SmallLp
{
  std::vector<double> col_lb {
      0.0,
      0.0,
      0.0,
  };
  std::vector<double> col_ub {
      inf,
      inf,
      inf,
  };
  std::vector<double> col_obj {
      0.0,
      0.0,
      1.0,
  };
  std::vector<double> row_lb {
      1.0,
      -inf,
  };
  std::vector<double> row_ub {
      inf,
      2.0,
  };

  [[nodiscard]] CuOptVertexCheck check(const std::vector<double>& x,
                                       double reported,
                                       double offset = 0.0) const
  {
    const std::array<double, 2> act {
        x[0] + x[1] + x[2],
        x[0] + (2.0 * x[1]),
    };
    const std::array<double, 2> abs_act {
        std::abs(x[0]) + std::abs(x[1]) + std::abs(x[2]),
        std::abs(x[0]) + std::abs(2.0 * x[1]),
    };
    return cuopt_check_vertex(col_lb,
                              col_ub,
                              col_obj,
                              row_lb,
                              row_ub,
                              act,
                              abs_act,
                              x,
                              offset,
                              reported);
  }
};

}  // namespace

TEST_CASE("cuopt_check_vertex accepts a crossover vertex")  // NOLINT
{
  const SmallLp lp;
  SUBCASE("vertex x0 = 1 (cover tight, capacity slack basic)")
  {
    const auto r = lp.check({1.0, 0.0, 0.0}, 0.0);
    CHECK(r.ok());
    CHECK(r.inside_columns == 1);
    CHECK(r.inside_rows == 1);
  }
  SUBCASE("vertex x0 = 2 (capacity tight)")
  {
    const auto r = lp.check({2.0, 0.0, 0.0}, 0.0);
    CHECK(r.ok());
  }
  SUBCASE("degenerate vertex x1 = 1, both rows tight")
  {
    const auto r = lp.check({0.0, 1.0, 0.0}, 0.0);
    CHECK(r.ok());
    CHECK(r.inside_rows == 0);
  }
  SUBCASE("objective offset is part of c^T x")
  {
    const auto r = lp.check({1.0, 0.0, 0.0}, 5.0, 5.0);
    CHECK(r.ok());
    CHECK(r.objective_from_x == doctest::Approx(5.0));
  }
}

TEST_CASE("cuopt_check_vertex rejects a failed crossover")  // NOLINT
{
  const SmallLp lp;
  SUBCASE("barrier interior point reported as optimal")
  {
    // all three columns and both rows strictly inside: 5 > m = 2
    const auto r = lp.check({0.6, 0.5, 1e-9}, 1e-9);
    CHECK_FALSE(r.vertex);
    CHECK_FALSE(r.ok());
    CHECK(r.feasible);
    CHECK(r.inside_columns + r.inside_rows > r.num_rows);
  }
  SUBCASE("pre-crossover objective with the vertex x")
  {
    // #1093: x is the vertex but the objective is the interior one
    const auto r = lp.check({1.0, 0.0, 0.0}, 1e-6);
    CHECK(r.vertex);
    CHECK_FALSE(r.objective_consistent);
    CHECK_FALSE(r.ok());
  }
  SUBCASE("infeasible point")
  {
    const auto r = lp.check({0.0, 0.0, 0.0}, 0.0);
    CHECK_FALSE(r.feasible);
    CHECK(r.max_violation == doctest::Approx(0.5));
    CHECK_FALSE(r.ok());
  }
  SUBCASE("NaN in x")
  {
    const auto r =
        lp.check({std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0}, 0.0);
    CHECK_FALSE(r.ok());
  }
  SUBCASE("mismatched sizes")
  {
    const std::vector<double> x {
        1.0,
        0.0,
    };
    const std::array<double, 2> act {
        1.0,
        1.0,
    };
    const auto r = cuopt_check_vertex(lp.col_lb,
                                      lp.col_ub,
                                      lp.col_obj,
                                      lp.row_lb,
                                      lp.row_ub,
                                      act,
                                      act,
                                      x,
                                      0.0,
                                      0.0);
    CHECK_FALSE(r.ok());
  }
}

TEST_CASE("cuopt_check_vertex on-bound test is a roundoff floor")  // NOLINT
{
  const SmallLp lp;
  SUBCASE("a nonbasic value 1 ulp-scale off its bound is on the bound")
  {
    const auto r = lp.check({1.0, 1e-16, 0.0}, 0.0);
    CHECK(r.vertex);
  }
  SUBCASE("1e-9 off the bound is strictly inside")
  {
    const auto r = lp.check({1.0, 1e-9, 1e-9}, 1e-9);
    CHECK(r.inside_columns == 3);
    CHECK_FALSE(r.vertex);
  }
  SUBCASE("a free column is on its bound only at 0")
  {
    const std::vector<double> lo {
        -inf,
    };
    const std::vector<double> hi {
        inf,
    };
    const std::vector<double> c {
        0.0,
    };
    const std::vector<double> none {};
    const std::vector<double> at_zero {
        0.0,
    };
    const std::vector<double> off_zero {
        3.0,
    };
    const auto r0 = cuopt_check_vertex(
        lo, hi, c, none, none, none, none, at_zero, 0.0, 0.0);
    CHECK(r0.inside_columns == 0);
    CHECK(r0.ok());
    const auto r1 = cuopt_check_vertex(
        lo, hi, c, none, none, none, none, off_zero, 0.0, 0.0);
    CHECK(r1.inside_columns == 1);
    CHECK_FALSE(r1.vertex);  // m = 0 rows: no basic slot for it
  }
}

TEST_CASE("cuopt vertex check mode parsing")  // NOLINT
{
  CHECK(parse_cuopt_vertex_check_mode("demote")
        == std::optional {CuOptVertexCheckMode::demote});
  CHECK(parse_cuopt_vertex_check_mode("warn")
        == std::optional {CuOptVertexCheckMode::warn});
  CHECK(parse_cuopt_vertex_check_mode("off")
        == std::optional {CuOptVertexCheckMode::off});
  CHECK_FALSE(parse_cuopt_vertex_check_mode("on").has_value());
  CHECK_FALSE(parse_cuopt_vertex_check_mode("").has_value());

  CuOptVertexCheck r;
  r.vertex = false;
  r.num_rows = 2;
  r.inside_columns = 3;
  const auto text = cuopt_vertex_check_message(r, /*demoted=*/true);
  CHECK(text.find("not a verified vertex") != std::string::npos);
  CHECK(text.find("fallback chain") != std::string::npos);
}

TEST_CASE("cuopt vertex check - failed crossover reported OPTIMAL")  // NOLINT
{
  // The plugin's path with a fake solution: cuOpt says OPTIMAL after a
  // failed crossover ("Crossover status: 4") and hands back the barrier
  // interior point.  Row-major sparse rows, as the plugin stores them.
  const SmallLp lp;
  const std::vector<std::map<int, double>> rows {
      {{0, 1.0}, {1, 1.0}, {2, 1.0}},
      {{0, 1.0}, {1, 2.0}},
  };
  const auto check = [&](const std::vector<double>& x, double reported)
  {
    return cuopt_check_vertex_rows(lp.col_lb,
                                   lp.col_ub,
                                   lp.col_obj,
                                   lp.row_lb,
                                   lp.row_ub,
                                   rows,
                                   x,
                                   0.0,
                                   reported);
  };
  const bool optimal = true;

  SUBCASE("interior point: checked and demoted by default")
  {
    REQUIRE(cuopt_vertex_check_applies(/*crossover=*/true, true, optimal));
    const auto r = check({0.6, 0.5, 1e-9}, 1e-9);
    CHECK_FALSE(r.ok());
    CHECK_FALSE(cuopt_vertex_check_keeps(CuOptVertexCheckMode::demote, r));
    CHECK(cuopt_vertex_check_keeps(CuOptVertexCheckMode::warn, r));
    CHECK(cuopt_vertex_check_keeps(CuOptVertexCheckMode::off, r));
  }
  SUBCASE("the crossover vertex is kept")
  {
    const auto r = check({1.0, 0.0, 0.0}, 0.0);
    CHECK(r.ok());
    CHECK(cuopt_vertex_check_keeps(CuOptVertexCheckMode::demote, r));
  }
  SUBCASE("sparse rows agree with the dense activities")
  {
    const auto sparse = check({0.6, 0.5, 1e-9}, 1e-9);
    const auto dense = lp.check({0.6, 0.5, 1e-9}, 1e-9);
    CHECK(sparse.inside_rows == dense.inside_rows);
    CHECK(sparse.inside_columns == dense.inside_columns);
  }
  SUBCASE("only an OPTIMAL claim with crossover and clean reads is checked")
  {
    CHECK_FALSE(cuopt_vertex_check_applies(/*crossover=*/false, true, true));
    CHECK_FALSE(cuopt_vertex_check_applies(true, /*reads_ok=*/false, true));
    CHECK_FALSE(cuopt_vertex_check_applies(true, true, /*optimal=*/false));
  }
}

TEST_CASE(  // NOLINT
    "cuopt vertex check - valid vertices are not demoted (#1214 H8)")
{
  SUBCASE("equality rows and fixed columns off by 1e-9 are not interior")
  {
    // A square basic solve, kappa(B) ~ 1e4: x0, x1 basic (strictly inside
    // [0, 100]), both rows equalities.  The basic solve leaves residuals
    // of 1e-9 on the equalities, well above the roundoff floor
    // 1e3 * eps * (1 + sum |a_ij x_j|) ~ 1e-12, and a fixed column x2 sits
    // 1e-9 off its value.  Two basic columns, m = 2: a vertex.
    const std::vector<double> col_lb {
        0.0,
        0.0,
        5.0,
    };
    const std::vector<double> col_ub {
        100.0,
        100.0,
        5.0,
    };
    const std::vector<double> col_obj {
        1.0,
        1.0,
        0.0,
    };
    const std::vector<double> x {
        1.0,
        2.0,
        5.0 + 1e-9,
    };
    //   1e4 x0 +       x1      = 10002
    //       x0 + (1 + 1e-4) x1 = 3.0002
    const std::vector<std::map<int, double>> rows {
        {{0, 1e4}, {1, 1.0}},
        {{0, 1.0}, {1, 1.0 + 1e-4}},
    };
    const std::vector<double> rhs {
        10002.0 + 1e-9,
        3.0002 - 1e-9,
    };
    const auto r = cuopt_check_vertex_rows(
        col_lb, col_ub, col_obj, rhs, rhs, rows, x, 0.0, 3.0);
    CHECK(r.inside_rows == 0);
    CHECK(r.inside_columns == 2);
    CHECK(r.vertex);
    CHECK(r.feasible);
    CHECK(r.ok());
    CHECK(cuopt_vertex_check_keeps(CuOptVertexCheckMode::demote, r));
  }

  SUBCASE("the check uses the solve's feasible_eps (robust: 1e-4)")
  {
    // engage_robust_solve() loosens feasible_eps to 1e-4; cuOpt then
    // returns a vertex with a 5e-6 bound violation, inside its tolerance.
    const std::vector<double> lo {
        1.0,
    };
    const std::vector<double> hi {
        inf,
    };
    const std::vector<double> c {
        1.0,
    };
    const std::vector<double> none {};
    const std::vector<double> x {
        1.0 - 1e-5,  // violation 1e-5 / (1 + 1) = 5e-6
    };
    const auto robust = cuopt_vertex_tolerances(1e-4);
    CHECK(robust.feasibility == doctest::Approx(1e-4));
    const auto r = cuopt_check_vertex(
        lo, hi, c, none, none, none, none, x, 0.0, 1.0 - 1e-5, robust);
    CHECK(r.max_violation == doctest::Approx(5e-6));
    CHECK(r.feasible);
    // at the default 1e-6 the same point is infeasible ...
    const auto strict = cuopt_check_vertex(
        lo, hi, c, none, none, none, none, x, 0.0, 1.0 - 1e-5);
    CHECK_FALSE(strict.feasible);
    // ... and a robust re-solve warns instead of demoting it
    CHECK(cuopt_vertex_check_effective_mode(CuOptVertexCheckMode::demote,
                                            /*robust=*/true)
          == CuOptVertexCheckMode::warn);
    CHECK(cuopt_vertex_check_effective_mode(CuOptVertexCheckMode::demote,
                                            /*robust=*/false)
          == CuOptVertexCheckMode::demote);
    CHECK(cuopt_vertex_check_effective_mode(CuOptVertexCheckMode::off, true)
          == CuOptVertexCheckMode::off);
    CHECK(cuopt_vertex_check_keeps(
        cuopt_vertex_check_effective_mode(CuOptVertexCheckMode::demote, true),
        strict));
    // unset / non-positive: cuOpt's default; floor 1e-7
    CHECK(cuopt_vertex_tolerances(std::nullopt).feasibility
          == doctest::Approx(1e-6));
    CHECK(cuopt_vertex_tolerances(0.0).feasibility == doctest::Approx(1e-6));
    CHECK(cuopt_vertex_tolerances(1e-9).feasibility == doctest::Approx(1e-7));
  }

  SUBCASE("c^T x with cancellation is summed exactly enough")
  {
    // c^T x = 1e16 + 100 * 1 - 1e16 = 100; a naive double sum drops every
    // +1 against 1e16 (ulp 2) and gets 0, a 99 % "objective mismatch".
    constexpr std::size_t k = 100;
    std::vector<double> c(k + 2, 1.0);
    c.front() = 1e16;
    c.back() = -1e16;
    const std::vector<double> x(k + 2, 1.0);
    const auto& fixed = x;  // every column fixed at 1: no interior
    const std::vector<double> none {};
    const auto r = cuopt_check_vertex(
        fixed, fixed, c, none, none, none, none, x, 0.0, 100.0);
    CHECK(r.objective_from_x == doctest::Approx(100.0));
    CHECK(r.objective_consistent);
    CHECK(r.vertex);
    CHECK(r.ok());
  }
}
