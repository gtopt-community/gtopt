/**
 * @file      linear_problem.cpp
 * @brief     Implementation of the linear programming problem representation
 * @date      Fri Mar 28 22:18:17 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the core data structures and operations for building
 * and manipulating linear programming problems. It handles the sparse matrix
 * representation, problem flattening, and matrix operations needed for
 * efficient solver integration.
 */

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_parallel.hpp>
#include <gtopt/lp_equilibration.hpp>
#include <gtopt/lp_label_check.hpp>
#include <gtopt/lp_ranges.hpp>
#include <gtopt/lp_validation.hpp>
#include <gtopt/map_reserve.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

/// Extremes of the matrix entries and the entries below the tiny limit.
/// Strict `>` / `<` keep the first extreme in scan order.
struct MatrixEntryStats
{
  struct Entry
  {
    double value {0.0};
    std::optional<ColIndex> col {};
    std::optional<RowIndex> row {};
  };
  static constexpr std::size_t max_named = 3;

  double max {0.0};
  double min {std::numeric_limits<double>::max()};
  double regular_min {std::numeric_limits<double>::max()};  ///< Not tiny
  std::optional<ColIndex> max_col {};
  std::optional<ColIndex> min_col {};
  std::optional<RowIndex> max_row {};
  std::optional<RowIndex> min_row {};
  std::size_t tiny {0};
  std::array<Entry, max_named> first_tiny {};

  void add(double abs_v, ColIndex col, RowIndex row, double tiny_limit)
  {
    if (abs_v > max) {
      max = abs_v;
      max_col = col;
      max_row = row;
    }
    if (abs_v >= tiny_limit) [[likely]] {
      regular_min = std::min(regular_min, abs_v);
    } else if (abs_v > 0.0) {
      note_tiny({
          .value = abs_v,
          .col = col,
          .row = row,
      });
    }
    if (abs_v < min && abs_v > 0.0) {
      min = abs_v;
      min_col = col;
      min_row = row;
    }
  }

  /// Add the entries of a later part of the matrix.
  void merge(const MatrixEntryStats& other)
  {
    if (other.max > max) {
      max = other.max;
      max_col = other.max_col;
      max_row = other.max_row;
    }
    if (other.min < min) {
      min = other.min;
      min_col = other.min_col;
      min_row = other.min_row;
    }
    regular_min = std::min(regular_min, other.regular_min);
    const auto named = std::min(other.tiny, max_named);
    for (std::size_t i = 0; i < named; ++i) {
      note_tiny(other.first_tiny.at(i));
    }
    tiny += other.tiny - named;
  }

private:
  void note_tiny(const Entry& entry)
  {
    if (tiny < max_named) {
      first_tiny.at(tiny) = entry;
    }
    ++tiny;
  }
};

// ── Strong-typed std::vector lookup helpers ──────────────────────────
// `ColIndex` / `RowIndex` are `strong::type<Index, ...>` (Index = int32_t).
// `std::vector` indexes by `size_type` (unsigned), so the strong-type → vector
// bridge here uses iterator arithmetic (`std::next` with the underlying
// `Index` value): the iterator's `difference_type` is `ptrdiff_t` (signed,
// wider than `Index`), so the conversion is widening — no narrowing /
// `static_cast` / `-1` sentinel is involved.
// Single implementation for any strong index (ColIndex / RowIndex):
// returns nullptr when `idx` is empty or out of range.
template<typename T, typename IndexT>
  requires requires(const IndexT& strong) { strong.value_of(); }
[[nodiscard]] inline auto try_at(const std::vector<T>& vec,
                                 const std::optional<IndexT>& idx) noexcept
    -> const T*
{
  if (!idx) {
    return nullptr;
  }
  const auto i = idx->value_of();
  if (i < 0 || std::cmp_greater_equal(i, vec.size())) {
    return nullptr;
  }
  return std::addressof(*std::next(vec.cbegin(), i));
}

}  // namespace

void LinearProblem::throw_on_duplicate_labels() const
{
  if (const auto dup = find_duplicate_col_label(cols)) [[unlikely]] {
    const auto& col = cols[dup->duplicate];
    throw std::runtime_error(
        std::format("Duplicate LP column metadata: class='{}' var='{}' "
                    "uid={} (first at col {}, duplicate at col {})",
                    col.class_name,
                    col.variable_name,
                    col.variable_uid,
                    dup->first,
                    dup->duplicate));
  }
  if (const auto dup = find_duplicate_row_label(rows)) [[unlikely]] {
    const auto& row = rows[dup->duplicate];
    throw std::runtime_error(
        std::format("Duplicate LP row metadata: class='{}' cons='{}' "
                    "uid={} (first at row {}, duplicate at row {})",
                    row.class_name,
                    row.constraint_name,
                    row.variable_uid,
                    dup->first,
                    dup->duplicate));
  }
}

