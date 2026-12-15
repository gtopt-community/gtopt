// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_coeff_filter.cpp
 * @brief     Validity-preserving removal of tiny cut coefficients
 *
 * `filter_cut_coefficients` drops a term a_i x_i that is negligible in
 * absolute (|a_i| < abs_eps) or relative terms (|a_i| range_i below
 * rel_eps times the row maximum) and relaxes the row bound by the
 * term's worst case over the column box, so the cleaned cut accepts
 * every box point the original accepts.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cut_coeff_filter.hpp>
#include <gtopt/linear_interface.hpp>

using namespace gtopt;

namespace
{

struct Box
{
  std::vector<std::pair<double, double>> bounds;

  [[nodiscard]] auto operator()(ColIndex col) const -> std::pair<double, double>
  {
    return bounds.at(static_cast<std::size_t>(col));
  }
};

[[nodiscard]] double row_activity(const SparseRow& row,
                                  const std::vector<double>& x)
{
  double v = 0.0;
  for (const auto& [col, a] : row.cmap) {
    v += a * x.at(static_cast<std::size_t>(col));
  }
  return v;
}

[[nodiscard]] bool accepts(const SparseRow& row, const std::vector<double>& x)
{
  const double v = row_activity(row, x);
  const double tol = 1e-9 * std::max(1.0, std::abs(v));
  return v >= row.lowb - tol && v <= row.uppb + tol;
}

/// Every vertex of the 2-D box accepted by @p original is accepted by
/// @p filtered (the cut was relaxed, never tightened).
void check_valid_at_vertices(const SparseRow& original,
                             const SparseRow& filtered,
                             const Box& box)
{
  const auto& [l0, u0] = box.bounds[0];
  const auto& [l1, u1] = box.bounds[1];
  for (const double x0 : {l0, u0}) {
    for (const double x1 : {l1, u1}) {
      const std::vector<double> x = {x0, x1};
      CAPTURE(x0);
      CAPTURE(x1);
      if (accepts(original, x)) {
        CHECK(accepts(filtered, x));
      }
    }
  }
}

[[nodiscard]] SparseRow make_cut(double a0, double a1, double lowb)
{
  SparseRow row {
      .lowb = lowb,
      .uppb = LinearProblem::DblMax,
  };
  row[ColIndex {0}] = a0;
  row[ColIndex {1}] = a1;
  return row;
}

}  // namespace

TEST_CASE("filter_cut_coefficients - a 1e-11 coefficient")  // NOLINT
{
  const Box box {{{0.0, 100.0}, {0.0, 100.0}}};
  const auto original = make_cut(1.0, 1e-11, 50.0);

  SUBCASE("absolute rule, safe drop: gone, bound relaxed, still valid")
  {
    auto row = original;
    const auto st =
        filter_cut_coefficients(row, box, 1e-8, 0.0, /*safe_drop=*/true);
    CHECK(st.dropped_abs == 1);
    CHECK(row.cmap.size() == 1);
    CHECK_FALSE(row.cmap.contains(ColIndex {1}));
    // lowb' = 50 - max(1e-11 * 0, 1e-11 * 100)
    CHECK(row.lowb == doctest::Approx(50.0 - 1e-9).epsilon(1e-15));
    check_valid_at_vertices(original, row, box);
  }

  SUBCASE("relative rule alone removes it (abs_eps = 0)")
  {
    auto row = original;
    const auto st =
        filter_cut_coefficients(row, box, 0.0, 1e-9, /*safe_drop=*/true);
    CHECK(st.dropped_rel == 1);
    CHECK(row.cmap.size() == 1);
    for (const auto& [col, a] : row.cmap) {
      CHECK(std::abs(a) >= 1e-9);
    }
    check_valid_at_vertices(original, row, box);
  }

  SUBCASE("comparable terms survive the relative rule")
  {
    auto row = make_cut(1.0, 1e-6, 50.0);  // 1e-4 relative: kept
    const auto st =
        filter_cut_coefficients(row, box, 0.0, 1e-9, /*safe_drop=*/true);
    CHECK(st.dropped_rel == 0);
    CHECK(row.cmap.size() == 2);
  }
}

TEST_CASE(  // NOLINT
    "filter_cut_coefficients - plain drop is invalid, safe drop is not")
{
  // 1e-9 * x1 over a huge box contributes up to 100: dropping it plainly
  // cuts off (0, 1e11), a point the original cut accepts.
  const Box box {{{0.0, 100.0}, {0.0, 1e11}}};
  const auto original = make_cut(1.0, 1e-9, 50.0);
  const std::vector<double> x = {0.0, 1e11};
  REQUIRE(accepts(original, x));

  auto plain = original;
  const auto st_plain =
      filter_cut_coefficients(plain, box, 1e-8, 0.0, /*safe_drop=*/false);
  CHECK(st_plain.dropped_unsafe == 1);
  CHECK_FALSE(accepts(plain, x));  // the legacy drop is invalid

  auto safe = original;
  const auto st_safe =
      filter_cut_coefficients(safe, box, 1e-8, 0.0, /*safe_drop=*/true);
  CHECK(st_safe.dropped_abs == 1);
  CHECK(accepts(safe, x));
  check_valid_at_vertices(original, safe, box);
}

