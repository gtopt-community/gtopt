/**
 * @file      lp_write_capture.hpp
 * @brief     Model-data views of an LP: captured writes and sparse rows
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LpWriteCapture` collects the bound / right-hand-side / coefficient
 * writes that `LinearInterface` setters would send to the solver, without
 * sending them (`LinearInterface::WriteCaptureScope`).  A reader that
 * needs "this LP after some element-level update" (e.g. the SDDP cut
 * oracle applying a backward aperture) then reads the unchanged LP from
 * gtopt's own model data and overlays the capture, instead of cloning the
 * solver problem and asking the solver for every entry.
 *
 * `LpRawRows` is a CSR block of constraint-matrix rows in raw LP units,
 * as returned by `LinearInterface::get_rows_raw`.
 */

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

/// Bound / RHS / coefficient writes captured instead of being applied.
/// Values are raw LP units, bounds already normalised to the solver's
/// infinity (exactly what the backend would have stored).
struct LpWriteCapture
{
  /// Column bounds: (lower, upper); an unset side keeps the LP's value.
  std::map<ColIndex, std::pair<std::optional<double>, std::optional<double>>>
      col_bounds {};
  /// Row bounds: (lower, upper); an unset side keeps the LP's value.
  std::map<RowIndex, std::pair<std::optional<double>, std::optional<double>>>
      row_bounds {};
  /// Matrix coefficients (last write wins; 0 removes the entry).
  std::map<std::pair<RowIndex, ColIndex>, double> coeffs {};

  [[nodiscard]] bool empty() const noexcept
  {
    return col_bounds.empty() && row_bounds.empty() && coeffs.empty();
  }

  void clear() noexcept
  {
    col_bounds.clear();
    row_bounds.clear();
    coeffs.clear();
  }
};

/// Rows `[first, first + size())` of a constraint matrix, CSR, raw LP
/// units.  Column indices ascend inside each row; no explicit zeros.
struct LpRawRows
{
  std::vector<std::size_t> beg {0};
  std::vector<int> ind {};
  std::vector<double> val {};
  /// Rows served from gtopt's own model data (snapshot + replay record).
  std::size_t cached_rows {0};
  /// Rows read back from the solver (not mirrored by gtopt).
  std::size_t solver_rows {0};

  [[nodiscard]] std::size_t size() const noexcept { return beg.size() - 1; }

  [[nodiscard]] std::span<const int> cols(std::size_t r) const noexcept
  {
    return std::span {ind}.subspan(beg[r], beg[r + 1] - beg[r]);
  }

  [[nodiscard]] std::span<const double> vals(std::size_t r) const noexcept
  {
    return std::span {val}.subspan(beg[r], beg[r + 1] - beg[r]);
  }
};

/// One LP as gtopt built and changed it, from gtopt's own data only (the
/// flat-LP snapshot plus the replay record), raw LP units, bounds
/// normalised to the solver's infinity.  Rows past the snapshot (dynamic
/// rows, cuts) are kept in PHYSICAL units: their entries are
/// `coefficient x col_scale` with `row_scale = 1`, so `raw x row_scale /
/// col_scale` is the physical coefficient for every row.
/// See `LinearInterface::model_view`.
struct LpModelView
{
  int ncols {0};
  int nrows {0};
  int flat_nrows {0};  ///< rows of the snapshot; later rows are physical
  bool has_matrix {false};  ///< `rows` filled (the LP was small enough)
  std::vector<double> collb {};
  std::vector<double> colub {};
  std::vector<double> obj {};
  std::vector<double> rowlb {};
  std::vector<double> rowub {};
  std::vector<double> row_scale {};
  LpRawRows rows {};
};

}  // namespace gtopt