auto LinearProblem::flatten(const LpMatrixOptions& opts) -> FlatLinearProblem
{
  // Deferred duplicate-label check (`set_defer_label_check`): the whole
  // LP at once, before anything else, so a duplicate is reported even
  // by a `skip_matrix_build` or empty-column flatten.
  if (m_check_duplicate_labels_ && m_defer_label_check_) {
    throw_on_duplicate_labels();
  }
  // Caller-requested bypass: the LinearProblem-builder side has done
  // its work (cols / rows / cmaps populated, XLP per-element index
  // maps stamped via `add_to_lp`), and the caller doesn't want the
  // CSC matrix.  Used by `system_lp.cpp::rebuild_collections_if_needed`
  // where the FlatLinearProblem is discarded.  Returning empty
  // short-circuits the two CSC passes, the row/col bound scans, the
  // label-name materialisation, and the equilibration loop — typically
  // 5–10× faster on large-case rebuild slices.
  if (opts.skip_matrix_build) [[unlikely]] {
    return {};
  }
  const size_t ncols = get_numcols();
  const size_t nrows = get_numrows();
  if (ncols == 0) [[unlikely]] {
    return {};
  }
  // Single-variable rows taken as column bounds (`defer_col_uppb`).
  for (const auto& [index, uppb] : m_deferred_uppb_) {
    auto& col = cols.at(index);
    col.uppb = std::min(col.uppb, uppb);
  }
  // ``nrows == 0`` with ``ncols > 0`` is rare in production (every
  // gtopt build adds bus_balance rows), but unit tests exercise it
  // directly by calling ``add_col`` without rows.  Fall through so
  // colub / collb / col_scales / colint get populated and the test
  // can verify the per-column post-flatten state.  The CSC matrix
  // passes below are no-ops when ``nrows == 0`` (the row-iteration
  // loops simply skip), and ``apply_equilibration`` short-circuits
  // when there are no rows to scale.

  using fp_index_t = FlatLinearProblem::index_t;
  // The solver APIs take int32 dimensions.  Checked here, before Pass 1,
  // so the int32 per-column counts below cannot wrap either: a column
  // holds at most one entry per row (`row.cmap` is keyed by column).
  if (std::cmp_greater(ncols, lp_index_limit)
      || std::cmp_greater(nrows, lp_index_limit)) [[unlikely]]
  {
    throw std::overflow_error(
        std::format("LP '{}' has {} columns and {} rows; the solver APIs "
                    "accept at most {} of each (32-bit indices)",
                    pname,
                    ncols,
                    nrows,
                    lp_index_limit));
  }
  std::vector<fp_index_t> matbeg(ncols + 1, 0);
  std::vector<fp_index_t> matind;
  std::vector<double> matval;

  // Two-pass approach avoids creating an intermediate SparseMatrix
  // of ncols flat_maps, reducing memory allocations and sort overhead.

  // KNOWN ISSUE — 2026-05-11 line-losses SEGFAULT under g++-15 Release
  // ---------------------------------------------------------------
  // The 6 ``Kirchhoff × line-losses`` / ``IEEE 9-bus losses`` tests in
  // ``test_kirchhoff_modes_ieee.cpp`` and ``test_ieee9b_losses.cpp``
  // SEGFAULT at this Pass 1 inner loop under g++-15 ``-O3 -DNDEBUG``
  // (CMake ``CIFast`` / ``Release``).  gdb pins the crash at:
  //   ``movslq (%rsi, %rax, 4), %rdx``  → ``j = sign_extend(keys[rax])``
  //   ``addl  $0x1, (%rbx, %rdx, 4)``    → ``++matbeg[j]``
  // with ``%rdx = 0xffffffffbff00000`` — bit-for-bit the high half of
  // double ``-1.0`` as written into the per-segment ``linkrow[seg] =
  // -1.0`` step in ``line_losses::add_segments``.  Same source under:
  //   * g++-15 -O0 (Debug):  PASSES.
  //   * clang++23 -O3 Release: PASSES (all 6, 50/50 assertions).
  // The bug is therefore a g++-15-specific codegen pathology at -O3,
  // not a real correctness defect in our LP-build path.  Working
  // around with ``-fno-strict-aliasing`` on g++ Release is the
  // suggested short-term mitigation (under evaluation as of this
  // comment); the longer-term fix is to bisect the specific GCC
  // optimization pass and either narrow it down or upstream a GCC
  // bug report.

  // The two matrix passes run over `nchunks` fixed contiguous row chunks
  // (`lp_matrix_options.lp_build_threads`; 1 = the serial loop).  Chunk c
  // counts its entries per column, so its write cursor for column j
  // starts after the entries of chunks < c: each column still receives
  // its entries in ascending row order, and every value is computed by the
  // same expression, so the CSC arrays are bit-identical for any thread
  // count.  Costs `nchunks` int32 count vectors of `ncols` entries.
  const auto eps = opts.eps;
  const auto nchunks = lp_build_chunks(opts.lp_build_threads.value_or(1),
                                       ncoeffs,
                                       opts.lp_build_min_nnz_per_thread);
  // Pre-pass: collect col_scales before the matrix passes so that matrix
  // coefficients can be scaled by col_scale during the row traversals.
  // physical_value = LP_value × col_scale, so LP_coeff = phys_coeff ×
  // col_scale.
  std::vector<double> col_scales(ncols, 1.0);
  for (const auto& [i, col] : enumerate(cols)) {
    col_scales[i] = col.scale;
  }

  // Both passes test the eps filter on the SAME value, the LP coefficient
  // `v_raw * col_scale / row_scale`.  Pass 1 used to test the raw
  // physical value: with eps > 0 and a non-unit scale an entry could be
  // counted and then dropped (or the reverse), leaving the column slices
  // out of step with their counts (unsorted / foreign entries in matind).
  const auto keep_entry = [eps](double v) noexcept
  { return eps < 0 || std::abs(v) > eps; };
  const auto row_inv_scale = [](const SparseRow& row) noexcept
  { return (row.scale != 1.0) ? 1.0 / row.scale : 1.0; };
  const auto lp_coeff = [&col_scales](double v_raw, ColIndex j, double inv_rs)
  { return v_raw * col_scales[static_cast<size_t>(j)] * inv_rs; };

  // Pass 1: count non-zeros per column to build matbeg
  std::vector<std::vector<fp_index_t>> chunk_cursor;
  if (nchunks <= 1) {
    for (const auto& row : rows) {
      const auto inv_rs = row_inv_scale(row);
      for (const auto& [j, v] : row.cmap) {
        assert(j >= 0 && "column index in row.cmap must be non-negative");
        if (keep_entry(lp_coeff(v, j, inv_rs))) [[likely]] {
          ++matbeg[j];
        }
      }
    }
  } else {
    chunk_cursor.resize(nchunks);
    parallel_chunks(nchunks,
                    [&](std::size_t c)
                    {
                      auto& cnt = chunk_cursor[c];
                      cnt.assign(ncols, 0);
                      const auto [rb, re] = chunk_range(nrows, nchunks, c);
                      for (auto r = rb; r < re; ++r) {
                        const auto inv_rs = row_inv_scale(rows[r]);
                        for (const auto& [j, v] : rows[r].cmap) {
                          assert(j >= 0);
                          if (keep_entry(lp_coeff(v, j, inv_rs))) [[likely]] {
                            ++cnt[static_cast<std::size_t>(j)];
                          }
                        }
                      }
                    });
    // Column totals, and each chunk's offset inside its columns.
    parallel_ranges(ncols,
                    nchunks,
                    [&](std::size_t jb, std::size_t je)
                    {
                      for (auto j = jb; j < je; ++j) {
                        fp_index_t run = 0;
                        for (auto& cnt : chunk_cursor) {
                          const auto k = cnt[j];
                          cnt[j] = run;
                          run += k;
                        }
                        matbeg[j] = run;
                      }
                    });
  }

  // Convert counts to start offsets (exclusive prefix sum).  The total
  // is summed in 64 bits: past INT32_MAX the int32 starts would wrap
  // silently and corrupt the matrix handed to the solver.
  {
    const auto total = csc_starts_from_counts(matbeg);
    if (!total) [[unlikely]] {
      throw std::overflow_error(
          lp_nnz_overflow_message(total.error(), ncols, nrows, pname));
    }

    const auto nnzero = static_cast<size_t>(*total);
    matind.resize(nnzero);
    matval.resize(nnzero);
  }
  if (nchunks > 1) {
    // Absolute write cursor of each chunk.
    parallel_ranges(ncols,
                    nchunks,
                    [&](std::size_t jb, std::size_t je)
                    {
                      for (auto& cnt : chunk_cursor) {
                        for (auto j = jb; j < je; ++j) {
                          cnt[j] += matbeg[j];
                        }
                      }
                    });
  }

  // Pass 2: fill matind and matval using column offsets, and extract row
  // bounds in the same traversal to avoid iterating rows a third time.
  // The serial path reuses matbeg as write cursors (avoids allocating a
  // separate colpos vector) and reconstructs matbeg from the final cursor
  // positions after the loop; the chunked path writes through its own
  // cursors and leaves matbeg untouched.

  // Optionally track coefficient stats during the matrix scan (zero cost
  // when disabled — the branch is predictable and the inner loop is hot).
  const bool do_stats = opts.compute_stats.value_or(
      DefaultRef<Bool> {"lp-matrix", "compute-stats"});

  // Entries below this are counted and named apart (one warning): they are
  // in the matrix the solver gets, so they also count for the minimum.
  const double tiny_limit = opts.validation.effective_coeff_warn_min();

  // Non-finite entries: NaN anywhere, ±inf in a coefficient
  // or objective cost.  One `isfinite` per entry on the hot path; the
  // label is built only for the first few offenders.
  FlatLinearProblem::NonFinite non_finite;
  const auto row_where = [](auto i, const SparseRow& r)
  {
    return std::format("row {} ({}.{} uid {})",
                       i,
                       r.class_name,
                       r.constraint_name,
                       r.variable_uid);
  };
  const auto col_where = [this](size_t j)
  {
    const auto& c = cols[j];
    return std::format("col {} ({}.{} uid {})",
                       j,
                       c.class_name,
                       c.variable_name,
                       c.variable_uid);
  };

  std::vector<double> rowlb(nrows);
  std::vector<double> rowub(nrows);
  // Finite-bound limit: solver infinity capped at DblMax, so a true-IEEE
  // `+inf` solver infinity cannot let the DblMax sentinel be rescaled.
  const double inf_lim = std::min(m_infinity_, DblMax);

  /// Per-chunk scan state of Pass 2, merged in chunk order (the serial
  /// path is one chunk).  Strict `>` / `<` keep the first extreme in row
  /// order, so the merged stats equal the serial ones.
  struct ScanState
  {
    MatrixEntryStats entries {};
    size_t stats_nnz {0};
    size_t stats_zeroed {0};
    FlatLinearProblem::NonFinite non_finite;
  };

  const auto scan_rows =
      [&](size_t row_begin, size_t row_end, fp_index_t* colpos, ScanState& st)
  {
    for (auto i_sz = row_begin; i_sz < row_end; ++i_sz) {
      const auto i = RowIndex {static_cast<Index>(i_sz)};
      const auto& row = rows[i_sz];
      const auto rs = row.scale;
      const auto inv_rs = row_inv_scale(row);
      rowlb[i_sz] = (rs != 1.0 && row.lowb > -inf_lim && row.lowb < inf_lim)
          ? row.lowb * inv_rs
          : row.lowb;
      rowub[i_sz] = (rs != 1.0 && row.uppb > -inf_lim && row.uppb < inf_lim)
          ? row.uppb * inv_rs
          : row.uppb;
      if (std::isnan(row.lowb) || std::isnan(row.uppb)) [[unlikely]] {
        st.non_finite.add("rhs",
                          std::isnan(row.lowb) ? row.lowb : row.uppb,
                          [&] { return row_where(i_sz, row); });
      }

      for (const auto& [j, v_raw] : row.cmap) {
        assert(j >= 0 && "column index in row.cmap must be non-negative");
        const auto v = lp_coeff(v_raw, j, inv_rs);
        // A coefficient is never an "unbounded" sentinel: reject NaN, ±inf
        // and anything at or past the solver infinity (e.g. a DblMax
        // column bound stamped as a big-M), checked on the physical value
        // BEFORE scaling and again after it (scaling can overflow a finite
        // value).  Without the pre-scaling test a -DblMax coefficient
        // passed whenever the scale product kept it finite and reached the
        // solver as -1.8e308.
        const auto bad_coeff = [inf_lim](double c)
        { return !std::isfinite(c) || std::abs(c) >= inf_lim; };
        if (bad_coeff(v_raw) || bad_coeff(v)) [[unlikely]] {
          st.non_finite.add("coeff",
                            bad_coeff(v_raw) ? v_raw : v,
                            [&]
                            {
                              return std::format(
                                  "{} {}",
                                  row_where(i_sz, row),
                                  col_where(static_cast<size_t>(j)));
                            });
        }
        if (keep_entry(v)) [[likely]] {
          const auto c = static_cast<size_t>(j);
          const auto pos = static_cast<size_t>(colpos[c]);
          matind[pos] = static_cast<fp_index_t>(i_sz);
          matval[pos] = v;
          ++colpos[c];

          if (do_stats) [[unlikely]] {
            ++st.stats_nnz;
            st.entries.add(std::abs(v), j, i, tiny_limit);
          }
        } else if (do_stats && eps >= 0 && v != 0.0) [[unlikely]] {
          // Non-zero entry filtered out (set to zero) by the eps tolerance.
          ++st.stats_zeroed;
        }
      }
    }
  };

  std::vector<ScanState> scan(std::max<std::size_t>(nchunks, 1));
  if (nchunks <= 1) {
    scan_rows(0, nrows, matbeg.data(), scan.front());
    // Reconstruct matbeg from the advanced write cursors: after pass 2,
    // colpos[c] == original matbeg[c+1].  Shift right and reset position 0.
    for (size_t c = ncols; c > 0; --c) {
      matbeg[c] = matbeg[c - 1];
    }
    matbeg[0] = 0;
  } else {
    parallel_chunks(nchunks,
                    [&](std::size_t c)
                    {
                      const auto [rb, re] = chunk_range(nrows, nchunks, c);
                      scan_rows(rb, re, chunk_cursor[c].data(), scan[c]);
                    });
    chunk_cursor.clear();
    chunk_cursor.shrink_to_fit();
  }

  MatrixEntryStats entry_stats;
  size_t stats_nnz = 0;
  size_t stats_zeroed = 0;
  for (auto& st : scan) {
    entry_stats.merge(st.entries);
    stats_nnz += st.stats_nnz;
    stats_zeroed += st.stats_zeroed;
    non_finite.count += st.non_finite.count;
    for (auto& e : st.non_finite.entries) {
      if (non_finite.entries.size()
          < FlatLinearProblem::NonFinite::k_max_entries)
      {
        non_finite.entries.push_back(std::move(e));
      }
    }
  }

  // ── matind-sortedness invariant ──────────────────────────────────────
  //
  // CSC backends (CPLEX `CPXcopylp`, HiGHS `passLp`, …) require the row
  // indices within each column to be ASCENDING.  Pass 2 above guarantees
  // this STRUCTURALLY — without an explicit sort — because:
  //
  //   1. `for (const auto& [i, row] : enumerate<RowIndex>(rows))` walks
  //      the rows vector by ascending vector index (and therefore by
  //      ascending `RowIndex`, since rows are appended in
  //      RowIndex-creation order).
  //   2. For each row, the per-column write cursor `colpos[c]` advances
  //      monotonically, so the entries appended to column c's slice of
  //      `matind` are in row-ascending order by construction.
  //
  // The two ordered structures we rely on:
  //   * `rows` (std::vector<SparseRow>) — index-order = RowIndex-order.
  //   * `row.cmap` (`std::flat_map<ColIndex, double>`) — col-ascending.
  //
  // The CPLEX backend's `load_problem` previously sorted `matind` per
  // column on every CPXcopylp call as a defensive measure.  That sort
  // is redundant given this invariant; the backend's fast-path now
  // passes the buffers through to CPXcopylp directly.  Setting
  // `GTOPT_CPLEX_VERIFY_MATIND_SORTED=1` re-enables a debug-only pass
  // that asserts ascending row indices column-by-column — use this
  // after a flatten refactor to confirm the invariant before
  // re-relying on the fast path.
#ifndef NDEBUG
  // Debug-build assertion: walks every column, verifies ascending
  // matind within.  Fires once per `flatten()` call (cheap relative
  // to the matrix scan above).  Catches a flatten regression at the
  // source so the CPLEX backend's runtime-only fallback is never
  // exercised in tests.
  for (size_t c = 0; c < ncols; ++c) {
    const auto beg = static_cast<size_t>(matbeg[c]);
    const auto end = static_cast<size_t>(matbeg[c + 1]);
    for (auto k = beg + 1; k < end; ++k) {
      assert(matind[k] >= matind[k - 1]
             && "flatten() matind-sortedness invariant violated: pass 2 "
                "must produce ascending row indices within each column");
    }
  }
#endif

  std::vector<double> collb(ncols);
  std::vector<double> colub(ncols);
  std::vector<double> objval(ncols);
  std::vector<fp_index_t> colint;
  colint.reserve(colints);

  // ``colpin`` mirrors ``colint`` but carries cols flagged with
  // ``pin_scale = true`` (a strict superset that includes every
  // integer col plus any semantically-binary continuous col — e.g.
  // LP-relaxed commitment status / startup / shutdown).  Passed into
  // ``apply_ruiz_scaling`` so the Ruiz pass treats the whole pin set
  // identically: ``col_factor[j] = 1.0`` for every pinned column,
  // never multiplying ``col_scales[j]`` away from the auto-scaler's
  // pinned 1.0.  See task #50.
  std::vector<fp_index_t> colpin;
  colpin.reserve(colints);

  // ``colfree`` marks the columns the model creates free on purpose
  // (``SparseCol::structural_free``) so the LP_QUALITY FREE-column check
  // below can skip them.  Left empty (no allocation) when no column sets
  // the flag — the common case.
  std::vector<std::uint8_t> colfree;

  for (const auto& [i, col] : enumerate(cols)) {
    // SparseCol bounds are physical; convert to LP units by dividing
    // by the column scale factor.  Infinite bounds are preserved as-is
    // (IEEE 754 guarantees inf / finite = inf, but we skip the division
    // for clarity and to avoid -inf / negative-scale sign issues).
    const auto s = col.scale;
    const auto inf = m_infinity_;
    collb[i] = (s != 1.0 && col.lowb > -inf && col.lowb < inf) ? col.lowb / s
                                                               : col.lowb;
    colub[i] = (s != 1.0 && col.uppb > -inf && col.uppb < inf) ? col.uppb / s
                                                               : col.uppb;
    // Objective cost: physical cost × col_scale.  Since LP variable =
    // physical / col_scale, this ensures obj = cost_phys × x_phys.
    objval[i] = col.cost * s;
    if (std::isnan(col.lowb) || std::isnan(col.uppb)) [[unlikely]] {
      non_finite.add("bound",
                     std::isnan(col.lowb) ? col.lowb : col.uppb,
                     [&] { return col_where(i); });
    }
    if (!std::isfinite(objval[i])) [[unlikely]] {
      non_finite.add("obj", objval[i], [&] { return col_where(i); });
    }

    if (col.is_integer) [[unlikely]] {
      colint.push_back(static_cast<fp_index_t>(i));
    }
    if (col.is_integer || col.pin_scale) [[unlikely]] {
      colpin.push_back(static_cast<fp_index_t>(i));
    }
    if (col.structural_free) [[unlikely]] {
      if (colfree.empty()) {
        colfree.resize(ncols, 0);
      }
      colfree[i] = 1;
    }
  }

  // Name vectors — delegated to LabelMaker which honors LpNamesLevel and
  // handles the `is_state` gating for minimal-level labels.  The same
  // LabelMaker is copied into FlatLinearProblem so LinearInterface can
  // continue generating labels for rows/cols added after load_flat().
  //
  // Fallback: if the caller did not explicitly install a LabelMaker via
  // set_label_maker() (leaving it at LpNamesLevel::none), derive an
  // effective one from the naming bools in LpMatrixOptions.
  //
  // Gating: flatten() populates colnm / rownm whenever the caller asks
  // for them via `col_with_names` / `row_with_names`.  Per-entry label
  // content is decided by LabelMaker, so an entry may be an empty
  // string when the level disables it — callers never need to gate.
  const LabelMaker effective_lm = [&]
  {
    if (m_label_maker_.names_level() != LpNamesLevel::none) {
      return m_label_maker_;
    }
    const auto lvl = (opts.row_with_name_map || opts.col_with_names)
        ? LpNamesLevel::all
        : LpNamesLevel::none;
    // Keep the label style and its name cache (#508): only the level is
    // derived here.  A bare LabelMaker {lvl} rendered compact labels in
    // every names-off run, also when lp_label_style = extended.
    return m_label_maker_.with_level(lvl);
  }();

  using fp_name_vec_t = FlatLinearProblem::name_vec_t;

  fp_name_vec_t colnm;
  if (opts.col_with_names || opts.col_with_name_map) [[unlikely]] {
    colnm.reserve(cols.size());
    for (const auto& col : cols) {
      colnm.emplace_back(effective_lm.make_col_label(col));
    }
  }

  fp_name_vec_t rownm;
  if (opts.row_with_names || opts.row_with_name_map) [[unlikely]] {
    rownm.reserve(rows.size());
    for (const auto& row : rows) {
      rownm.emplace_back(effective_lm.make_row_label(row));
    }
  }

  // Lightweight label metadata — always populated regardless of
  // `col_with_names` / `row_with_names`.  Lets `LinearInterface::
  // generate_labels_from_maps` synthesise real gtopt labels on demand
  // at `write_lp` time (e.g. the SDDP error-LP dump path) without
  // requiring the user to pre-enable `--lp-debug` at build time.
  //
  // TODO(lazy-label-meta): defer this materialisation until the first
  // `OutputContext` col/row name lookup in `write_out` (or the SDDP
  // error-LP dump in `write_lp`).  Memory budget — see
  // `LinearInterface::drop_label_meta_buffers()`: ~1 MB compressed per
  // cell, ~3 MB live; on a Juan-scale 816-cell run that is ~800 MB
  // held until process exit (already freed by
  // `drop_label_meta_buffers()` post-`write_out`, but lazy
  // construction would also save the *peak* during planning, when all
  // cells flatten before any cell writes out).
  //
  // The lazy point is here in `flatten()`: replace the eager fill
  // below with a deferred builder that captures `cols` / `rows` by
  // shared_ptr (or recomputes from the SystemLP via a lambda) and
  // materialises on first read.  Blockers:
  //   * `LinearInterface::add_col` / `add_row` build their dedup
  //     `m_post_flatten_col_meta_index_` /
  //     `m_post_flatten_row_meta_index_` from the labels; the
  //     post-flatten path must keep these eagerly populated for
  //     duplicate-detection to work.  A split (lazy frozen labels,
  //     eager dedup index) is feasible — the index can be built from
  //     the SparseCol fields directly without going through
  //     SparseColLabel — but requires care in `load_flat`.
  //   * `LinearProblem::flatten` returns the FlatLinearProblem by
  //     value; lazy holders inside it must survive the move into
  //     `LinearInterface::load_flat`.  Trivial, but worth verifying
  //     no one captures `flat_lp.col_labels_meta` by reference.
  std::vector<SparseColLabel> col_labels_meta;
  col_labels_meta.reserve(cols.size());
  for (const auto& col : cols) {
    col_labels_meta.push_back(SparseColLabel {
        .class_name = col.class_name,
        .variable_name = col.variable_name,
        .variable_uid = col.variable_uid,
        .context = col.context,
    });
  }
  std::vector<SparseRowLabel> row_labels_meta;
  row_labels_meta.reserve(rows.size());
  for (const auto& row : rows) {
    row_labels_meta.push_back(SparseRowLabel {
        .class_name = row.class_name,
        .constraint_name = row.constraint_name,
        .variable_uid = row.variable_uid,
        .context = row.context,
    });
  }

  // Per-column / per-row objective time-basis (Power / Energy / Raw),
  // carried into FlatLinearProblem so OutputContext can select the
  // inverse cost-factor family per element when reading reduced costs /
  // duals back to physical units.  Captured verbatim from the SparseCol /
  // SparseRow; out-of-range (post-flatten) indices default to Power.
  std::vector<ConstraintScaleType> col_cost_scale_types;
  col_cost_scale_types.reserve(cols.size());
  for (const auto& col : cols) {
    col_cost_scale_types.push_back(col.cost_scale_type);
  }
  std::vector<ConstraintScaleType> row_cost_scale_types;
  row_cost_scale_types.reserve(rows.size());
  for (const auto& row : rows) {
    row_cost_scale_types.push_back(row.cost_scale_type);
  }

  // Index name maps
  using fp_index_map_t = FlatLinearProblem::index_map_t;
  const auto build_name_map = [](const auto& names,
                                 std::string_view entity_type) -> fp_index_map_t
  {
    fp_index_map_t map;
    map.reserve(names.size());

    for (const auto& [i, name] : enumerate(names)) {
      if (name.empty()) [[unlikely]] {
        continue;  // skip empty names to avoid false-positive duplicates
      }
      if (auto [it, inserted] = map.try_emplace(name, i); !inserted)
          [[unlikely]]
      {
        throw std::runtime_error(
            std::format("linear problem using repeated {} name '{}' "
                        "(first at index {}, duplicate at index {})",
                        entity_type,
                        name,
                        it->second,
                        i));
      }
    }
    return map;
  };

  fp_index_map_t colmp;
  if (opts.col_with_name_map) [[unlikely]] {
    colmp = build_name_map(colnm, "column");
  }

  fp_index_map_t rowmp;
  if (opts.row_with_name_map) [[unlikely]] {
    rowmp = build_name_map(rownm, "row");
  }

  // `stats_*_col_name` are kept as default-empty: name material is now
  // resolved at log-emission time directly from the always-populated
  // `col_labels_meta` (`class_name` / `variable_name` / `variable_uid`).
  // We deliberately do not consult `colnm` / `rownm` here: those vectors
  // are empty under the default LpNamesLevel (production runs do not
  // request them), so the legacy `colnm[stats_max_col]` materialisation
  // both spent cycles producing empty strings and tied the stats path
  // to a label vector that may never be built.
  std::string stats_max_col_name;
  std::string stats_min_col_name;

  // ── Matrix equilibration scaling ────────────────────────────────────
  // Dispatch to the selected equilibration method.  The row_scales
  // vector stores the cumulative divisor per row:
  //   dual_physical = dual_LP / row_scale[i]
  // Column scales are updated in-place inside col_scales.

  const auto eq_method =
      opts.equilibration_method.value_or(LpEquilibrationMethod::row_max);

  // Rows tagged `SparseRow::pin_scale` (pure commitment logic) keep row
  // factor 1 under both methods while `pin_logic_rows` (default off)
  // allows it; they still enter the Ruiz column norms.
  const bool pin_rows =
      opts.pin_logic_rows.value_or(LpMatrixOptions::default_pin_logic_rows);
  std::vector<fp_index_t> rowpin;
  if (pin_rows) {
    for (const auto& [i, row] : enumerate(rows)) {
      if (row.pin_scale) [[unlikely]] {
        rowpin.push_back(static_cast<fp_index_t>(i));
      }
    }
  }

  std::vector<double> row_scales_vec;
  if (eq_method == LpEquilibrationMethod::row_max) {
    row_scales_vec = apply_row_max_equilibration(
        matind, matval, rowlb, rowub, m_infinity_, rowpin);
  } else if (eq_method == LpEquilibrationMethod::ruiz) {
    const auto sqrt_method = opts.fast_sqrt_method.value_or(
        DefaultRef<FastSqrtMethod> {"lp-matrix", "fast-sqrt-method"});
    const int ruiz_max_iterations = opts.ruiz_max_iterations.value_or(
        LpMatrixOptions::default_ruiz_max_iterations);
    const double ruiz_tolerance =
        opts.ruiz_tolerance.value_or(LpMatrixOptions::default_ruiz_tolerance);
    // Pass ``colpin`` (= integer ∪ pin_scale) instead of ``colint``
    // alone so Ruiz pins both integers AND semantically-binary
    // continuous cols (task #50).
    row_scales_vec =
        apply_ruiz_scaling(matbeg,
                           matind,
                           matval,
                           rowlb,
                           rowub,
                           collb,
                           colub,
                           objval,
                           col_scales,
                           colpin,
                           m_infinity_,
                           sqrt_method,
                           ruiz_max_iterations,
                           ruiz_tolerance,
                           rowpin,
                           lp_build_chunks(opts.lp_build_threads.value_or(1),
                                           matval.size(),
                                           opts.lp_build_min_nnz_per_thread));
  }

  // Compose SparseRow scales with equilibration scales.
  // Total row_scale = sparserow_scale × equilibration_scale, so that
  //   dual_physical = dual_LP / total_row_scale.
  // When equilibration is disabled (row_scales_vec empty) but some rows
  // have non-unit SparseRow::scale, build the vector from those scales.
  {
    bool has_row_scale = false;
    for (const auto& row : rows) {
      if (row.scale != 1.0) {
        has_row_scale = true;
        break;
      }
    }
    if (has_row_scale) {
      if (row_scales_vec.empty()) {
        row_scales_vec.resize(nrows, 1.0);
      }
      for (const auto& [i, row] : enumerate(rows)) {
        if (row.scale != 1.0) {
          row_scales_vec[i] *= row.scale;
        }
      }
    }
  }

  // ── Post-equilibration dual conditioning (SparseRow::post_scale /
  // dual_hint) ──────────────────────────────────────────────────────
  // Multiply the equilibrated row by c and divide its stored scale by c:
  //   LP dual = y_LP / c,   physical = LP dual * scale_obj / row_scale
  // (c cancels).  Applied after equilibration because row_max / ruiz
  // would otherwise renormalise the row and undo the factor.
  {
    const double target = opts.water_dual_target.value_or(
        DefaultRef<Real> {"lp-matrix", "water-dual-target"});
    const double clamp_k = LpMatrixOptions::effective_row_clamp(
        opts.water_dual_clamp, LpMatrixOptions::default_water_dual_clamp);
    std::vector<double> cfac;
    for (const auto& [i, row] : enumerate(rows)) {
      double c = 1.0;
      if (row.post_scale != 1.0 && row.post_scale > 0.0) {
        c = row.post_scale;
      } else if (target > 0.0 && row.dual_hint > 0.0) {
        const double rs = row_scales_vec.empty() ? 1.0 : row_scales_vec[i];
        const double y_lp = row.dual_hint * rs / opts.scale_objective;
        if (std::isfinite(y_lp)) {
          c = std::clamp(y_lp / target, 1.0 / clamp_k, clamp_k);
        }
      }
      if (c != 1.0) {
        if (cfac.empty()) {
          cfac.assign(nrows, 1.0);
        }
        cfac[i] = c;
      }
    }
    if (!cfac.empty()) {
      for (size_t k = 0; k < matval.size(); ++k) {
        matval[k] *= cfac[static_cast<size_t>(matind[k])];
      }
      if (row_scales_vec.empty()) {
        row_scales_vec.assign(nrows, 1.0);
      }
      for (size_t i = 0; i < nrows; ++i) {
        const double c = cfac[i];
        if (c == 1.0) {
          continue;
        }
        if (rowlb[i] > -inf_lim && rowlb[i] < inf_lim) {
          rowlb[i] *= c;
        }
        if (rowub[i] > -inf_lim && rowub[i] < inf_lim) {
          rowub[i] *= c;
        }
        row_scales_vec[i] /= c;
      }
    }
  }

  if (!row_scales_vec.empty() && do_stats) {
    // Recompute coefficient stats after equilibration so the reported
    // ratio reflects the actual matrix sent to the solver.
    //
    // The layout iteration stays in `size_t c` (matbeg/matval/matind are
    // CSC-side std::vectors keyed by raw size_t); when a candidate min/max
    // is found we build the strong-typed `ColIndex` / `RowIndex` directly
    // from the matrix metadata: `matind[k]` is already `Index` (int32_t),
    // the underlying type of RowIndex, so `RowIndex{matind[k]}` is a
    // strong-type construction with no narrowing.  For the column we
    // reuse the column iteration variable wrapped via the locally-scoped
    // `iota_range<ColIndex>` factory, which hides the size_t→Index
    // construction inside the factory itself.
    entry_stats = {};
    const auto col_idx_view = iota_range<ColIndex>(0, ncols);
    auto col_iter = col_idx_view.begin();
    for (size_t c = 0; c < ncols; ++c, ++col_iter) {
      const auto c_strong = *col_iter;  // ColIndex (constructed by iota_range)
      const auto beg = static_cast<size_t>(matbeg[c]);
      const auto end = static_cast<size_t>(matbeg[c + 1]);
      for (size_t k = beg; k < end; ++k) {
        entry_stats.add(
            std::abs(matval[k]), c_strong, RowIndex {matind[k]}, tiny_limit);
      }
    }
    // Stats names stay default-empty by design — the LP_QUALITY emission
    // below resolves the offending element from `col_labels_meta` /
    // `row_labels_meta`, which are always populated regardless of
    // `LpNamesLevel`.
  }

  const auto& [stats_max,
               stats_min,
               regular_min,
               stats_max_col_idx,
               stats_min_col_idx,
               stats_max_row_idx,
               stats_min_row_idx,
               stats_tiny,
               first_tiny] = entry_stats;

  // Names for the diagnostics, from the always-populated label vectors.
  const auto col_name = [&](std::size_t c) -> std::string
  {
    if (c < col_labels_meta.size() && !col_labels_meta[c].class_name.empty()) {
      const auto& l = col_labels_meta[c];
      return std::format(
          "{}[{}].{}", l.class_name, l.variable_uid, l.variable_name);
    }
    return std::format("col#{}", c);
  };
  const auto row_name = [&](std::size_t r) -> std::string
  {
    if (r < row_labels_meta.size() && !row_labels_meta[r].class_name.empty()) {
      const auto& l = row_labels_meta[r];
      return std::format(
          "{}[{}].{}", l.class_name, l.variable_uid, l.constraint_name);
    }
    return std::format("row#{}", r);
  };
  const auto entry_name =
      [&](const std::optional<ColIndex>& c, const std::optional<RowIndex>& r)
  {
    return std::format(
        "{} in {}",
        col_name(static_cast<std::size_t>(c.value_or(ColIndex {0}).value_of())),
        row_name(
            static_cast<std::size_t>(r.value_or(RowIndex {0}).value_of())));
  };

  // ── Per-row-type coefficient statistics ──────────────────────────────
  // Classify rows by constraint type (extracted from row names) and
  // compute per-type min/max |coefficient|.  Computed after row
  // equilibration so stats reflect the actual matrix sent to the solver.
  std::vector<FlatLinearProblem::RowTypeStatsEntry> row_type_stats_vec;
  if (do_stats && !rownm.empty()) {
    row_type_stats_vec = compute_row_type_stats(matval, matind, rownm, nrows);
  }

  // ── Global objective scaling ──────────────────────────────────────
  // Divide all objective coefficients by scale_objective to improve
  // numerical conditioning.  Applied after equilibration since it is
  // a uniform divisor that does not affect relative magnitudes.
  const auto scale_obj = opts.scale_objective;
  if (scale_obj != 1.0) {
    const auto inv_scale = 1.0 / scale_obj;
    for (auto& v : objval) {
      v *= inv_scale;
    }
  }

  // ── Ranges of the LP as the solver receives it ────────────────────
  // One pass over the columns and one over the rows; the matrix range is
  // known already.  A fixed column cannot move the optimum, so its cost
  // does not count; its bound does.
  LpRanges ranges;
  if (do_stats) {
    MagnitudeScan cost;
    MagnitudeScan bounds;
    for (std::size_t c = 0; c < ncols; ++c) {
      if (collb[c] != colub[c]) {
        cost.add(objval[c], c);
      }
      bounds.add(collb[c], c);
      bounds.add(colub[c], c);
    }
    MagnitudeScan rhs;
    for (std::size_t r = 0; r < nrows; ++r) {
      rhs.add(rowlb[r], r);
      rhs.add(rowub[r], r);
    }
    const auto named = [](const MagnitudeScan& found, const auto& name)
    {
      if (found.empty()) {
        return LpRange {};
      }
      return LpRange {
          .min =
              {
                  .value = found.min(),
                  .where = name(found.min_position()),
              },
          .max =
              {
                  .value = found.max(),
                  .where = name(found.max_position()),
              },
      };
    };
    ranges.cost = named(cost, col_name);
    ranges.bounds = named(bounds, col_name);
    ranges.rhs = named(rhs, row_name);
    if (stats_max_col_idx && stats_min_col_idx) {
      ranges.matrix = {
          .min =
              {
                  .value = stats_min,
                  .where = entry_name(stats_min_col_idx, stats_min_row_idx),
              },
          .max =
              {
                  .value = stats_max,
                  .where = entry_name(stats_max_col_idx, stats_max_row_idx),
              },
      };
    }
  }

  // ── LP_QUALITY verdict (Phase 3) ──────────────────────────────────
  // Once-per-flatten emission of the post-equilibration coefficient
  // envelope.  Reads only the locally-tracked stats_* values populated
  // during the pre/post-equilibration sweeps above (O(1)) — no extra
  // matrix scan.  Skipped silently when the matrix is empty (stats
  // would be the default 0/inf sentinels) or the validation option is
  // explicitly disabled.
  if (do_stats && stats_nnz > 0 && opts.validation.effective_enable()) {
    const double effective_min =
        (stats_min_col_idx && stats_min < std::numeric_limits<double>::max())
        ? stats_min
        : 0.0;
    // Tiny entries have their own warning: the ratio is that of the rest.
    const double ratio = stats_max
        / (regular_min < std::numeric_limits<double>::max()
               ? regular_min
               : std::max(effective_min, 1e-30));

    // Locate the offending col/row from the always-populated label-meta
    // vectors.  Every SparseCol / SparseRow that reaches the LP through
    // the per-element `*_lp.cpp` builders MUST set `class_name`; if any
    // metadata at all has been populated in this LP we treat a missing
    // `class_name` for a min/max coefficient as a programming error and
    // throw — silently logging an anonymous coefficient hides the bug.
    // Pure unit-test LPs that build raw `SparseCol{}` / `SparseRow{}`
    // (no element pipeline) have all-empty metadata and are exempt:
    // there is nothing to enforce.
    const auto* cmax = try_at(col_labels_meta, stats_max_col_idx);
    const auto* cmin = try_at(col_labels_meta, stats_min_col_idx);
    const auto* rmax = try_at(row_labels_meta, stats_max_row_idx);
    const auto* rmin = try_at(row_labels_meta, stats_min_row_idx);

    const auto any_col_metadata = std::ranges::any_of(
        col_labels_meta, [](const auto& l) { return !l.class_name.empty(); });
    const auto any_row_metadata = std::ranges::any_of(
        row_labels_meta, [](const auto& l) { return !l.class_name.empty(); });

    if (any_col_metadata) {
      if (cmax == nullptr || cmax->class_name.empty()) {
        throw std::runtime_error(std::format(
            "LP_QUALITY: max col index {} has missing or empty class_name "
            "— every SparseCol added to the LP must set `.class_name`; "
            "check the *_lp.cpp builder that produced col {}",
            stats_max_col_idx ? stats_max_col_idx->value_of() : -1,
            stats_max_col_idx ? stats_max_col_idx->value_of() : -1));
      }
      if (cmin == nullptr || cmin->class_name.empty()) {
        throw std::runtime_error(std::format(
            "LP_QUALITY: min col index {} has missing or empty class_name "
            "— every SparseCol added to the LP must set `.class_name`; "
            "check the *_lp.cpp builder that produced col {}",
            stats_min_col_idx ? stats_min_col_idx->value_of() : -1,
            stats_min_col_idx ? stats_min_col_idx->value_of() : -1));
      }
    }
    if (any_row_metadata) {
      if (rmax == nullptr || rmax->class_name.empty()) {
        throw std::runtime_error(std::format(
            "LP_QUALITY: max row index {} has missing or empty class_name "
            "— every SparseRow added to the LP must set `.class_name`; "
            "check the *_lp.cpp builder that produced row {}",
            stats_max_row_idx ? stats_max_row_idx->value_of() : -1,
            stats_max_row_idx ? stats_max_row_idx->value_of() : -1));
      }
      if (rmin == nullptr || rmin->class_name.empty()) {
        throw std::runtime_error(std::format(
            "LP_QUALITY: min row index {} has missing or empty class_name "
            "— every SparseRow added to the LP must set `.class_name`; "
            "check the *_lp.cpp builder that produced row {}",
            stats_min_row_idx ? stats_min_row_idx->value_of() : -1,
            stats_min_row_idx ? stats_min_row_idx->value_of() : -1));
      }
    }

    const bool have_full = any_col_metadata && any_row_metadata;

    const double max_threshold = opts.validation.effective_coeff_warn_max();
    const double ratio_threshold = opts.lp_coeff_ratio_threshold.value_or(
        DefaultRef<Real> {"lp-matrix", "lp-coeff-ratio-threshold"});
    const bool max_exceeds = stats_max > max_threshold;
    const bool ratio_exceeds = ratio > ratio_threshold;
    const bool any_threshold_hit = max_exceeds || ratio_exceeds;

    // Per-cell LP_QUALITY is verbose (one line per scene × phase ×
    // flatten), so the unconditional emission lives at debug level — at
    // info level we only fire on a real conditioning issue.  Skip the
    // entire block when neither path will produce output: no threshold
    // hit AND debug logging disabled.  This is the common case in a
    // healthy run.  Costs one virtual call (`should_log`) per flatten,
    // vs. building `ctx_prefix` + invoking format machinery on every
    // call.
    auto* logger = spdlog::default_logger_raw();
    const bool emit_anything = any_threshold_hit
        || (logger != nullptr && logger->should_log(spdlog::level::debug));
    if (!emit_anything) {
      // nothing to log — leave fast
    } else {
      // Build `[s14 p46]` prefix only now that we know we'll log.
      // spdlog formats the message lazily through fmt::format_to, so
      // the args themselves cost nothing until the per-emission call.
      const std::string ctx_prefix = (opts.flatten_scene_uid.has_value()
                                      && opts.flatten_phase_uid.has_value())
          ? std::format("[s{} p{}] ",
                        opts.flatten_scene_uid->value(),
                        opts.flatten_phase_uid->value())
          : std::string {};

      // Two emission paths share the same content; only the level
      // differs.  spdlog::log itself short-circuits when the level is
      // disabled, so passing `level::debug` for healthy runs incurs only
      // a level check (no formatting) when debug logging is off.
      const auto emit_full = [&](spdlog::level::level_enum lvl)
      {
        GTOPT_LOG(lvl,
                  "{}LP_QUALITY: nnz={} max={:.2e} [col={} {}[{}].{} row={} "
                  "{}[{}].{}] min={:.2e} [col={} {}[{}].{} row={} {}[{}].{}] "
                  "ratio={:.2e}",
                  ctx_prefix,
                  stats_nnz,
                  stats_max,
                  stats_max_col_idx->value_of(),
                  cmax->class_name,
                  cmax->variable_uid,
                  cmax->variable_name,
                  stats_max_row_idx->value_of(),
                  rmax->class_name,
                  rmax->variable_uid,
                  rmax->constraint_name,
                  effective_min,
                  stats_min_col_idx->value_of(),
                  cmin->class_name,
                  cmin->variable_uid,
                  cmin->variable_name,
                  stats_min_row_idx->value_of(),
                  rmin->class_name,
                  rmin->variable_uid,
                  rmin->constraint_name,
                  ratio);
      };
      const auto emit_short = [&](spdlog::level::level_enum lvl)
      {
        GTOPT_LOG(lvl,
                  "{}LP_QUALITY: nnz={} max={:.2e} min={:.2e} ratio={:.2e}",
                  ctx_prefix,
                  stats_nnz,
                  stats_max,
                  effective_min,
                  ratio);
      };

      // `aggregate_warnings` (default): a threshold hit is logged per cell
      // at DEBUG and counted in `LpDiagTally`, which emits ONE summary
      // WARN per run instead of one per (scene, phase) cell.
      const bool aggregate = opts.validation.effective_aggregate_warnings();
      const auto level = (any_threshold_hit && !aggregate)
          ? spdlog::level::warn
          : spdlog::level::debug;
      if (have_full) {
        emit_full(level);
      } else {
        emit_short(level);
      }
      if (any_threshold_hit && aggregate) {
        auto& tally = LpDiagTally::instance();
        if (max_exceeds) {
          tally.record(
              "LP_QUALITY max |coeff| EXCEEDS threshold",
              1,
              /*new_cell=*/true,
              have_full ? std::format("{}max |coeff|={:.2e} [col {}[{}].{} row "
                                      "{}[{}].{}] > {:.2e}",
                                      ctx_prefix,
                                      stats_max,
                                      cmax->class_name,
                                      cmax->variable_uid,
                                      cmax->variable_name,
                                      rmax->class_name,
                                      rmax->variable_uid,
                                      rmax->constraint_name,
                                      max_threshold)
                        : std::format("{}max |coeff|={:.2e} > {:.2e}",
                                      ctx_prefix,
                                      stats_max,
                                      max_threshold));
        }
        if (ratio_exceeds) {
          tally.record("LP_QUALITY coefficient ratio EXCEEDS threshold",
                       1,
                       /*new_cell=*/true,
                       std::format("{}ratio={:.2e} > {:.2e}",
                                   ctx_prefix,
                                   ratio,
                                   ratio_threshold));
        }
      }
      if (any_threshold_hit && !aggregate) {
        // Spell out which threshold tripped on warn-level lines.
        if (max_exceeds) {
          if (have_full) {
            SPDLOG_WARN(
                "{}LP_QUALITY: max |coeff|={:.2e} [col={} {}[{}].{} row={} "
                "{}[{}].{}] EXCEEDS threshold {:.2e}",
                ctx_prefix,
                stats_max,
                stats_max_col_idx->value_of(),
                cmax->class_name,
                cmax->variable_uid,
                cmax->variable_name,
                stats_max_row_idx->value_of(),
                rmax->class_name,
                rmax->variable_uid,
                rmax->constraint_name,
                max_threshold);
          } else {
            SPDLOG_WARN(
                "{}LP_QUALITY: max |coeff|={:.2e} EXCEEDS threshold {:.2e}",
                ctx_prefix,
                stats_max,
                max_threshold);
          }
        }
        if (ratio_exceeds) {
          SPDLOG_WARN("{}LP_QUALITY: ratio={:.2e} EXCEEDS threshold {:.2e}",
                      ctx_prefix,
                      ratio,
                      ratio_threshold);
        }
      }
    }
  }

  // ── LP_QUALITY: entries far below the solver tolerances ───────────
  // Usually a rounding difference that should be 0.  One summary line per
  // run (`aggregate_warnings`), with the count and the first names.
  if (do_stats && stats_tiny > 0 && opts.validation.effective_enable()) {
    const std::string ctx_prefix = (opts.flatten_scene_uid.has_value()
                                    && opts.flatten_phase_uid.has_value())
        ? std::format("[s{} p{}] ",
                      opts.flatten_scene_uid->value(),
                      opts.flatten_phase_uid->value())
        : std::string {};
    std::string names;
    for (const auto& [value, col, row] : first_tiny) {
      if (col) {
        names += std::format("{}{} = {:.1e}",
                             names.empty() ? "" : ", ",
                             entry_name(col, row),
                             value);
      }
    }
    const auto example = std::format(
        "{}{}; smallest {:.1e}, {}",
        ctx_prefix,
        names,
        stats_min,
        regular_min < std::numeric_limits<double>::max()
            ? std::format("smallest of the others {:.1e}", regular_min)
            : std::string {"no other entries"});
    const auto kind = std::format(
        "LP_QUALITY tiny matrix entries |a| < {:.0e} at build", tiny_limit);
    if (opts.validation.effective_aggregate_warnings()) {
      SPDLOG_DEBUG("{}: {}: {}", kind, stats_tiny, example);
      LpDiagTally::instance().record(
          kind, stats_tiny, /*new_cell=*/true, example);
    } else {
      SPDLOG_WARN("{}: {}: {}", kind, stats_tiny, example);
    }
  }

  // ── LP_QUALITY: column / row BOUND envelope (Phase 3b) ────────────────
  // Distinct from the coefficient (matrix-value) checks above — this scans
  // the post-flatten BOUND vectors (collb / colub / rowlb / rowub), not the
  // matrix coefficients.  GPU first-order / heuristic solvers (cuOpt
  // feasibility-jump, PDLP) choke on two bound pathologies the coefficient
  // verdict cannot see:
  //   (a) a *free* column — both bounds at the ±infinity sentinel — which
  //       has no box to project onto; and
  //   (b) a very large *finite* bound (|b| >= 1e7) on a column or a row,
  //       which wrecks the proximal-step / primal-dual scaling.
  // Reports a count plus the first offending element name at warn level;
  // gated by the same validation toggle as the coefficient verdict.
  if (opts.validation.effective_enable()) {
    constexpr double kLargeBound = 1.0e7;
    // Structurally free columns (`SparseCol::structural_free`, e.g.
    // `Reservoir.extraction` with fmin / fmax unset) are expected free:
    // skipped by the FREE-column count unless `warn_structural_free`.
    const std::span<const std::uint8_t> expected_free =
        opts.validation.effective_warn_structural_free()
        ? std::span<const std::uint8_t> {}
        : std::span<const std::uint8_t> {colfree};
    const auto envelope = scan_bound_envelope(collb,
                                              colub,
                                              rowlb,
                                              rowub,
                                              m_infinity_,
                                              kLargeBound,
                                              expected_free,
                                              matbeg,
                                              objval);
    const auto [free_cols,
                first_free_col,
                big_cols,
                first_big_col,
                big_rows,
                first_big_row,
                structural_free_cols,
                unused_free_cols] = envelope;

    if (structural_free_cols > 0) {
      SPDLOG_DEBUG(
          "LP_QUALITY: {} structurally free column(s) (bounded by their "
          "rows, e.g. Reservoir.extraction with fmin/fmax unset) not "
          "reported",
          structural_free_cols);
    }
    if (unused_free_cols > 0) {
      SPDLOG_DEBUG(
          "LP_QUALITY: {} free column(s) without entries and without cost not "
          "reported",
          unused_free_cols);
    }

    if (envelope.any()) {
      const std::string ctx_prefix = (opts.flatten_scene_uid.has_value()
                                      && opts.flatten_phase_uid.has_value())
          ? std::format("[s{} p{}] ",
                        opts.flatten_scene_uid->value(),
                        opts.flatten_phase_uid->value())
          : std::string {};

      // `aggregate_warnings` (default): per-cell line at DEBUG plus one
      // `LpDiagTally` record; the run emits one summary WARN per kind.
      const bool aggregate = opts.validation.effective_aggregate_warnings();
      const auto level = aggregate ? spdlog::level::debug : spdlog::level::warn;
      const auto report = [&](std::string_view kind,
                              std::size_t count,
                              const std::string& line,
                              const std::string& example)
      {
        GTOPT_LOG(level, "{}LP_QUALITY: {}", ctx_prefix, line);
        if (aggregate) {
          LpDiagTally::instance().record(
              kind, count, /*new_cell=*/true, ctx_prefix + example);
        }
      };
      if (free_cols > 0) {
        const auto first = std::format(
            "{} (col {})", col_name(first_free_col), first_free_col);
        report("LP_QUALITY FREE column(s) [both bounds infinite]",
               free_cols,
               std::format("{} FREE column(s) [both bounds infinite] "
                           "— first {}",
                           free_cols,
                           first),
               first);
      }
      if (big_cols > 0) {
        const auto first =
            std::format("{} (col {})", col_name(first_big_col), first_big_col);
        report(std::format("LP_QUALITY column(s) with |bound| >= {:.0e}",
                           kLargeBound),
               big_cols,
               std::format("{} column(s) with |bound| >= {:.0e} — first {}",
                           big_cols,
                           kLargeBound,
                           first),
               first);
      }
      if (big_rows > 0) {
        const auto first =
            std::format("{} (row {})", row_name(first_big_row), first_big_row);
        report(std::format("LP_QUALITY row(s) with |bound| >= {:.0e}",
                           kLargeBound),
               big_rows,
               std::format("{} row(s) with |bound| >= {:.0e} — first {}",
                           big_rows,
                           kLargeBound,
                           first),
               first);
      }
    }
  }

  return {
      .ncols = static_cast<fp_index_t>(ncols),
      .nrows = static_cast<fp_index_t>(nrows),
      .matbeg = std::move(matbeg),
      .matind = std::move(matind),
      .matval = std::move(matval),
      .collb = std::move(collb),
      .colub = std::move(colub),
      .objval = std::move(objval),
      .rowlb = std::move(rowlb),
      .rowub = std::move(rowub),
      .colint = std::move(colint),
      // Copy (not move) the SOS2 sets: the source LinearProblem may be
      // reused (e.g. tests calling flatten() twice on the same problem
      // to compare LpMatrixOptions variants) and we must keep its
      // sos2_sets intact.  Cheap in practice — empty for the vast
      // majority of LPs, and bounded by the per-line K count for the
      // tangent_signed_flow L-secant path (issue #504).
      .sos2_sets = sos2_sets,
      .fast_start_cols = fast_start_cols,
      .col_scales = std::move(col_scales),
      .row_scales = std::move(row_scales_vec),
      .equilibration_method = eq_method,
      .pin_logic_rows = pin_rows,
      .drop_tiny_cut_coeffs = opts.drop_tiny_cut_coeffs.value_or(
          LpMatrixOptions::default_drop_tiny_cut_coeffs),
      .cut_coeff_raw_rel_eps = opts.cut_coeff_raw_rel_eps.value_or(
          LpMatrixOptions::default_cut_coeff_raw_rel_eps),
      .scale_objective = scale_obj,
      // `m_obj_constant_` is on the physical (user-facing) cost
      // scale; convert to the LP raw scale so that
      // `LinearInterface::get_obj_value_raw()` can compose it
      // additively with the solver's raw value (and
      // `get_obj_value()` falls out as raw × scale_objective).
      .obj_constant_raw = m_obj_constant_ / scale_obj,
      .colnm = std::move(colnm),
      .rownm = std::move(rownm),
      .colmp = std::move(colmp),
      .rowmp = std::move(rowmp),
      // Bundle the scene-invariant label vectors behind a shared_ptr so a
      // phase's scenes can later share one copy (PlanningLP cross-scene
      // dedup).  make_shared once per flatten — negligible vs the label
      // strings it wraps.
      .label_meta = std::make_shared<const FlatLpMeta>(FlatLpMeta {
          .col_labels_meta = std::move(col_labels_meta),
          .row_labels_meta = std::move(row_labels_meta),
      }),
      .col_cost_scale_types = std::move(col_cost_scale_types),
      .row_cost_scale_types = std::move(row_cost_scale_types),
      .name = pname,  // always copy (trivially small, enables multiple flatten)
      .stats_nnz = stats_nnz,
      .stats_zeroed = stats_zeroed,
      .stats_max_abs = stats_max,
      .stats_min_abs =
          stats_min_col_idx ? stats_min : std::numeric_limits<double>::max(),
      .stats_max_col = stats_max_col_idx,
      .stats_min_col = stats_min_col_idx,
      .stats_max_col_name = std::move(stats_max_col_name),
      .stats_min_col_name = std::move(stats_min_col_name),
      .stats_tiny = stats_tiny,
      .stats_ranges = std::move(ranges),
      .row_type_stats = std::move(row_type_stats_vec),
      .variable_scale_map = std::move(m_vsm_),
      .label_maker = effective_lm,
      .non_finite = std::move(non_finite),
  };
}

