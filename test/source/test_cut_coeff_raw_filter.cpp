// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_coeff_raw_filter.cpp
 * @brief     LP-raw (after scaling) filter of cut coefficients:
 *            `lp_matrix_options.cut_coeff_raw_rel_eps`
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Reproduces the CEN daily UC week: a loaded boundary cut
 * `alpha + sum_r wv_r efin_r + sum_g c_g tank_g >= FCF` whose gas-tank
 * terms (1e-7..1e-4 USD/unit) are fine physically (box-weighted they
 * are ~1e-8 of the row) but land at 7e-15..7e-11 of the row maximum in
 * the LP the solver sees, because alpha carries a 1e6 column scale.
 * The LP-raw rule drops them with the validity-preserving relaxation.
 */

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cut_coeff_filter.hpp>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

using namespace gtopt;

namespace
{
constexpr double kRawAlphaScale = 1e6;  ///< auto scale_alpha of the UC case
constexpr double kRawWaterValue = 5e3;  ///< reservoir slope [USD/unit]
constexpr double kRawEfinMax = 2e3;  ///< reservoir box [0, kRawEfinMax]
constexpr double kRawGasSlope = 2e-5;  ///< gas-tank slope [USD/unit]
constexpr double kRawTankMax = 1e6;  ///< gas tank box [0, kRawTankMax]
constexpr double kRawFcf = 5e7;  ///< cut rhs [USD]

struct RawBoxes
{
  std::vector<std::pair<double, double>> bounds;
  std::vector<double> scales;

  [[nodiscard]] auto box(ColIndex col) const -> std::pair<double, double>
  {
    return bounds.at(static_cast<std::size_t>(col));
  }
  [[nodiscard]] double scale(ColIndex col) const
  {
    return scales.at(static_cast<std::size_t>(col));
  }
};

/// alpha (unbounded above), efin, tank — physical boxes and scales.
[[nodiscard]] RawBoxes raw_uc_boxes()
{
  return RawBoxes {
      .bounds =
          {
              {0.0, LinearProblem::DblMax},
              {0.0, kRawEfinMax},
              {0.0, kRawTankMax},
          },
      .scales = {kRawAlphaScale, 1.0, 1.0},
  };
}

/// alpha + kRawWaterValue efin + kRawGasSlope tank >= kRawFcf
[[nodiscard]] SparseRow raw_uc_cut()
{
  SparseRow row {
      .lowb = kRawFcf,
      .uppb = LinearProblem::DblMax,
  };
  row[ColIndex {0}] = 1.0;
  row[ColIndex {1}] = kRawWaterValue;
  row[ColIndex {2}] = kRawGasSlope;
  return row;
}

[[nodiscard]] CutCoeffFilterStats raw_run_filter(SparseRow& row,
                                                 const RawBoxes& b,
                                                 double raw_rel_eps)
{
  return filter_cut_coefficients(
      row,
      [&](ColIndex c) { return b.box(c); },
      1e-8,
      1e-9,
      /*safe_drop=*/true,
      [&](ColIndex c) { return b.scale(c); },
      raw_rel_eps);
}

struct RawUcLp
{
  LinearInterface li;
  ColIndex alpha {};
  ColIndex efin {};
  ColIndex tank {};
};

/// The UC master in miniature: min alpha over efin, tank boxes; alpha
/// with a 1e6 column scale, row-max equilibration, post-build cut phase.
void raw_setup(RawUcLp& m, double raw_rel_eps)
{
  m.alpha = m.li.add_col(SparseCol {
      .lowb = 0.0,
  });
  m.efin = m.li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = kRawEfinMax,
  });
  m.tank = m.li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = kRawTankMax,
  });
  m.li.set_obj_coeff_raw(m.alpha, 1.0);
  m.li.save_base_numrows();
  m.li.set_col_scale(m.alpha, kRawAlphaScale);
  m.li.set_equilibration_method(LpEquilibrationMethod::row_max);
  m.li.set_cut_coeff_raw_rel_eps(raw_rel_eps);
}

[[nodiscard]] SparseRow raw_uc_cut(const RawUcLp& m)
{
  SparseRow row {
      .lowb = kRawFcf,
      .uppb = LinearProblem::DblMax,
  };
  row[m.alpha] = 1.0;
  row[m.efin] = kRawWaterValue;
  row[m.tank] = kRawGasSlope;
  return row;
}

}  // namespace

