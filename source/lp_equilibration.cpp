/**
 * @file      lp_equilibration.cpp
 * @brief     Implementation of the per-row equilibration primitives.
 * @date      2026-04-20
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <gtopt/lp_build_parallel.hpp>
#include <gtopt/lp_equilibration.hpp>

namespace gtopt
{

// ── Fast sqrt implementations ───────────────────────────────────────
// Ruiz scaling is iterative and self-correcting, so an approximate sqrt
// only affects convergence speed, not final accuracy.
namespace
{
/// IEEE 754 exponent halving (~2-3% accuracy, ~1 cycle).
[[nodiscard]] inline auto sqrt_ieee_halve(double x) noexcept -> double
{
  auto bits = std::bit_cast<std::uint64_t>(x);
  bits = (bits >> 1U) + 0x1FF8'0000'0000'0000ULL;
  return std::bit_cast<double>(bits);
}

/// IEEE halve + one Newton-Raphson step (~0.1% accuracy).
[[nodiscard]] inline auto sqrt_newton1(double x) noexcept -> double
{
  const double y = sqrt_ieee_halve(x);
  return 0.5 * (y + (x / y));
}

/// Dispatch to the selected sqrt method.
[[nodiscard]] inline auto fast_sqrt(double x, FastSqrtMethod method) noexcept
    -> double
{
  switch (method) {
    case FastSqrtMethod::ieee_halve:
      return sqrt_ieee_halve(x);
    case FastSqrtMethod::newton1:
      return sqrt_newton1(x);
    case FastSqrtMethod::std_sqrt:
      return std::sqrt(x);
  }
  return sqrt_ieee_halve(x);
}

/// Effective "no bound" threshold: the caller's solver infinity capped at
/// `DblMax`.  A solver whose infinity is a true IEEE `+inf` (HiGHS) would
/// otherwise let the in-memory `DblMax` sentinel pass the `< infinity` test
/// and get scaled into a huge-but-finite ~1e303 bound.
[[nodiscard]] constexpr double cap_infinity(double infinity) noexcept
{
  return std::min(infinity, std::numeric_limits<double>::max());
}
}  // namespace

double equilibrate_row_in_place(std::span<double> elements,
                                double& rowlb,
                                double& rowub,
                                double infinity) noexcept
{
  infinity = cap_infinity(infinity);
  // 1. Find max |coeff| over the row's non-zeros.
  double max_abs = 0.0;
  for (const double v : elements) {
    max_abs = std::max(max_abs, std::abs(v));
  }

  // Empty, all-zero, or already-normalised: skip the pass.  The
  // idempotency check (==1.0) is deliberately strict so that a caller
  // passing in an already-normalised row from a previous equilibrate
  // call gets the expected 1.0 back (no compounding scale).
  if (max_abs == 0.0 || max_abs == 1.0) {
    return 1.0;
  }

  // 2. Scale coefficients in place.  Multiplying by the reciprocal
  //    matches `apply_row_max_equilibration` and avoids N divides; a
  //    subnormal max_abs (< 1 / DBL_MAX ~ 5.56e-309) has no finite
  //    reciprocal, so that row divides directly (#1214: the
  //    coefficients became Inf / NaN).
  const double inv = 1.0 / max_abs;
  if (std::isfinite(inv)) {
    for (double& v : elements) {
      v *= inv;
    }
  } else {
    for (double& v : elements) {
      v /= max_abs;
    }
  }

  // 3. Scale finite bounds, preserve ±infinity sentinels.
  const auto scale = [&](double& b)
  { b = std::isfinite(inv) ? b * inv : b / max_abs; };
  if (rowlb > -infinity) {
    scale(rowlb);
  }
  if (rowub < infinity) {
    scale(rowub);
  }

  return max_abs;
}

double equilibrate_row_ruiz_in_place(std::span<const int> columns,
                                     std::span<double> elements,
                                     std::span<const double> col_scales,
                                     double& rowlb,
                                     double& rowub,
                                     double infinity) noexcept
{
  // Fold frozen column scales into the new row's coefficients.  Any
  // column index outside the saved `col_scales` span (rare — would
  // indicate a column appended after load_flat) is treated as scale
  // 1.0, matching the behaviour of `get_col_scale`.
  const auto n_col_scales = col_scales.size();
  const auto n = std::min(columns.size(), elements.size());
  for (std::size_t k = 0; k < n; ++k) {
    const auto j = static_cast<std::size_t>(columns[k]);
    if (j < n_col_scales) {
      elements[k] *= col_scales[j];
    }
  }

  // Row-max normalise on top of the column-scaled coefficients so the
  // combined new-row entries match the equilibrated matrix profile.
  return equilibrate_row_in_place(elements, rowlb, rowub, infinity);
}

// ── Row-max equilibration (single pass) ─────────────────────────────
// Scale each row so that its largest |coefficient| becomes 1.0.
// Returns the per-row scale factors (max |coeff| per row, or 1.0 for
// empty rows).

std::vector<double> apply_row_max_equilibration(
    std::span<const std::int32_t> matind,
    std::span<double> matval,
    std::span<double> rowlb,
    std::span<double> rowub,
    double infinity,
    std::span<const std::int32_t> rowpin)
{
  infinity = cap_infinity(infinity);
  // Bulk row-max equilibration used at build time.  The per-row scaling
  // math is shared conceptually with the single-row
  // `equilibrate_row_in_place` primitive above; this variant just stays
  // CSC-oriented because it already holds the whole matrix in hand.
  const auto nrows = rowlb.size();

  // 1. Compute row max |coefficient| from the CSC matrix.
  std::vector<double> row_scales(nrows, 0.0);
  for (size_t k = 0; k < matval.size(); ++k) {
    const auto r = static_cast<size_t>(matind[k]);
    row_scales[r] = std::max(row_scales[r], std::abs(matval[k]));
  }

  // 2. Convert to reciprocals (1/scale); use 1.0 for empty rows and for
  //    pinned rows (`rowpin`: row factor stays 1).
  //    Multiplying by reciprocal is ~4x faster than dividing.  A
  //    subnormal row max (< 1 / DBL_MAX ~ 5.56e-309) has no finite
  //    reciprocal: that row keeps its max in `row_max` and divides
  //    (#1214: it became Inf, and the returned scale 0).
  std::vector<double> row_max;
  for (size_t r = 0; r < nrows; ++r) {
    auto& s = row_scales[r];
    const double inv = (s > 0.0) ? (1.0 / s) : 1.0;
    if (!std::isfinite(inv)) {
      if (row_max.empty()) {
        row_max.assign(nrows, 0.0);
      }
      row_max[r] = s;
    }
    s = inv;
  }
  for (const auto idx : rowpin) {
    const auto r = static_cast<size_t>(idx);
    if (r < nrows) {
      row_scales[r] = 1.0;
      if (!row_max.empty()) {
        row_max[r] = 0.0;
      }
    }
  }
  // the divisor of a subnormal-max row, 0 for the others
  const auto divisor = [&](size_t r)
  { return row_max.empty() ? 0.0 : row_max[r]; };

  // 3. Apply scaling to matrix coefficients using reciprocal multiply.
  for (size_t k = 0; k < matval.size(); ++k) {
    const auto r = static_cast<size_t>(matind[k]);
    if (const double m = divisor(r); m > 0.0) {
      matval[k] /= m;
    } else {
      matval[k] *= row_scales[r];
    }
  }

  // 4. Scale row bounds (RHS), preserving infinite bounds.
  for (size_t r = 0; r < nrows; ++r) {
    const double rs = row_scales[r];
    if (rs != 1.0) {
      const double m = divisor(r);
      const auto scale = [&](double& b) { b = m > 0.0 ? b / m : b * rs; };
      if (rowlb[r] > -infinity) {
        scale(rowlb[r]);
      }
      if (rowub[r] < infinity) {
        scale(rowub[r]);
      }
    }
  }

  // 5. Invert back to scale factors for the caller (who expects max-abs).
  for (size_t r = 0; r < nrows; ++r) {
    auto& s = row_scales[r];
    if (const double m = divisor(r); m > 0.0) {
      s = m;
    } else if (s != 1.0) {
      s = 1.0 / s;
    }
  }

  return row_scales;
}

// ── Ruiz, chunked ───────────────────────────────────────────────────
// The iterations of `apply_ruiz_scaling` over `nchunks` fixed contiguous
// column / row ranges, one thread each.  Every element gets the same
// arithmetic as the serial loop; the only cross-chunk reductions are
// maxima (the row infinity-norms, through a CAS on the IEEE bit pattern:
// for non-negative doubles the bit order is the numeric order, and a NaN
// never wins, as in `std::max(row, NaN)`; and `max_deviation`), which do
// not depend on the order.  Bit-identical to the serial loop.
namespace
{

void ruiz_iterations_chunked(std::span<const std::int32_t> matbeg,
                             std::span<const std::int32_t> matind,
                             std::span<double> matval,
                             std::span<double> rowlb,
                             std::span<double> rowub,
                             std::span<double> collb,
                             std::span<double> colub,
                             std::span<double> objval,
                             std::span<double> col_scales,
                             const std::vector<bool>& is_pinned_col,
                             const std::vector<bool>& is_pinned_row,
                             std::vector<double>& cum_row_scales,
                             double infinity,
                             FastSqrtMethod sqrt_method,
                             int max_iterations,
                             double tolerance,
                             std::size_t nchunks)
{
  const auto nrows = rowlb.size();
  const auto ncols = collb.size();

  std::vector<std::uint64_t> row_norm_bits(nrows);
  std::vector<double> col_inf_norm(ncols);
  std::vector<double> row_factor(nrows);
  std::vector<double> col_factor(ncols);
  std::vector<double> chunk_deviation(nchunks);

  for (int iter = 0; iter < max_iterations; ++iter) {
    // 1. Row and column infinity-norms.
    parallel_ranges(
        nrows,
        nchunks,
        [&](std::size_t rb, std::size_t re)
        {
          std::fill(row_norm_bits.begin() + static_cast<std::ptrdiff_t>(rb),
                    row_norm_bits.begin() + static_cast<std::ptrdiff_t>(re),
                    std::uint64_t {0});
        });
    parallel_ranges(
        ncols,
        nchunks,
        [&](std::size_t jb, std::size_t je)
        {
          for (auto j = jb; j < je; ++j) {
            const auto beg = static_cast<size_t>(matbeg[j]);
            const auto end = static_cast<size_t>(matbeg[j + 1]);
            double cmax = 0.0;
            for (size_t k = beg; k < end; ++k) {
              const double av = std::abs(matval[k]);
              const auto r = static_cast<size_t>(matind[k]);
              const std::atomic_ref<std::uint64_t> slot {row_norm_bits[r]};
              auto cur = slot.load(std::memory_order_relaxed);
              while (av > std::bit_cast<double>(cur)
                     && !slot.compare_exchange_weak(
                         cur,
                         std::bit_cast<std::uint64_t>(av),
                         std::memory_order_relaxed))
              {}
              cmax = std::max(cmax, av);
            }
            col_inf_norm[j] = cmax;
          }
        });

    // 2. Row reciprocal factors (pinned / empty rows keep 1 and are left
    //    out of the convergence test).
    std::ranges::fill(chunk_deviation, 0.0);
    parallel_chunks(nchunks,
                    [&](std::size_t c)
                    {
                      const auto [rb, re] = chunk_range(nrows, nchunks, c);
                      double dev = 0.0;
                      for (auto r = rb; r < re; ++r) {
                        const auto n = std::bit_cast<double>(row_norm_bits[r]);
                        const bool balance = !is_pinned_row[r] && n > 0.0;
                        if (balance) {
                          dev = std::max(dev, std::abs(n - 1.0));
                        }
                        row_factor[r] =
                            balance ? 1.0 / fast_sqrt(n, sqrt_method) : 1.0;
                      }
                      // 3. Column reciprocal factors; pinned columns keep 1.
                      const auto [jb, je] = chunk_range(ncols, nchunks, c);
                      for (auto j = jb; j < je; ++j) {
                        if (is_pinned_col[j]) [[unlikely]] {
                          col_factor[j] = 1.0;
                          continue;
                        }
                        const double n = col_inf_norm[j];
                        if (n > 0.0) {
                          dev = std::max(dev, std::abs(n - 1.0));
                          col_factor[j] = 1.0 / fast_sqrt(n, sqrt_method);
                        } else {
                          col_factor[j] = 1.0;
                        }
                      }
                      chunk_deviation[c] = dev;
                    });
    double max_deviation = 0.0;
    for (const auto d : chunk_deviation) {
      max_deviation = std::max(max_deviation, d);
    }
    if (max_deviation < tolerance) {
      break;
    }

    // 4. + 6. Scale the coefficients, column bounds and objective.
    parallel_ranges(ncols,
                    nchunks,
                    [&](std::size_t jb, std::size_t je)
                    {
                      for (auto j = jb; j < je; ++j) {
                        const auto beg = static_cast<size_t>(matbeg[j]);
                        const auto end = static_cast<size_t>(matbeg[j + 1]);
                        const double cf = col_factor[j];
                        for (size_t k = beg; k < end; ++k) {
                          const auto r = static_cast<size_t>(matind[k]);
                          matval[k] *= row_factor[r] * cf;
                        }
                        if (cf != 1.0) {
                          const double cf_inv = 1.0 / cf;
                          if (collb[j] > -infinity) {
                            collb[j] *= cf_inv;
                          }
                          if (colub[j] < infinity) {
                            colub[j] *= cf_inv;
                          }
                          objval[j] *= cf;
                          col_scales[j] *= cf;
                        }
                      }
                    });

    // 5. + 7. Scale the row bounds and accumulate the row scales.
    parallel_ranges(nrows,
                    nchunks,
                    [&](std::size_t rb, std::size_t re)
                    {
                      for (auto r = rb; r < re; ++r) {
                        const double rf = row_factor[r];
                        if (rf != 1.0) {
                          if (rowlb[r] > -infinity) {
                            rowlb[r] *= rf;
                          }
                          if (rowub[r] < infinity) {
                            rowub[r] *= rf;
                          }
                        }
                        cum_row_scales[r] /= rf;
                      }
                    });
  }
}

}  // namespace

// ── Ruiz geometric-mean iterative scaling ───────────────────────────
// Alternately normalizes rows and columns by sqrt(infinity-norm) until
// convergence.  Updates row_scales, col_scales, row/col bounds and
// objective coefficients.
//
// Reference: Ruiz, D. (2001) "A scaling algorithm to equilibrate both
// rows and columns norms in matrices".

std::vector<double> apply_ruiz_scaling(std::span<const std::int32_t> matbeg,
                                       std::span<const std::int32_t> matind,
                                       std::span<double> matval,
                                       std::span<double> rowlb,
                                       std::span<double> rowub,
                                       std::span<double> collb,
                                       std::span<double> colub,
                                       std::span<double> objval,
                                       std::span<double> col_scales,
                                       std::span<const std::int32_t> colpin,
                                       double infinity,
                                       FastSqrtMethod sqrt_method,
                                       int max_iterations,
                                       double tolerance,
                                       std::span<const std::int32_t> rowpin,
                                       std::size_t nchunks)
{
  infinity = cap_infinity(infinity);
  const auto nrows = rowlb.size();
  const auto ncols = collb.size();

  // ``colpin`` carries column indices exempt from rescaling — the
  // union of (a) integer-declared columns (where a non-unit scale
  // would turn the physical bound 1 into a non-integer LP upper bound
  // and break backend integer enforcement) and (b) ``pin_scale``-
  // tagged semantically-binary continuous columns (LP-relaxed
  // commitment status / startup / shutdown — see SparseCol::pin_scale
  // and task #50).  Build a dense bitmap so the inner loops branch
  // O(1) without a linear-scan of ``colpin`` per iteration.
  std::vector<bool> is_pinned_col(ncols, false);
  for (const auto idx : colpin) {
    const auto j = static_cast<size_t>(idx);
    if (j < ncols) {
      is_pinned_col[j] = true;
    }
  }

  // Pinned rows (`rowpin`, `SparseRow::pin_scale`) keep row factor 1 in
  // every iteration; their entries still count in the column norms.
  std::vector<bool> is_pinned_row(nrows, false);
  for (const auto idx : rowpin) {
    const auto r = static_cast<size_t>(idx);
    if (r < nrows) {
      is_pinned_row[r] = true;
    }
  }

  // Cumulative row scales (product of per-iteration sqrt factors).
  std::vector<double> cum_row_scales(nrows, 1.0);

  std::vector<double> row_inf_norm(nrows);
  std::vector<double> col_inf_norm(ncols);
  std::vector<double> row_factor(nrows);
  std::vector<double> col_factor(ncols);

  if (nchunks > 1 && ncols > 0) {
    ruiz_iterations_chunked(matbeg,
                            matind,
                            matval,
                            rowlb,
                            rowub,
                            collb,
                            colub,
                            objval,
                            col_scales,
                            is_pinned_col,
                            is_pinned_row,
                            cum_row_scales,
                            infinity,
                            sqrt_method,
                            max_iterations,
                            tolerance,
                            nchunks);
    return cum_row_scales;
  }

  for (int iter = 0; iter < max_iterations; ++iter) {
    // 1. Compute row and column infinity-norms in a single CSC pass.
    std::ranges::fill(row_inf_norm, 0.0);
    for (size_t j = 0; j < ncols; ++j) {
      const auto beg = static_cast<size_t>(matbeg[j]);
      const auto end = static_cast<size_t>(matbeg[j + 1]);
      double cmax = 0.0;
      for (size_t k = beg; k < end; ++k) {
        const double av = std::abs(matval[k]);
        const auto r = static_cast<size_t>(matind[k]);
        row_inf_norm[r] = std::max(row_inf_norm[r], av);
        cmax = std::max(cmax, av);
      }
      col_inf_norm[j] = cmax;
    }

    // 2. Compute row reciprocal factors and track convergence.
    //    Store 1/sqrt(norm) so we multiply instead of divide (~4x faster).
    double max_deviation = 0.0;
    for (size_t r = 0; r < nrows; ++r) {
      const double n = row_inf_norm[r];
      // Pinned rows (and empty rows) keep factor 1 and are left out of
      // the convergence test.
      const bool balance = !is_pinned_row[r] && n > 0.0;
      if (balance) {
        max_deviation = std::max(max_deviation, std::abs(n - 1.0));
      }
      row_factor[r] = balance ? 1.0 / fast_sqrt(n, sqrt_method) : 1.0;
    }

    // 3. Compute column reciprocal factors and track convergence.
    //    Pinned columns are kept at col_factor = 1.0 — see the
    //    ``is_pinned_col`` rationale at the top of this function.
    for (size_t j = 0; j < ncols; ++j) {
      if (is_pinned_col[j]) [[unlikely]] {
        col_factor[j] = 1.0;
        continue;
      }
      const double n = col_inf_norm[j];
      if (n > 0.0) {
        max_deviation = std::max(max_deviation, std::abs(n - 1.0));
        col_factor[j] = 1.0 / fast_sqrt(n, sqrt_method);
      } else {
        col_factor[j] = 1.0;
      }
    }
    if (max_deviation < tolerance) {
      break;
    }

    // 4. Apply row + column scaling to matrix coefficients.
    //    row_factor/col_factor are reciprocals, so multiply.
    for (size_t j = 0; j < ncols; ++j) {
      const auto beg = static_cast<size_t>(matbeg[j]);
      const auto end = static_cast<size_t>(matbeg[j + 1]);
      const double cf = col_factor[j];
      for (size_t k = beg; k < end; ++k) {
        const auto r = static_cast<size_t>(matind[k]);
        matval[k] *= row_factor[r] * cf;
      }
    }

    // 5. Scale row bounds, preserving infinite bounds.
    for (size_t r = 0; r < nrows; ++r) {
      const double rf = row_factor[r];
      if (rf != 1.0) {
        if (rowlb[r] > -infinity) {
          rowlb[r] *= rf;
        }
        if (rowub[r] < infinity) {
          rowub[r] *= rf;
        }
      }
    }

    // 6. Scale column bounds and objective.
    //    Column scaling substitutes y_j = x_j / col_factor[j]:
    //    col_factor is 1/sqrt(norm), so:
    //      collb /= col_factor (= *= sqrt(norm))
    //      colub /= col_factor (= *= sqrt(norm))
    //      objval *= col_factor
    //      col_scales *= col_factor
    for (size_t j = 0; j < ncols; ++j) {
      const double cf = col_factor[j];
      if (cf != 1.0) {
        const double cf_inv = 1.0 / cf;
        if (collb[j] > -infinity) {
          collb[j] *= cf_inv;
        }
        if (colub[j] < infinity) {
          colub[j] *= cf_inv;
        }
        objval[j] *= cf;
        col_scales[j] *= cf;
      }
    }

    // 7. Accumulate row scales (reciprocal: divide instead of multiply).
    for (size_t r = 0; r < nrows; ++r) {
      cum_row_scales[r] /= row_factor[r];
    }
  }

  return cum_row_scales;
}

}  // namespace gtopt