std::vector<FlatLinearProblem::RowTypeStatsEntry> compute_row_type_stats(
    std::span<const double> matval,
    std::span<const FlatLinearProblem::index_t> matind,
    std::span<const std::string> rownm,
    std::size_t nrows)
{
  std::vector<double> row_max(nrows, 0.0);
  std::vector<double> row_min(nrows, std::numeric_limits<double>::max());
  std::vector<size_t> row_nnz(nrows, 0);

  for (size_t k = 0; k < matval.size(); ++k) {
    const auto r = static_cast<size_t>(matind[k]);
    const double av = std::abs(matval[k]);
    if (av > 0.0) {
      ++row_nnz[r];
      row_max[r] = std::max(row_max[r], av);
      row_min[r] = std::min(row_min[r], av);
    }
  }

  const auto extract_row_type = [](std::string_view name) -> std::string_view
  {
    if (name.empty()) {
      return "unknown";
    }
    const auto first_sep = name.find('_');
    if (first_sep == std::string_view::npos) {
      return name;
    }
    const auto rest = name.substr(first_sep + 1);
    const auto second_sep = rest.find('_');
    return rest.substr(0, second_sep);
  };

  struct TypeAccum
  {
    size_t count {};
    size_t nnz {};
    double max_abs {};
    double min_abs {std::numeric_limits<double>::max()};
  };
  std::unordered_map<std::string_view, TypeAccum> type_map;
  map_reserve(type_map, 32);

  for (size_t r = 0; r < nrows; ++r) {
    const auto type = extract_row_type(rownm[r]);
    auto& acc = type_map[type];
    ++acc.count;
    acc.nnz += row_nnz[r];
    acc.max_abs = std::max(acc.max_abs, row_max[r]);
    if (row_nnz[r] > 0) {
      acc.min_abs = std::min(acc.min_abs, row_min[r]);
    }
  }

  std::vector<FlatLinearProblem::RowTypeStatsEntry> stats;
  stats.reserve(type_map.size());
  for (auto& [type, acc] : type_map) {
    stats.push_back({
        .type = std::string(type),
        .count = acc.count,
        .nnz = acc.nnz,
        .max_abs = acc.max_abs,
        .min_abs = acc.min_abs,
    });
  }

  std::ranges::sort(
      stats,
      [](const auto& a, const auto& b)
      {
        const double ra =
            (a.min_abs > 0.0 && a.min_abs < std::numeric_limits<double>::max())
            ? a.max_abs / a.min_abs
            : 1.0;
        const double rb =
            (b.min_abs > 0.0 && b.min_abs < std::numeric_limits<double>::max())
            ? b.max_abs / b.min_abs
            : 1.0;
        // Ties (e.g. every all-unit row type has ratio 1) break by type
        // name: `type_map` is a hash map, so its iteration order must not
        // decide the order of the stats table and its log lines.
        if (ra != rb) {
          return ra > rb;
        }
        return a.type < b.type;
      });
  return stats;
}