TEST_CASE("filter_cut_coefficients - LP-raw rule")  // NOLINT
{
  const auto b = raw_uc_boxes();

  SUBCASE("physical rules keep the gas term, the LP-raw rule drops it")
  {
    auto phys = raw_uc_cut();
    const auto st0 = raw_run_filter(phys, b, 0.0);
    CHECK(st0.dropped() == 0);
    CHECK(phys.cmap.size() == 3);

    // Scaled: alpha 1e6, efin 5e3, tank 2e-5 -> 2e-11 of the row max.
    auto row = raw_uc_cut();
    const auto st = raw_run_filter(row, b, 1e-9);
    CHECK(st.dropped_raw == 1);
    CHECK(st.dropped_abs == 0);
    CHECK(st.dropped_rel == 0);
    CHECK(row.cmap.size() == 2);
    CHECK_FALSE(row.cmap.contains(ColIndex {2}));
    // Worst case of 2e-5 * tank over [0, 1e6] is 20 USD.
    CHECK(st.loosening == doctest::Approx(kRawGasSlope * kRawTankMax));
    CHECK(row.lowb == doctest::Approx(kRawFcf - (kRawGasSlope * kRawTankMax)));
  }

  SUBCASE("the relaxed cut accepts every box vertex the original accepts")
  {
    auto row = raw_uc_cut();
    std::ignore = raw_run_filter(row, b, 1e-9);
    const auto original = raw_uc_cut();
    for (const double alpha : {0.0, 1e7, 4e7, 4e7 + 1.0, 5e7}) {
      for (const double efin : {0.0, kRawEfinMax}) {
        for (const double tank : {0.0, kRawTankMax}) {
          const auto act = [&](const SparseRow& r)
          {
            double v = 0.0;
            const std::array<double, 3> x {alpha, efin, tank};
            for (const auto& [col, a] : r.cmap) {
              v += a * x.at(static_cast<std::size_t>(col));
            }
            return v;
          };
          if (act(original) >= original.lowb) {
            CAPTURE(alpha);
            CAPTURE(efin);
            CAPTURE(tank);
            CHECK(act(row) >= row.lowb - 1e-9);
          }
        }
      }
    }
  }

  SUBCASE("never on an unbounded or fixed column")
  {
    // The tiny term sits on alpha (unbounded) / on a pinned column.
    RawBoxes bb = b;
    bb.scales = {1e-20, 1.0, 1.0};
    auto row = raw_uc_cut();
    const auto st = raw_run_filter(row, bb, 1e-9);
    CHECK(st.dropped_raw == 0);
    CHECK(st.kept_unbounded == 1);
    CHECK(row.cmap.size() == 3);

    RawBoxes pinned = b;
    pinned.bounds[2] = {7.0, 7.0};
    auto row2 = raw_uc_cut();
    const auto st2 = raw_run_filter(row2, pinned, 1e-9);
    CHECK(st2.dropped_raw == 0);
    CHECK(row2.cmap.size() == 3);
    CHECK(row2.lowb == doctest::Approx(kRawFcf));
  }

  SUBCASE("threshold: a term above it is kept")
  {
    auto row = raw_uc_cut();
    // 2e-5 / 1e6 = 2e-11: kept under 1e-11.
    const auto st = raw_run_filter(row, b, 1e-11);
    CHECK(st.dropped_raw == 0);
    CHECK(row.cmap.size() == 3);
  }

  SUBCASE("equality row: both sides move out")
  {
    auto row = raw_uc_cut();
    row.uppb = row.lowb;
    std::ignore = raw_run_filter(row, b, 1e-9);
    CHECK(row.lowb == doctest::Approx(kRawFcf - (kRawGasSlope * kRawTankMax)));
    CHECK(row.uppb == doctest::Approx(kRawFcf));
  }
}