TEST_CASE(  // NOLINT
    "filter_cut_coefficients - unbounded columns and both sides")
{
  SUBCASE("a tiny term on an unbounded column is kept by the safe drop")
  {
    const Box box {{{0.0, LinearProblem::DblMax}, {0.0, 100.0}}};
    auto row = make_cut(1e-11, 1.0, 5.0);
    const auto st =
        filter_cut_coefficients(row, box, 1e-8, 1e-9, /*safe_drop=*/true);
    CHECK(st.kept_unbounded == 1);
    CHECK(row.cmap.size() == 2);
  }

  SUBCASE("a range row relaxes both sides")
  {
    const Box box {{{0.0, 100.0}, {-10.0, 10.0}}};
    SparseRow row {
        .lowb = 10.0,
        .uppb = 20.0,
    };
    row[ColIndex {0}] = 1.0;
    row[ColIndex {1}] = -1e-11;
    const auto original = row;
    const auto st =
        filter_cut_coefficients(row, box, 1e-8, 0.0, /*safe_drop=*/true);
    CHECK(st.dropped_abs == 1);
    // term range [-1e-10, 1e-10]: lowb - 1e-10, uppb + 1e-10.
    CHECK(row.lowb == doctest::Approx(10.0 - 1e-10).epsilon(1e-15));
    CHECK(row.uppb == doctest::Approx(20.0 + 1e-10).epsilon(1e-15));
    check_valid_at_vertices(original, row, box);
  }

  SUBCASE("exact zeros are removed without touching the bound")
  {
    const Box box {{{0.0, 100.0}, {0.0, 100.0}}};
    auto row = make_cut(1.0, 0.0, 50.0);
    std::ignore =
        filter_cut_coefficients(row, box, 0.0, 0.0, /*safe_drop=*/true);
    CHECK(row.cmap.size() == 1);
    CHECK(row.lowb == doctest::Approx(50.0));
  }
}

TEST_CASE("LinearInterface::add_cut_row - filter and master kappa")  // NOLINT
{
  // Toy master: min x0 + x1 + 1000 alpha over x in [0, 100]^2,
  // alpha >= 0, plus one optimality-style cut with a 1e-11 term.
  auto solve_with = [&](CutCoeffFilterSettings settings, double eps)
  {
    set_cut_coeff_filter_settings(settings);
    LinearInterface li;
    const auto x0 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    const auto x1 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    const auto alpha = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = LinearProblem::DblMax,
    });
    li.set_obj_coeff_raw(x0, 1.0);
    li.set_obj_coeff_raw(x1, 1.0);
    li.set_obj_coeff_raw(alpha, 1000.0);
    // alpha + x0 + 1e-11 x1 >= 30
    SparseRow cut {
        .lowb = 30.0,
        .uppb = LinearProblem::DblMax,
    };
    cut[alpha] = 1.0;
    cut[x0] = 1.0;
    cut[x1] = 1e-11;
    std::ignore = li.add_cut_row(cut, eps);
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());
    return std::pair {li.get_obj_value(), li.get_kappa()};
  };

  const auto [obj_legacy, kappa_legacy] =
      solve_with({.rel_eps = 0.0, .safe_drop = false}, 0.0);
  const auto [obj_safe, kappa_safe] =
      solve_with({.rel_eps = 1e-9, .safe_drop = true}, 1e-8);
  set_cut_coeff_filter_settings({});

  // Same optimum (x0 = 30 at cost 30 beats alpha at 1000/unit); the
  // filtered master is never worse conditioned.
  CHECK(obj_safe == doctest::Approx(obj_legacy).epsilon(1e-9));
  CHECK(obj_safe == doctest::Approx(30.0).epsilon(1e-9));
  if (kappa_legacy.has_value() && kappa_safe.has_value()) {
    CHECK(*kappa_safe <= *kappa_legacy * (1.0 + 1e-9));
  }

  SUBCASE("filter_cut_row reads the LP's own column box")
  {
    set_cut_coeff_filter_settings({.rel_eps = 1e-9, .safe_drop = true});
    LinearInterface li;
    const auto x0 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    const auto x1 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    SparseRow cut {
        .lowb = 50.0,
        .uppb = LinearProblem::DblMax,
    };
    cut[x0] = 1.0;
    cut[x1] = 1e-11;
    const auto st = li.filter_cut_row(cut, 1e-8);
    set_cut_coeff_filter_settings({});
    CHECK(st.dropped_abs == 1);
    CHECK(cut.cmap.size() == 1);
    CHECK(cut.lowb == doctest::Approx(50.0 - 1e-9).epsilon(1e-15));
  }
}

