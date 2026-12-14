// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_dominance_filter.cpp
 * @brief     Unit tests of the exact SDDP cut-dominance tests
 * ("fase A": §3.1 box, §3.2 parallel,
 *           §3.3 orthant)
 * @date      Sat Dec 12 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The tests exercise the pure free functions of
 * `gtopt/cut_dominance_filter.hpp` without any LP: the box test margin
 * is hand-computed per case, the parallel test covers the slope hash +
 * exact verification, and the guards (different pivot, non-unit α,
 * unboxed coordinate) must each make the pair "not comparable" — the
 * conservative outcome that keeps both cuts.
 */

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cut_dominance_filter.hpp>

#include "require_value.hpp"

namespace
{

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

using gtopt::ColIndex;
using gtopt::DominanceCutView;
using gtopt::StoredCut;

/// Build a normalised optimality cut exactly as the SDDP backward pass
/// stores it: `α + Σ (−π_i)·x_i ≥ rhs` with α = 1.0 on @p pivot_col.
[[nodiscard]] auto make_stored_cut(
    double rhs,
    ColIndex pivot_col,
    std::vector<std::pair<ColIndex, double>> coefficients) -> StoredCut
{
  // Production coefficients come from a flat_map and are sorted by
  // column; keep that invariant here (the merge walks both spans).
  coefficients.emplace_back(pivot_col, 1.0);
  std::ranges::sort(coefficients, {}, &std::pair<ColIndex, double>::first);
  StoredCut cut {};
  cut.type = gtopt::CutType::Optimality;
  cut.rhs = rhs;
  cut.pivot_col = pivot_col;
  cut.coefficients = std::move(coefficients);
  return cut;
}

/// View of a stored cut (unit-α guard + slope conversion).
[[nodiscard]] auto view_of(const StoredCut& cut,
                           std::vector<std::pair<ColIndex, double>>& sink)
    -> DominanceCutView
{
  auto view = gtopt::make_dominance_cut_view(cut, sink);
  return gtopt::test_support::require_value(view);
}

/// Box lookup over a tiny sorted-by-hand table: every listed coordinate
/// is finite; anything else is unbounded (makes the pair not comparable
/// whenever a slope differs there).
[[nodiscard]] auto box_of(
    std::initializer_list<std::pair<ColIndex, std::pair<double, double>>>
        entries)
{
  return [boxes = std::vector<std::pair<ColIndex, std::pair<double, double>>>(
              entries)](ColIndex col) -> std::pair<double, double>
  {
    for (const auto& [c, box] : boxes) {
      if (c == col) {
        return box;
      }
    }
    // No box on this column: not-a-finite-box ⇒ the pair is not
    // comparable (see `box_dominance_margin`).
    const auto inf = std::numeric_limits<double>::infinity();
    return {inf, inf};
  };
}

}  // namespace

TEST_CASE("cut dominance - stored cut converts to Q̂ slopes")  // NOLINT
{
  // Stored row: α − 2.5·x_7 ≥ 3.0  ⇒  Q̂ piece 3.0 + 2.5·x_7.
  const auto cut = make_stored_cut(3.0, ColIndex {100}, {{ColIndex {7}, -2.5}});
  std::vector<std::pair<ColIndex, double>> sink {};
  const auto view = view_of(cut, sink);
  CHECK(view.rhs == 3.0);
  CHECK(view.pivot_col == ColIndex {100});
  REQUIRE(view.slopes.size() == 1);
  CHECK(view.slopes[0].first == ColIndex {7});
  CHECK(view.slopes[0].second == 2.5);  // sign flipped vs the stored coeff
}

TEST_CASE("cut dominance - non-unit alpha is not dominance-testable")  // NOLINT
{
  StoredCut cut {};
  cut.pivot_col = ColIndex {100};
  cut.coefficients = {{ColIndex {100}, 0.5}, {ColIndex {7}, -1.0}};
  std::vector<std::pair<ColIndex, double>> sink {};
  CHECK_FALSE(gtopt::make_dominance_cut_view(cut, sink).has_value());

  StoredCut no_pivot {};
  no_pivot.coefficients = {{ColIndex {7}, -1.0}};
  CHECK_FALSE(gtopt::make_dominance_cut_view(no_pivot, sink).has_value());
}