BoundEnvelopeReport scan_bound_envelope(
    std::span<const double> collb,
    std::span<const double> colub,
    std::span<const double> rowlb,
    std::span<const double> rowub,
    double infinity,
    double large_bound,
    std::span<const std::uint8_t> expected_free,
    std::span<const FlatLinearProblem::index_t> matbeg,
    std::span<const double> objval) noexcept
{
  const auto is_unused = [&](std::size_t c)
  {
    return c + 1 < matbeg.size() && matbeg[c] == matbeg[c + 1]
        && c < objval.size() && objval[c] == 0.0;
  };
  const auto is_inf = [infinity](double b) { return std::abs(b) >= infinity; };
  const auto is_big = [&](double b)
  { return !is_inf(b) && std::abs(b) >= large_bound; };

  BoundEnvelopeReport report;
  for (std::size_t c = 0; c < collb.size(); ++c) {
    if (collb[c] <= -infinity && colub[c] >= infinity) {
      if (c < expected_free.size() && expected_free[c] != 0) {
        ++report.structural_free_cols;
      } else if (is_unused(c)) {
        ++report.unused_free_cols;
      } else if (report.free_cols++ == 0) {
        report.first_free_col = c;
      }
    }
    if ((is_big(collb[c]) || is_big(colub[c])) && report.big_cols++ == 0) {
      report.first_big_col = c;
    }
  }
  for (std::size_t r = 0; r < rowlb.size(); ++r) {
    if ((is_big(rowlb[r]) || is_big(rowub[r])) && report.big_rows++ == 0) {
      report.first_big_row = r;
    }
  }
  return report;
}

