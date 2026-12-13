/**
 * @file      lp_state_dump.hpp
 * @brief     Test helper: dump and compare the full state of a LinearInterface
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `low_memory = compress` releases a cell's solver backend and later
 * rebuilds it from the flat-LP snapshot plus the `LpReplayBuffer`.  A
 * mutation the replay does not carry is silently lost on the rebuild,
 * and the unit tests that only compare an objective value rarely see
 * it.  This helper dumps EVERYTHING a caller can read back from a
 * `LinearInterface` — sizes, column / row bounds, objective, the full
 * coefficient matrix (dense, small LPs only), integrality, the
 * objective constant and the scale vectors — so an invariance test can
 * compare the live LP of `off` against the reconstructed LP of
 * `compress` after every operation, generically.
 *
 * Reads go through the public accessors (`get_col_low_raw`, ...), i.e.
 * exactly what production callers see, including the LI-cache paths.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <string>
#include <vector>

#include <gtopt/linear_interface.hpp>

namespace gtopt::test
{

/// Everything readable from a LinearInterface, in raw (LP) units.
struct LpStateDump
{
  int ncols {0};
  int nrows {0};
  std::vector<double> col_low {};
  std::vector<double> col_upp {};
  std::vector<double> obj {};
  std::vector<double> row_low {};
  std::vector<double> row_upp {};
  /// Dense row-major `nrows × ncols` matrix; empty when the LP is larger
  /// than the dump's `max_dense_entries`.
  std::vector<double> matrix {};
  std::vector<char> is_integer {};
  double obj_constant_raw {0.0};
  std::vector<double> col_scales {};
  std::vector<double> row_scales {};
};

/// Primal / dual read-back after a solve.
struct LpSolutionDump
{
  bool optimal {false};
  double obj_value {0.0};
  std::vector<double> col_sol {};
  std::vector<double> col_cost {};
  std::vector<double> row_dual {};
};

[[nodiscard]] inline LpStateDump dump_lp_state(
    const LinearInterface& li, std::size_t max_dense_entries = 250'000)
{
  LpStateDump d;
  // Backend-reading accessors first: each may reconstruct a released
  // backend, after which the counts are current.
  const auto clo = li.get_col_low_raw();
  const auto cup = li.get_col_upp_raw();
  const auto obj = li.get_obj_coeff();
  const auto rlo = li.get_row_low_raw();
  const auto rup = li.get_row_upp_raw();
  d.ncols = static_cast<int>(li.get_numcols());
  d.nrows = static_cast<int>(li.get_numrows());
  d.col_low.assign(clo.begin(), clo.end());
  d.col_upp.assign(cup.begin(), cup.end());
  d.obj.assign(obj.begin(), obj.end());
  d.row_low.assign(rlo.begin(), rlo.end());
  d.row_upp.assign(rup.begin(), rup.end());
  const auto nr = static_cast<std::size_t>(d.nrows);
  const auto nc = static_cast<std::size_t>(d.ncols);
  if (nr * nc <= max_dense_entries) {
    d.matrix.resize(nr * nc);
    for (std::size_t r = 0; r < nr; ++r) {
      for (std::size_t c = 0; c < nc; ++c) {
        d.matrix[(r * nc) + c] = li.get_coeff_raw(
            RowIndex {static_cast<Index>(r)}, ColIndex {static_cast<Index>(c)});
      }
    }
  }
  d.is_integer.resize(nc);
  for (std::size_t c = 0; c < nc; ++c) {
    d.is_integer[c] =
        li.is_integer(ColIndex {static_cast<Index>(c)}) ? char {1} : char {0};
  }
  d.obj_constant_raw = li.get_obj_constant_raw();
  const auto& cs = li.get_col_scales();
  d.col_scales.assign(cs.begin(), cs.end());
  const auto& rs = li.get_row_scales();
  d.row_scales.assign(rs.begin(), rs.end());
  return d;
}

/// Solve read-back.  Call right after a successful solve.
[[nodiscard]] inline LpSolutionDump dump_lp_solution(LinearInterface& li)
{
  LpSolutionDump d;
  d.optimal = li.is_optimal();
  if (!d.optimal) {
    return d;
  }
  d.obj_value = li.get_obj_value_raw();
  const auto sol = li.get_col_sol_raw();
  const auto rc = li.get_col_cost_raw();
  const auto dual = li.get_row_dual_raw();
  d.col_sol.assign(sol.begin(), sol.end());
  d.col_cost.assign(rc.begin(), rc.end());
  d.row_dual.assign(dual.begin(), dual.end());
  return d;
}

namespace detail
{
[[nodiscard]] inline bool lp_dump_close(double a, double b, double tol)
{
  if (a == b) {  // also equal infinities
    return true;
  }
  if (!std::isfinite(a) || !std::isfinite(b)) {
    return false;
  }
  return std::abs(a - b) <= tol * std::max({1.0, std::abs(a), std::abs(b)});
}

inline void lp_dump_cmp_vec(std::vector<std::string>& out,
                            const char* what,
                            const std::vector<double>& a,
                            const std::vector<double>& b,
                            double tol,
                            std::size_t max_report,
                            std::size_t stride = 0)
{
  if (a.size() != b.size()) {
    out.push_back(std::format("{}: size {} != {}", what, a.size(), b.size()));
    return;
  }
  for (std::size_t i = 0; i < a.size() && out.size() < max_report; ++i) {
    if (!lp_dump_close(a[i], b[i], tol)) {
      if (stride > 0) {
        out.push_back(std::format(
            "{}[r{},c{}]: {} != {}", what, i / stride, i % stride, a[i], b[i]));
      } else {
        out.push_back(std::format("{}[{}]: {} != {}", what, i, a[i], b[i]));
      }
    }
  }
}
}  // namespace detail

/// Differences between two LP states (empty = identical within `tol`,
/// relative).  `tol = 0` asks for bit-identical values.
[[nodiscard]] inline std::vector<std::string> diff_lp_state(
    const LpStateDump& a,
    const LpStateDump& b,
    double tol = 0.0,
    std::size_t max_report = 20)
{
  using detail::lp_dump_cmp_vec;
  std::vector<std::string> out;
  if (a.ncols != b.ncols) {
    out.push_back(std::format("ncols: {} != {}", a.ncols, b.ncols));
  }
  if (a.nrows != b.nrows) {
    out.push_back(std::format("nrows: {} != {}", a.nrows, b.nrows));
  }
  if (!out.empty()) {
    return out;
  }
  lp_dump_cmp_vec(out, "col_low", a.col_low, b.col_low, tol, max_report);
  lp_dump_cmp_vec(out, "col_upp", a.col_upp, b.col_upp, tol, max_report);
  lp_dump_cmp_vec(out, "obj", a.obj, b.obj, tol, max_report);
  lp_dump_cmp_vec(out, "row_low", a.row_low, b.row_low, tol, max_report);
  lp_dump_cmp_vec(out, "row_upp", a.row_upp, b.row_upp, tol, max_report);
  lp_dump_cmp_vec(out,
                  "matrix",
                  a.matrix,
                  b.matrix,
                  tol,
                  max_report,
                  static_cast<std::size_t>(a.ncols));
  for (std::size_t c = 0; c < a.is_integer.size() && out.size() < max_report;
       ++c)
  {
    if (c < b.is_integer.size() && a.is_integer[c] != b.is_integer[c]) {
      out.push_back(std::format("is_integer[{}]: {} != {}",
                                c,
                                static_cast<int>(a.is_integer[c]),
                                static_cast<int>(b.is_integer[c])));
    }
  }
  if (!detail::lp_dump_close(a.obj_constant_raw, b.obj_constant_raw, tol)) {
    out.push_back(std::format(
        "obj_constant_raw: {} != {}", a.obj_constant_raw, b.obj_constant_raw));
  }
  // Scale vectors are sparse (missing tail = 1.0): compare padded.
  const auto padded_cmp =
      [&](const char* what, std::vector<double> x, std::vector<double> y)
  {
    const auto n = std::max(x.size(), y.size());
    x.resize(n, 1.0);
    y.resize(n, 1.0);
    lp_dump_cmp_vec(out, what, x, y, tol, max_report);
  };
  padded_cmp("col_scales", a.col_scales, b.col_scales);
  padded_cmp("row_scales", a.row_scales, b.row_scales);
  return out;
}

/// Differences between two solutions (relative `tol`).
[[nodiscard]] inline std::vector<std::string> diff_lp_solution(
    const LpSolutionDump& a,
    const LpSolutionDump& b,
    double tol = 1e-9,
    std::size_t max_report = 20)
{
  using detail::lp_dump_cmp_vec;
  std::vector<std::string> out;
  if (a.optimal != b.optimal) {
    out.push_back(std::format("optimal: {} != {}", a.optimal, b.optimal));
    return out;
  }
  if (!detail::lp_dump_close(a.obj_value, b.obj_value, tol)) {
    out.push_back(std::format("obj_value: {} != {}", a.obj_value, b.obj_value));
  }
  lp_dump_cmp_vec(out, "col_sol", a.col_sol, b.col_sol, tol, max_report);
  lp_dump_cmp_vec(out, "col_cost", a.col_cost, b.col_cost, tol, max_report);
  lp_dump_cmp_vec(out, "row_dual", a.row_dual, b.row_dual, tol, max_report);
  return out;
}

/// One line per difference, for a doctest `INFO` / `CHECK_MESSAGE`.
[[nodiscard]] inline std::string format_lp_diff(
    const std::vector<std::string>& diffs)
{
  std::string s;
  for (const auto& d : diffs) {
    s += d;
    s += '\n';
  }
  return s;
}

}  // namespace gtopt::test