TEST_CASE("cut dominance - §3.1 box margin with mixed slopes")  // NOLINT
{
  const ColIndex pivot {100};
  const auto bounds =
      box_of({{ColIndex {1}, {0.0, 10.0}}, {ColIndex {2}, {0.0, 10.0}}});

  SUBCASE("k dominates j: margin >= 0")
  {
    // π_k = {1: 1.0, 2: 0.5}, rhs 20;  π_j = {1: 0.5}, rhs 5.
    const auto k = make_stored_cut(
        20.0, pivot, {{ColIndex {1}, -1.0}, {ColIndex {2}, -0.5}});
    const auto j = make_stored_cut(5.0, pivot, {{ColIndex {1}, -0.5}});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    // δ = 15 + min(0.5·0, 0.5·10) + min(0.5·0, 0.5·10) = 15.
    const auto margin =
        gtopt::box_dominance_margin(view_of(k, sk), view_of(j, sj), bounds);
    REQUIRE(margin.has_value());
    CHECK(margin.value_or(kNaN) == doctest::Approx(15.0));
    CHECK(margin.value_or(kNaN) >= -1e-7);  // k dominates j on the box
  }

  SUBCASE("no dominance: crossing cuts")
  {
    // k: rhs 0, π {1: 1};  j: rhs 100, π {1: 0};  box [0, 1000].
    // δ(k,j) = −100 + min(1·0, 1·1000) = −100 < 0 (j wins at the x=0
    // vertex);  δ(j,k) = 100 + min(−1000, 0) = −900 < 0 (k wins for
    // large x).  Neither dominates — the max is piecewise.
    const auto wide = box_of({{ColIndex {1}, {0.0, 1000.0}}});
    const auto k = make_stored_cut(0.0, pivot, {{ColIndex {1}, -1.0}});
    const auto j = make_stored_cut(100.0, pivot, {});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    const auto mkj =
        gtopt::box_dominance_margin(view_of(k, sk), view_of(j, sj), wide);
    REQUIRE(mkj.has_value());
    CHECK(mkj.value_or(kNaN) < -1e-7);
    const auto mjk =
        gtopt::box_dominance_margin(view_of(j, sj), view_of(k, sk), wide);
    REQUIRE(mjk.has_value());
    CHECK(mjk.value_or(kNaN) < -1e-7);
  }

  SUBCASE("one vertex breaks dominance")
  {
    // k: rhs 0, π {1: 1};  j: rhs −5, π {1: 2};  box [0, 10].
    // δ(k,j) = 5 + min(−1·0, −1·10) = −5 < 0 — j beats k at x = 10.
    const auto bounds10 = box_of({{ColIndex {1}, {0.0, 10.0}}});
    const auto k = make_stored_cut(0.0, pivot, {{ColIndex {1}, -1.0}});
    const auto j = make_stored_cut(-5.0, pivot, {{ColIndex {1}, -2.0}});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    const auto margin =
        gtopt::box_dominance_margin(view_of(k, sk), view_of(j, sj), bounds10);
    REQUIRE(margin.has_value());
    CHECK(margin.value_or(kNaN) < -1e-7);
  }

  SUBCASE("tolerance absorbs roundoff")
  {
    // Identical empty-slope cuts (α-only rows): δ = rhs_k − rhs_j.
    const auto k = make_stored_cut(-5e-8, pivot, {});
    const auto j = make_stored_cut(0.0, pivot, {});
    const auto no_box = box_of({});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    const auto vk = view_of(k, sk);
    const auto vj = view_of(j, sj);
    // δ = −5e-8 ≥ −1e-7 → dominated within tolerance …
    const auto loose = gtopt::box_dominance_margin(vk, vj, no_box);
    REQUIRE(loose.has_value());
    CHECK(loose.value_or(kNaN) >= -1e-7);
    // … and strictly not with a zero tolerance.
    CHECK(loose.value_or(kNaN) < 0.0);
  }

  SUBCASE("different pivot is never comparable")
  {
    const auto k = make_stored_cut(10.0, ColIndex {100}, {});
    const auto j = make_stored_cut(0.0, ColIndex {200}, {});
    const auto no_box = box_of({});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    CHECK_FALSE(
        gtopt::box_dominance_margin(view_of(k, sk), view_of(j, sj), no_box)
            .has_value());
  }

  SUBCASE("unboxed differing coordinate is not comparable")
  {
    // k has a slope on col 3 with no box entry: the box minimum of the
    // difference is unbounded below, so the pair must stay.
    const auto k =
        make_stored_cut(10.0, ColIndex {100}, {{ColIndex {3}, -1.0}});
    const auto j = make_stored_cut(0.0, ColIndex {100}, {});
    const auto no_box = box_of({});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    CHECK_FALSE(
        gtopt::box_dominance_margin(view_of(k, sk), view_of(j, sj), no_box)
            .has_value());
  }
}