TEST_CASE("LinearInterface::add_cut_row - LP-raw cut filter")  // NOLINT
{
  set_cut_coeff_filter_settings({.rel_eps = 1e-9, .safe_drop = true});

  SUBCASE("default on: the scaled-tiny term is dropped, record == install")
  {
    RawUcLp m;
    raw_setup(m, LpMatrixOptions::default_cut_coeff_raw_rel_eps);
    const auto row = m.li.add_cut_row(raw_uc_cut(m), 1e-8);

    REQUIRE(m.li.active_cuts().size() == 1);
    const auto& recorded = m.li.active_cuts().front();
    CHECK(recorded.cmap.size() == 2);
    CHECK_FALSE(recorded.cmap.contains(m.tank));
    CHECK(recorded.lowb
          == doctest::Approx(kRawFcf - (kRawGasSlope * kRawTankMax)));
    // The installed LP row has no tank entry either.
    CHECK(m.li.get_coeff_raw(row, m.tank) == 0.0);
    CHECK(m.li.get_coeff_raw(row, m.efin) != 0.0);

    const auto& tot = m.li.cut_filter_totals();
    CHECK(tot.rows == 1);
    CHECK(tot.rows_changed == 1);
    CHECK(tot.dropped_raw == 1);
    CHECK(tot.max_loosening == doctest::Approx(kRawGasSlope * kRawTankMax));
    CHECK(m.li.cut_drop_watch_count() == 1);

    // LP-raw range of the installed cut: alpha 1, efin 5e3 / 1e6.
    const auto st = m.li.cut_rows_raw_stats();
    CHECK(st.rows == 1);
    CHECK(st.nnz == 2);
    CHECK(st.max_abs == doctest::Approx(1.0));
    CHECK(st.min_abs == doctest::Approx(kRawWaterValue / kRawAlphaScale));
    CHECK(st.ratio() == doctest::Approx(kRawAlphaScale / kRawWaterValue));

    // Raw stats match the solver's own row.
    CHECK(std::abs(m.li.get_coeff_raw(row, m.efin))
          == doctest::Approx(st.min_abs));
  }

  SUBCASE("0 = off: the previous behaviour installs the 2e-11 term")
  {
    RawUcLp m;
    raw_setup(m, 0.0);
    const auto row = m.li.add_cut_row(raw_uc_cut(m), 1e-8);
    REQUIRE(m.li.active_cuts().size() == 1);
    CHECK(m.li.active_cuts().front().cmap.size() == 3);
    CHECK(m.li.active_cuts().front().lowb == doctest::Approx(kRawFcf));
    CHECK(m.li.cut_filter_totals().dropped() == 0);
    const auto st = m.li.cut_rows_raw_stats();
    CHECK(st.nnz == 3);
    CHECK(st.min_abs
          == doctest::Approx(kRawGasSlope / kRawAlphaScale).epsilon(1e-9));
    CHECK(st.ratio() > 1e10);
    CHECK(std::abs(m.li.get_coeff_raw(row, m.tank))
          == doctest::Approx(kRawGasSlope / kRawAlphaScale).epsilon(1e-9));
  }

  SUBCASE("same optimum with and without the filter")
  {
    // min alpha: alpha = FCF - wv efin_max - c tank_max at the box
    // corner, where the relaxation is exact.
    std::array<double, 2> obj {0.0, 0.0};
    for (const std::size_t on : {0UZ, 1UZ}) {
      RawUcLp m;
      raw_setup(m, on != 0 ? 1e-9 : 0.0);
      std::ignore = m.li.add_cut_row(raw_uc_cut(m), 1e-8);
      REQUIRE(m.li.initial_solve().has_value());
      REQUIRE(m.li.is_optimal());
      obj.at(on) = m.li.get_obj_value();
    }
    const double expected = (kRawFcf - (kRawWaterValue * kRawEfinMax)
                             - (kRawGasSlope * kRawTankMax))
        / kRawAlphaScale;
    CHECK(obj[0] == doctest::Approx(expected).epsilon(1e-9));
    CHECK(obj[1] == doctest::Approx(expected).epsilon(1e-9));
  }

  set_cut_coeff_filter_settings({});
}

TEST_CASE("cut_coeff_raw_rel_eps option plumbing")  // NOLINT
{
  CHECK(LpMatrixOptions::default_cut_coeff_raw_rel_eps.value()
        == doctest::Approx(1e-9));
  CHECK(LinearInterface {}.cut_coeff_raw_rel_eps() == doctest::Approx(1e-9));

  const auto unset = daw::json::from_json<LpMatrixOptions>("{}");
  CHECK_FALSE(unset.cut_coeff_raw_rel_eps.has_value());
  const auto off =
      daw::json::from_json<LpMatrixOptions>(R"({"cut_coeff_raw_rel_eps": 0})");
  CHECK(off.cut_coeff_raw_rel_eps.value_or(-1.0) == 0.0);
  const auto rt =
      daw::json::from_json<LpMatrixOptions>(daw::json::to_json(off));
  CHECK(rt.cut_coeff_raw_rel_eps == off.cut_coeff_raw_rel_eps);
  auto merged = LpMatrixOptions {};
  merged.merge(off);
  CHECK(merged.cut_coeff_raw_rel_eps.value_or(-1.0) == 0.0);

  LinearProblem lp("raw_cut_opt");
  std::ignore = lp.add_col(SparseCol {
      .uppb = 1.0,
  });
  CHECK(lp.flatten({}).cut_coeff_raw_rel_eps == doctest::Approx(1e-9));
  LinearProblem lp2("raw_cut_opt_set");
  std::ignore = lp2.add_col(SparseCol {
      .uppb = 1.0,
  });
  const auto flat = lp2.flatten({
      .cut_coeff_raw_rel_eps = 1e-7,
  });
  CHECK(flat.cut_coeff_raw_rel_eps == doctest::Approx(1e-7));
  LinearInterface li;
  li.load_flat(flat);
  CHECK(li.cut_coeff_raw_rel_eps() == doctest::Approx(1e-7));
}
