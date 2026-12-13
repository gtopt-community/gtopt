// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_lp_tiny_coeff.cpp
 * @brief     `LpMatrixOptions::drop_tiny_cut_coeffs`: cut-row coefficients
 *            below the LP validator's tiny threshold are dropped with a
 *            valid bound relaxation, in `add_row` and `add_rows` alike.
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Reproduces the SDDP multicut broadcast seen on a Chile–Peru case: a
 * physical cut slope of 3e-6 $/hm³ on a reservoir `efin` column, under
 * an α column scale of 1e5, lands in LP space at 3e-11 (below the
 * validator's 1e-10) and logged one `LP_VALIDATION tiny coefficient`
 * warning per scene LP.  The coefficient is dual noise; the row drops it
 * and moves its finite side by `|a| · max(|x_lo|, |x_up|)` so it stays
 * implied by the original cut.
 */

#include <cmath>
#include <cstddef>
#include <limits>
#include <tuple>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{
constexpr double kInfinity = std::numeric_limits<double>::infinity();
constexpr double kAlphaScale = 1e5;  ///< auto scale_alpha of the case
constexpr double kTinySlope = -3e-6;  ///< physical cut slope [$/hm³]
constexpr double kEmax = 300.0;  ///< efin upper bound [hm³]
constexpr double kCutRhs = 1.0;  ///< physical cut RHS [$]

struct CutLp
{
  LinearInterface li;
  ColIndex alpha {};
  ColIndex efin {};  ///< bounded column [0, kEmax]
  ColIndex free_up {};  ///< column with an infinite upper bound
};

/// α (pivot, scale 1e5), a bounded `efin` and an upper-unbounded column;
/// post-build cut phase with row_max equilibration.
void setup(CutLp& m, bool drop)
{
  m.alpha = m.li.add_col(SparseCol {
      .lowb = 0.0,
  });
  m.efin = m.li.add_col(SparseCol {
      .uppb = kEmax,
  });
  m.free_up = m.li.add_col(SparseCol {});
  m.li.save_base_numrows();
  m.li.set_col_scale(m.alpha, kAlphaScale);
  m.li.set_equilibration_method(LpEquilibrationMethod::row_max);
  m.li.set_drop_tiny_cut_coeffs(drop);
}

/// α − 3e-6·efin [+ 3e-6·free_up] ≥ 1  (α-pivot optimality cut).
[[nodiscard]] SparseRow make_cut(const CutLp& m, bool with_free = false)
{
  SparseRow cut {
      .lowb = kCutRhs,
      .uppb = kInfinity,
      .pivot_col = m.alpha,
  };
  cut[m.alpha] = 1.0;
  cut[m.efin] = kTinySlope;
  if (with_free) {
    cut[m.free_up] = -kTinySlope;
  }
  return cut;
}

/// Relative comparison: plain `doctest::Approx` has an absolute floor of
/// ~1e-5 and would accept 0 for a 3e-11 coefficient.  The scale is the
/// smallest normal double, not 0: doctest tests `|a - v| < eps·(scale +
/// max(|a|, |v|))` strictly, so `scale(0.0)` would reject `0 == rel(0)`.
[[nodiscard]] doctest::Approx rel(double v)
{
  return doctest::Approx(v).epsilon(1e-9).scale(
      std::numeric_limits<double>::min());
}

[[nodiscard]] double row_low_raw(const LinearInterface& li, RowIndex r)
{
  return li.get_row_low_raw()[static_cast<std::size_t>(r)];
}

}  // namespace

TEST_CASE("rel() accepts an exact zero and rejects a tiny nonzero")  // NOLINT
{
  CHECK(0.0 == rel(0.0));
  CHECK(-0.0 == rel(0.0));
  CHECK_FALSE(3e-11 == rel(0.0));
  CHECK_FALSE(0.0 == rel(3e-11));
  CHECK(3e-11 == rel(3e-11));
  CHECK_FALSE(3.0001e-11 == rel(3e-11));
}

TEST_CASE("drop_tiny_cut_coeffs defaults on")  // NOLINT
{
  static_assert(LpMatrixOptions::default_drop_tiny_cut_coeffs);
  CHECK(LinearInterface {}.drop_tiny_cut_coeffs());

  SUBCASE("JSON: unset by default, parsed, round-tripped, merged")
  {
    const auto unset = daw::json::from_json<LpMatrixOptions>("{}");
    CHECK_FALSE(unset.drop_tiny_cut_coeffs.has_value());
    const auto off = daw::json::from_json<LpMatrixOptions>(
        R"({"drop_tiny_cut_coeffs": false})");
    CHECK_FALSE(off.drop_tiny_cut_coeffs.value_or(true));
    const auto rt =
        daw::json::from_json<LpMatrixOptions>(daw::json::to_json(off));
    CHECK(rt.drop_tiny_cut_coeffs == off.drop_tiny_cut_coeffs);
    auto merged = unset;
    merged.merge(off);
    CHECK_FALSE(merged.drop_tiny_cut_coeffs.value_or(true));
  }

  SUBCASE("flatten resolves the option into the flat LP")
  {
    LinearProblem lp("tiny_cut_opt");
    std::ignore = lp.add_col(SparseCol {
        .uppb = 1.0,
    });
    CHECK(lp.flatten({}).drop_tiny_cut_coeffs);
    LinearProblem lp2("tiny_cut_opt_off");
    std::ignore = lp2.add_col(SparseCol {
        .uppb = 1.0,
    });
    CHECK_FALSE(lp2.flatten({
                                .drop_tiny_cut_coeffs = false,
                            })
                    .drop_tiny_cut_coeffs);
  }
}