std::expected<FlatLinearProblem::index_t, std::int64_t> csc_starts_from_counts(
    std::span<FlatLinearProblem::index_t> starts) noexcept
{
  assert(!starts.empty());
  const auto counts = starts.first(starts.size() - 1);
  std::int64_t total = 0;
  for (const auto count : counts) {
    total += count;
  }
  if (total > lp_index_limit) [[unlikely]] {
    return std::unexpected(total);
  }
  // Every partial sum is <= total <= INT32_MAX: the int32 sum cannot wrap.
  FlatLinearProblem::index_t cumsum = 0;
  for (auto& slot : counts) {
    const auto count = slot;
    slot = cumsum;
    cumsum += count;
  }
  starts.back() = cumsum;
  return cumsum;
}

std::string lp_nnz_overflow_message(std::int64_t nnz,
                                    std::size_t ncols,
                                    std::size_t nrows,
                                    std::string_view lp_name)
{
  return std::format(
      "LP '{}' has {} nonzeros, which exceeds the 32-bit limit ({}) of the "
      "solver APIs (ncols={}, nrows={}); reduce the problem size (fewer "
      "blocks, stages or scenarios per LP) or split it",
      lp_name.empty() ? std::string_view {"<unnamed>"} : lp_name,
      nnz,
      lp_index_limit,
      ncols,
      nrows);
}

FlatLinearProblem::index_t checked_lp_index(std::size_t n,
                                            std::string_view what,
                                            std::string_view where)
{
  if (const auto v = checked_integral<FlatLinearProblem::index_t>(n)) [[likely]]
  {
    return *v;
  }
  throw std::overflow_error(
      std::format("{}: {} {} exceeds the 32-bit limit ({}) of the solver APIs",
                  where,
                  n,
                  what,
                  lp_index_limit));
}

}  // namespace gtopt