TEST_CASE("cut dominance - §3.2 exact parallelism")  // NOLINT
{
  const ColIndex pivot {100};
  const auto k = make_stored_cut(5.0, pivot, {{ColIndex {1}, -1.0}});
  const auto j = make_stored_cut(3.0, pivot, {{ColIndex {1}, -1.0}});
  const auto other = make_stored_cut(9.0, pivot, {{ColIndex {1}, -1.5}});
  std::vector<std::pair<ColIndex, double>> sk {};
  std::vector<std::pair<ColIndex, double>> sj {};
  std::vector<std::pair<ColIndex, double>> so {};
  const auto vk = view_of(k, sk);
  const auto vj = view_of(j, sj);
  const auto vo = view_of(other, so);

  CHECK(gtopt::exactly_parallel(vk, vj));
  CHECK(gtopt::slope_pattern_hash(vk.slopes)
        == gtopt::slope_pattern_hash(vj.slopes));
  CHECK_FALSE(gtopt::exactly_parallel(vk, vo));

  SUBCASE("intercept decides within a parallel family")
  {
    // rhs_k = 5 ≥ rhs_j = 3 − tol ⇒ k dominates j on the whole space.
    CHECK(vk.rhs >= vj.rhs - 1e-7);
    CHECK_FALSE(vj.rhs >= vk.rhs - 1e-7);
  }

  SUBCASE("slope hash is order-sensitive and pivot-independent")
  {
    // Different support → different bucket in practice; the exact test
    // is what guards against collisions, so only assert that.
    const auto shifted = make_stored_cut(5.0, pivot, {{ColIndex {2}, -1.0}});
    std::vector<std::pair<ColIndex, double>> ss {};
    const auto vs = view_of(shifted, ss);
    CHECK_FALSE(gtopt::exactly_parallel(vk, vs));
  }
}

TEST_CASE("cut dominance - §3.3 orthant dominance")  // NOLINT
{
  const ColIndex pivot {100};
  SUBCASE("dominates on the non-negative orthant")
  {
    const auto k = make_stored_cut(
        2.0, pivot, {{ColIndex {1}, -1.0}, {ColIndex {2}, -1.0}});
    const auto j = make_stored_cut(
        1.0, pivot, {{ColIndex {1}, -0.5}, {ColIndex {2}, -0.5}});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    CHECK(gtopt::ortant_dominates(view_of(k, sk), view_of(j, sj), 1e-7));
  }

  SUBCASE("one worse slope coordinate defeats it")
  {
    const auto k = make_stored_cut(
        2.0, pivot, {{ColIndex {1}, -1.0}, {ColIndex {2}, -0.4}});
    const auto j = make_stored_cut(
        1.0, pivot, {{ColIndex {1}, -0.5}, {ColIndex {2}, -0.5}});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    CHECK_FALSE(gtopt::ortant_dominates(view_of(k, sk), view_of(j, sj), 1e-7));
  }

  SUBCASE("lower rhs defeats it")
  {
    const auto k = make_stored_cut(0.5, pivot, {{ColIndex {1}, -1.0}});
    const auto j = make_stored_cut(1.0, pivot, {{ColIndex {1}, -0.5}});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    CHECK_FALSE(gtopt::ortant_dominates(view_of(k, sk), view_of(j, sj), 1e-7));
  }

  SUBCASE("support outside j counts: negative slope in k is fine")
  {
    // k adds a coordinate j does not have, with π_ki ≥ 0 — still
    // dominating (contribution of a non-negative slope over x_i ≥ 0).
    const auto k = make_stored_cut(
        2.0, pivot, {{ColIndex {1}, -1.0}, {ColIndex {3}, 0.25}});
    const auto j = make_stored_cut(1.0, pivot, {{ColIndex {1}, -0.5}});
    std::vector<std::pair<ColIndex, double>> sk {};
    std::vector<std::pair<ColIndex, double>> sj {};
    CHECK(gtopt::ortant_dominates(view_of(k, sk), view_of(j, sj), 1e-7));
  }
}
