// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_matrix_cache.cpp
 * @brief     Constraint-matrix reads from gtopt's own model data, and
 *            captured (not applied) bound / coefficient writes
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LinearInterface::get_coeff_raw` / `get_rows_raw` serve the structural
 * rows from the flat-LP snapshot plus the recorded coefficient overrides
 * and ask the solver only for rows gtopt does not mirror (cuts, dynamic
 * rows) or when the record is no longer authoritative.  Every check
 * compares against a native clone, which holds no snapshot and therefore
 * reads everything from the solver.
 */

#include <stdexcept>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_write_capture.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] FlatLinearProblem mcache_flat()
{
  LinearProblem lp {"mcache"};
  for (int c = 0; c < 4; ++c) {
    std::ignore = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 10.0 + c,
        .cost = 1.0 + c,
    });
  }
  // r0: x0 + 2 x1 <= 8 ; r1: 3 x1 - x2 >= 1 ; r2: x0 + x2 + 4 x3 = 5
  SparseRow r0 {.lowb = -SparseRow::DblMax, .uppb = 8.0};
  r0[ColIndex {0}] = 1.0;
  r0[ColIndex {1}] = 2.0;
  std::ignore = lp.add_row(std::move(r0));
  SparseRow r1 {.lowb = 1.0, .uppb = SparseRow::DblMax};
  r1[ColIndex {1}] = 3.0;
  r1[ColIndex {2}] = -1.0;
  std::ignore = lp.add_row(std::move(r1));
  SparseRow r2 {.lowb = 5.0, .uppb = 5.0};
  r2[ColIndex {0}] = 1.0;
  r2[ColIndex {2}] = 1.0;
  r2[ColIndex {3}] = 4.0;
  std::ignore = lp.add_row(std::move(r2));
  return lp.flatten({});
}

/// LP loaded and snapshotted as `SystemLP` does under low_memory = off.
[[nodiscard]] LinearInterface mcache_li(const FlatLinearProblem& flat)
{
  LinearInterface li;
  li.load_flat(flat);
  li.save_snapshot(FlatLinearProblem {flat});
  li.save_base_numrows();
  return li;
}

/// Matrix rows of @p li (model data where authoritative) equal the
/// solver's own rows (a native clone has no snapshot).
void mcache_check_agrees(const LinearInterface& li)
{
  const auto nrows = li.get_numrows();
  const auto ncols = li.get_numcols();
  const auto solver = li.clone();
  const auto a = li.get_rows_raw(0, nrows);
  const auto b = solver.get_rows_raw(0, nrows);
  CHECK(b.cached_rows == 0);
  CHECK(b.solver_rows == static_cast<std::size_t>(nrows));
  REQUIRE(a.beg == b.beg);
  CHECK(a.ind == b.ind);
  REQUIRE(a.val.size() == b.val.size());
  for (std::size_t k = 0; k < a.val.size(); ++k) {
    CHECK(a.val[k] == doctest::Approx(b.val[k]));
  }
  for (Index r = 0; r < nrows; ++r) {
    for (Index c = 0; c < ncols; ++c) {
      CAPTURE(r);
      CAPTURE(c);
      CHECK(
          li.get_coeff_raw(RowIndex {r}, ColIndex {c})
          == doctest::Approx(solver.get_coeff_raw(RowIndex {r}, ColIndex {c})));
    }
  }
}

/// Equal bounds: the same infinity, or approximately equal.
[[nodiscard]] bool mcache_same(double a, double b)
{
  return a == b || a == doctest::Approx(b);
}

}  // namespace

TEST_CASE("LinearInterface matrix cache - structural rows")  // NOLINT
{
  const auto flat = mcache_flat();

  SUBCASE("no snapshot: the solver is asked")
  {
    LinearInterface li;
    li.load_flat(flat);
    CHECK_FALSE(li.matrix_cache_authoritative());
    std::ignore = li.get_coeff_raw(RowIndex {0}, ColIndex {1});
    CHECK(li.backend_coeff_reads() == 1);
    const auto rows = li.get_rows_raw(0, li.get_numrows());
    CHECK(rows.cached_rows == 0);
    CHECK(rows.solver_rows == 3);
  }

  auto li = mcache_li(flat);
  REQUIRE(li.matrix_cache_authoritative());

  SUBCASE("as built: no solver read")
  {
    mcache_check_agrees(li);
    CHECK(li.backend_coeff_reads() == 0);
    CHECK(li.backend_row_reads() == 0);
    const auto rows = li.get_rows_raw(0, li.get_numrows());
    CHECK(rows.cached_rows == 3);
    CHECK(rows.solver_rows == 0);
    CHECK(li.get_coeff(RowIndex {2}, ColIndex {3}) == doctest::Approx(4.0));
    CHECK(li.get_coeff_raw(RowIndex {0}, ColIndex {3}) == 0.0);
  }

  SUBCASE("coefficient overrides (change, new entry, zeroed entry)")
  {
    li.set_coeff_raw(RowIndex {0}, ColIndex {1}, 7.5);
    li.set_coeff_raw(RowIndex {1}, ColIndex {0}, 1.25);
    li.set_coeff_raw(RowIndex {2}, ColIndex {2}, 0.0);
    CHECK(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
    CHECK(li.backend_coeff_reads() == 0);
    CHECK(li.get_coeff_raw(RowIndex {0}, ColIndex {1}) == doctest::Approx(7.5));
    CHECK(li.get_coeff_raw(RowIndex {2}, ColIndex {2}) == 0.0);
  }

  SUBCASE("dynamic column with a structural coefficient")
  {
    const auto alpha = li.add_col(SparseCol {.lowb = 0.0, .uppb = 1.0e6});
    li.set_coeff_raw(RowIndex {1}, alpha, -2.0);
    CHECK(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
    CHECK(li.backend_coeff_reads() == 0);
  }

  SUBCASE("cut rows come from the solver, structural rows do not")
  {
    SparseRow cut {.lowb = 2.0, .uppb = SparseRow::DblMax};
    cut[ColIndex {0}] = 1.0;
    cut[ColIndex {3}] = 0.5;
    std::ignore = li.add_row(cut);
    CHECK(li.matrix_cache_authoritative());
    const auto rows = li.get_rows_raw(0, li.get_numrows());
    CHECK(rows.cached_rows == 3);
    CHECK(rows.solver_rows == 1);
    mcache_check_agrees(li);
    // A range of cut rows only (starts past the snapshot's rows).
    const auto only_cut = li.get_rows_raw(3, 4);
    CHECK(only_cut.size() == 1);
    CHECK(only_cut.cached_rows == 0);
    CHECK(only_cut.solver_rows == 1);
    CHECK(only_cut.cols(0).size() == 2);
    // Deleting the cut keeps the structural cache.
    const std::vector<int> del {3};
    li.delete_rows(del);
    CHECK(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
  }

  SUBCASE("bound changes keep the cache")
  {
    li.set_col_upp_raw(ColIndex {0}, 1.0);
    li.set_row_bounds_raw(RowIndex {2}, 4.0, 4.0);
    CHECK(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
  }

  SUBCASE("not authoritative: clear_replay")
  {
    li.set_coeff_raw(RowIndex {0}, ColIndex {1}, 7.5);
    li.clear_replay();
    CHECK_FALSE(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
    CHECK(li.backend_coeff_reads() > 0);
  }

  SUBCASE("not authoritative: a structural row deleted")
  {
    const std::vector<int> del {1};
    li.delete_rows(del);
    CHECK_FALSE(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
  }

  SUBCASE("load_flat after the snapshot: stale until snapshotted again")
  {
    li.load_flat(flat);
    CHECK_FALSE(li.matrix_cache_authoritative());
    li.save_snapshot(FlatLinearProblem {flat});
    CHECK(li.matrix_cache_authoritative());
    mcache_check_agrees(li);
  }

  SUBCASE("compressed snapshot (low_memory = compress)")
  {
    li.set_low_memory(LowMemoryMode::compress);
    li.save_snapshot(FlatLinearProblem {flat});
    li.set_coeff_raw(RowIndex {0}, ColIndex {1}, 7.5);
    li.release_backend();
    li.reconstruct_backend();
    CHECK(li.matrix_cache_authoritative());
    const auto rows = li.get_rows_raw(0, li.get_numrows());
    CHECK(rows.cached_rows == 3);
    CHECK(rows.solver_rows == 0);
    mcache_check_agrees(li);
  }
}

TEST_CASE(
    "LinearInterface write capture - writes recorded, LP untouched")  // NOLINT
{
  const auto flat = mcache_flat();
  auto li = mcache_li(flat);
  const double upp0 = li.get_col_upp_raw()[0];
  const double coef01 = li.get_coeff_raw(RowIndex {0}, ColIndex {1});
  const double rowlb2 = li.get_row_low_raw()[2];

  LpWriteCapture cap;
  {
    const LinearInterface::WriteCaptureScope scope(li, cap);
    CHECK(li.capturing_writes());
    li.set_col_upp_raw(ColIndex {0}, 3.0);
    li.set_col_low_raw(ColIndex {1}, 0.5);
    li.set_row_bounds_raw(RowIndex {2}, 6.0, 6.0);
    li.set_row_upp_raw(RowIndex {0}, 9.0);
    li.set_coeff_raw(RowIndex {0}, ColIndex {1}, -4.0);
    li.set_coeff_raw(RowIndex {1}, ColIndex {3}, 2.5);
    CHECK_THROWS_AS(std::ignore = li.add_row(SparseRow {.lowb = 0.0}),
                    std::logic_error);
    CHECK_THROWS_AS(li.set_obj_coeff_raw(ColIndex {0}, 1.0), std::logic_error);
    CHECK_THROWS_AS(li.delete_rows(std::vector<int> {0}), std::logic_error);
  }
  CHECK_FALSE(li.capturing_writes());

  // Captured, in raw LP units.
  REQUIRE(cap.col_bounds.contains(ColIndex {0}));
  CHECK_FALSE(cap.col_bounds.at(ColIndex {0}).first.has_value());
  CHECK(cap.col_bounds.at(ColIndex {0}).second.value_or(-1.0)
        == doctest::Approx(3.0));
  CHECK(cap.col_bounds.at(ColIndex {1}).first.value_or(-1.0)
        == doctest::Approx(0.5));
  CHECK(cap.row_bounds.at(RowIndex {2}).first.value_or(-1.0)
        == doctest::Approx(6.0));
  CHECK(cap.row_bounds.at(RowIndex {0}).second.value_or(-1.0)
        == doctest::Approx(9.0));
  CHECK(cap.coeffs.size() == 2);
  CHECK(cap.coeffs.at({RowIndex {0}, ColIndex {1}}) == doctest::Approx(-4.0));

  // Not applied: solver, replay record and matrix cache unchanged.
  CHECK(li.get_col_upp_raw()[0] == doctest::Approx(upp0));
  CHECK(li.get_row_low_raw()[2] == doctest::Approx(rowlb2));
  CHECK(li.get_coeff_raw(RowIndex {0}, ColIndex {1})
        == doctest::Approx(coef01));
  CHECK(li.pending_coeffs_size() == 0);
  CHECK(li.matrix_cache_authoritative());
  mcache_check_agrees(li);

  // After the scope, writes apply again.
  li.set_coeff_raw(RowIndex {0}, ColIndex {1}, -4.0);
  CHECK(li.get_coeff_raw(RowIndex {0}, ColIndex {1}) == doctest::Approx(-4.0));
  mcache_check_agrees(li);
}

TEST_CASE("LinearInterface model view - gtopt data only")  // NOLINT
{
  const auto flat = mcache_flat();

  SUBCASE("equals the solver after recorded writes")
  {
    auto li = mcache_li(flat);
    li.set_coeff_raw(RowIndex {0}, ColIndex {1}, 6.5);
    li.set_col_upp_raw(ColIndex {2}, 4.0);
    li.set_row_bounds_raw(RowIndex {2}, 7.0, 7.0);
    li.set_row_upp_raw(RowIndex {0}, 9.5);
    li.set_obj_coeff_raw(ColIndex {3}, 0.25);
    SparseRow cut {.lowb = 2.0, .uppb = SparseRow::DblMax};
    cut[ColIndex {0}] = 1.0;
    cut[ColIndex {3}] = -2.0;
    std::ignore = li.add_row(cut);
    li.record_cut_row(cut);  // as the SDDP cut paths do

    const auto view = li.model_view(1'000);
    if (!view) {
      FAIL(view.error());
    }
    const auto& v = *view;
    REQUIRE(v.has_matrix);
    CHECK(v.ncols == li.get_numcols());
    CHECK(v.nrows == li.get_numrows());
    CHECK(v.flat_nrows == 3);
    const auto collb = li.get_col_low_raw();
    const auto colub = li.get_col_upp_raw();
    const auto obj = li.get_obj_coeff();
    for (std::size_t c = 0; c < v.collb.size(); ++c) {
      CAPTURE(c);
      CHECK(mcache_same(v.collb[c], collb[c]));
      CHECK(mcache_same(v.colub[c], colub[c]));
      CHECK(v.obj[c] == doctest::Approx(obj[c]));
    }
    // Structural rows: raw, as the solver holds them.
    const auto rowlb = li.get_row_low_raw();
    const auto rowub = li.get_row_upp_raw();
    const auto solver = li.clone();
    const auto srows = solver.get_rows_raw(0, 3);
    for (std::size_t r = 0; r < 3; ++r) {
      CAPTURE(r);
      CHECK(mcache_same(v.rowlb[r], rowlb[r]));
      CHECK(mcache_same(v.rowub[r], rowub[r]));
      const auto vc = v.rows.cols(r);
      const auto sc = srows.cols(r);
      REQUIRE(vc.size() == sc.size());
      for (std::size_t k = 0; k < vc.size(); ++k) {
        CHECK(vc[k] == sc[k]);
        CHECK(v.rows.vals(r)[k] == doctest::Approx(srows.vals(r)[k]));
      }
    }
    // The cut: physical units (row scale 1).
    CHECK(v.row_scale[3] == doctest::Approx(1.0));
    CHECK(v.rowlb[3] == doctest::Approx(2.0));
    REQUIRE(v.rows.cols(3).size() == 2);
    CHECK(v.rows.vals(3)[0] * v.row_scale[3]
          == doctest::Approx(1.0 * li.get_col_scale(ColIndex {0})));
    CHECK(v.rows.vals(3)[1]
          == doctest::Approx(-2.0 * li.get_col_scale(ColIndex {3})));
  }

  SUBCASE("matrix skipped above the entry budget")
  {
    auto li = mcache_li(flat);
    const auto view = li.model_view(4);
    REQUIRE(view.has_value());
    CHECK_FALSE(view->has_matrix);
    CHECK(view->rows.size() == 0);
    CHECK(view->collb.size() == 4);
  }

  SUBCASE("released compressed cell: no rebuild, recorded column counted")
  {
    auto li = mcache_li(flat);
    li.set_low_memory(LowMemoryMode::compress);
    li.save_snapshot(FlatLinearProblem {flat});
    li.release_backend();
    REQUIRE(li.is_backend_released());
    // Recorded for the next rebuild, as the SDDP alpha column is.
    li.record_dynamic_col(SparseCol {.lowb = 0.0, .uppb = 100.0, .cost = 1.0});
    const auto view = li.model_view(1'000);
    REQUIRE(view.has_value());
    CHECK(li.is_backend_released());
    CHECK(view->ncols == 5);
    CHECK(view->nrows == 3);
    CHECK(view->colub[4] == doctest::Approx(100.0));
    CHECK(view->rows.size() == 3);
  }

  SUBCASE("an unrecorded row is reported, not guessed")
  {
    auto li = mcache_li(flat);
    SparseRow row {.lowb = 0.0, .uppb = 1.0};
    row[ColIndex {1}] = 1.0;
    std::ignore = li.add_row(row);  // not recorded for the replay
    const auto view = li.model_view(1'000);
    REQUIRE_FALSE(view.has_value());
    CHECK(view.error().find("4 x 4") != std::string::npos);
  }

  SUBCASE("an unmirrored write is reported, not guessed")
  {
    auto li = mcache_li(flat);
    const std::vector<double> costs(4, 2.0);
    li.set_obj_coeffs_raw(costs);
    const auto view = li.model_view(1'000);
    REQUIRE_FALSE(view.has_value());
    CHECK(view.error().find("set_obj_coeffs_raw") != std::string::npos);
  }

  SUBCASE("no snapshot")
  {
    LinearInterface li;
    li.load_flat(flat);
    const auto view = li.model_view(1'000);
    REQUIRE_FALSE(view.has_value());
    CHECK(view.error().find("snapshot") != std::string::npos);
  }
}