TEST_CASE(  // NOLINT
    "add_row drops a sub-threshold cut coefficient with a valid relaxation")
{
  CutLp m;
  setup(m, /*drop=*/true);
  const auto r = m.li.add_row(make_cut(m));

  // LP space: α = 1 (pivot), efin = 3e-6 / 1e5 = 3e-11 < 1e-10: dropped.
  CHECK(m.li.get_coeff_raw(r, m.alpha) == doctest::Approx(1.0));
  CHECK(m.li.get_coeff_raw(r, m.efin) == 0.0);
  // lb_LP = 1 / 1e5, relaxed by the worst case of the dropped term over
  // efin ∈ [0, 300]: max(a·0, a·300) with a = −3e-11 is 0, so the
  // bound stays (a negative slope on a nonnegative box only loosens).
  const double expected = kCutRhs / kAlphaScale;
  CHECK(row_low_raw(m.li, r) == doctest::Approx(expected).epsilon(1e-12));
  CHECK(row_low_raw(m.li, r) <= kCutRhs / kAlphaScale);  // weaker = valid

  // Validity: every (α, efin) the original cut admits satisfies the
  // installed row (LP space: α_LP = α / 1e5, efin_LP = efin).
  for (const double efin : {0.0, 150.0, kEmax}) {
    const double alpha_lp = (kCutRhs - (kTinySlope * efin)) / kAlphaScale;
    CHECK(alpha_lp >= row_low_raw(m.li, r));
  }
}

TEST_CASE("add_row keeps a tiny coefficient on an unbounded column")  // NOLINT
{
  CutLp m;
  setup(m, /*drop=*/true);
  const auto r = m.li.add_row(make_cut(m, /*with_free=*/true));
  CHECK(m.li.get_coeff_raw(r, m.efin) == 0.0);  // bounded: dropped
  // free_up has an infinite upper bound: no finite relaxation, kept.
  CHECK(std::abs(m.li.get_coeff_raw(r, m.free_up))
        == rel(std::abs(kTinySlope) / kAlphaScale));
}

TEST_CASE("add_row keeps a tiny coefficient on a ranged row")  // NOLINT
{
  CutLp m;
  setup(m, /*drop=*/true);
  auto cut = make_cut(m);
  cut.uppb = 1e3;  // ranged: no single side to relax
  const auto r = m.li.add_row(cut);
  CHECK(std::abs(m.li.get_coeff_raw(r, m.efin))
        == rel(std::abs(kTinySlope) / kAlphaScale));
}

TEST_CASE("drop_tiny_cut_coeffs = false installs every coefficient")  // NOLINT
{
  CutLp m;
  setup(m, /*drop=*/false);
  const auto r = m.li.add_row(make_cut(m));
  CHECK(m.li.get_coeff_raw(r, m.efin) == rel(kTinySlope / kAlphaScale));
  CHECK(row_low_raw(m.li, r)
        == doctest::Approx(kCutRhs / kAlphaScale).epsilon(1e-12));

  SUBCASE("the bulk path logs the old tiny-coefficient warning")
  {
    gtopt::test::LogCapture logs;
    const std::vector<SparseRow> rows {make_cut(m)};
    m.li.add_rows(rows);
    CHECK(logs.contains("LP_VALIDATION tiny coefficient"));
  }
}

TEST_CASE("add_rows and add_row install the same relaxed cut")  // NOLINT
{
  for (const bool drop : {true, false}) {
    CAPTURE(drop);
    CutLp single;
    setup(single, drop);
    const auto rs = single.li.add_row(make_cut(single));

    CutLp bulk;
    setup(bulk, drop);
    const auto first = bulk.li.get_numrows();
    gtopt::test::LogCapture logs;
    const std::vector<SparseRow> rows {make_cut(bulk)};
    bulk.li.add_rows(rows);
    const RowIndex rb {first};

    CHECK(bulk.li.get_coeff_raw(rb, bulk.alpha)
          == doctest::Approx(single.li.get_coeff_raw(rs, single.alpha)));
    CHECK(bulk.li.get_coeff_raw(rb, bulk.efin)
          == rel(single.li.get_coeff_raw(rs, single.efin)));
    if (drop) {
      // Both paths drop the sub-threshold term outright (no stored 0).
      CHECK(single.li.get_coeff_raw(rs, single.efin) == 0.0);
      CHECK(bulk.li.get_coeff_raw(rb, bulk.efin) == 0.0);
    } else {
      CHECK(bulk.li.get_coeff_raw(rb, bulk.efin)
            == rel(kTinySlope / kAlphaScale));
    }
    CHECK(row_low_raw(bulk.li, rb)
          == doctest::Approx(row_low_raw(single.li, rs)).epsilon(1e-12));
    CHECK(bulk.li.get_row_scale(rb)
          == doctest::Approx(single.li.get_row_scale(rs)));
    // The multicut-broadcast symptom: no tiny-coefficient warning when
    // the coefficient is dropped.
    CHECK(logs.contains("LP_VALIDATION tiny coefficient") == !drop);
  }
}

TEST_CASE("a <= cut relaxes its upper side")  // NOLINT
{
  CutLp m;
  setup(m, /*drop=*/true);
  SparseRow cut {
      .lowb = -kInfinity,
      .uppb = kCutRhs,
      .pivot_col = m.alpha,
  };
  cut[m.alpha] = -1.0;
  cut[m.efin] = kTinySlope;
  const auto r = m.li.add_row(cut);
  CHECK(m.li.get_coeff_raw(r, m.efin) == 0.0);
  const double a_lp = std::abs(kTinySlope) / kAlphaScale;
  CHECK(m.li.get_row_upp_raw()[static_cast<std::size_t>(r)]
        == doctest::Approx((kCutRhs / kAlphaScale) + (a_lp * kEmax))
               .epsilon(1e-12));
}