TEST_CASE(  // NOLINT
    "filter_cut_coefficients - a fixed column is a transient pin, never "
    "dropped")
{
  // Regression (gtopt-93 tanda15): the SDDP alpha column is pinned at
  // [0, 0] until its first cut is installed and only then released.  The
  // relative rule saw a zero-width box (|a| * 0 < rel_eps * ref), dropped
  // alpha from the cut and "relaxed" by a * 0: once the pin was released
  // the cut no longer contained alpha and cut off the master.
  SUBCASE("pure filter: zero-width box kept, not in the reference")
  {
    // alpha in [0, 0] (pinned), x in [0, 100].
    const Box box {{{0.0, 0.0}, {0.0, 100.0}}};
    auto row = make_cut(1.0, -5.0, -100.0);  // alpha - 5 x >= -100
    const auto st =
        filter_cut_coefficients(row, box, 1e-8, 1e-9, /*safe_drop=*/true);
    CHECK(st.dropped_rel == 0);
    CHECK(st.dropped_abs == 0);
    CHECK(row.cmap.size() == 2);
    CHECK(row.lowb == doctest::Approx(-100.0));
  }

  SUBCASE("tiny term on a fixed column kept by the safe absolute rule")
  {
    const Box box {{{3.0, 3.0}, {0.0, 100.0}}};
    auto row = make_cut(1e-11, 1.0, 5.0);
    const auto st =
        filter_cut_coefficients(row, box, 1e-8, 1e-9, /*safe_drop=*/true);
    CHECK(st.kept_unbounded == 1);
    CHECK(row.cmap.size() == 2);
    CHECK(row.lowb == doctest::Approx(5.0));
  }

  SUBCASE(
      "SDDP master: the pinned alpha survives add_cut_row and the "
      "released master stays feasible")
  {
    set_cut_coeff_filter_settings({.rel_eps = 1e-9, .safe_drop = true});
    LinearInterface li;
    const auto x = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
    });
    const auto alpha = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 0.0,  // bootstrap pin
    });
    li.set_obj_coeff_raw(x, 1.0);
    li.set_obj_coeff_raw(alpha, 1.0);
    // alpha >= 200 - 5 x, written as alpha + 5 x >= 200 with x <= 30 so
    // the cut needs alpha > 0.
    li.set_col_upp(x, 30.0);
    SparseRow cut {
        .lowb = 200.0,
        .uppb = LinearProblem::DblMax,
    };
    cut[alpha] = 1.0;
    cut[x] = 5.0;
    std::ignore = li.add_cut_row(cut, 1e-8);
    // Release the pin, as `bound_alpha` does after the first cut.
    li.set_col_upp_raw(alpha, LinearProblem::DblMax);
    set_cut_coeff_filter_settings({});
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());
    // x = 30 (cost 30), alpha = 50: objective 80.
    CHECK(li.get_obj_value() == doctest::Approx(80.0));
    REQUIRE(li.active_cuts().size() == 1);
    CHECK(li.active_cuts().front().cmap.size() == 2);
  }
}

TEST_CASE(  // NOLINT
    "LinearInterface - a bound that widens past a dropped cut term's box is "
    "detected")
{
  // Invariant (cut_coeff_filter.hpp): the relaxation of a dropped term is
  // computed over the column's box at install time and is valid for any
  // later box INSIDE it.  A wider box may break the cut; the LP logs it.
  set_cut_coeff_filter_settings({.rel_eps = 1e-9, .safe_drop = true});
  LinearInterface li;
  const auto x0 = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
  });
  const auto x1 = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
  });
  li.set_obj_coeff_raw(x0, 1.0);
  li.set_obj_coeff_raw(x1, 1.0);
  // x0 - 1e-11 x1 >= 50: the tiny term is dropped, lowb -> 50 - 1e-9.
  SparseRow cut {
      .lowb = 50.0,
      .uppb = LinearProblem::DblMax,
  };
  cut[x0] = 1.0;
  cut[x1] = -1e-11;
  std::ignore = li.add_cut_row(cut, 1e-8);
  set_cut_coeff_filter_settings({});
  REQUIRE(li.active_cuts().size() == 1);
  const auto& installed = li.active_cuts().front();
  CHECK(installed.cmap.size() == 1);
  CHECK(li.cut_drop_watch_count() == 1);

  // The installed cut accepts every box point the original accepts.
  for (const double v0 : {0.0, 50.0, 100.0}) {
    for (const double v1 : {0.0, 100.0}) {
      if (v0 - (1e-11 * v1) >= 50.0) {
        CHECK(v0 >= installed.lowb);
      }
    }
  }

  SUBCASE("narrowing the box is silent")
  {
    li.set_col_upp(x1, 10.0);
    li.set_col_low(x1, 5.0);
    CHECK(li.cut_drop_widen_count() == 0);
  }

  SUBCASE("widening the box is reported once")
  {
    li.set_col_upp(x1, 1e6);
    CHECK(li.cut_drop_widen_count() == 1);
    CHECK(li.cut_drop_watch_count() == 0);
    li.set_col_upp(x1, 1e7);
    CHECK(li.cut_drop_widen_count() == 1);
  }

  SUBCASE("a column whose term was kept is not watched")
  {
    li.set_col_upp(x0, 1e6);
    CHECK(li.cut_drop_widen_count() == 0);
  }
}
