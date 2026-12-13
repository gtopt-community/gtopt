/**
 * @file      sparse_lu.cpp
 * @brief     Sparse LU layer: facade, builtin backend, backend registry
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/sparse_lu_backend.hpp>

namespace gtopt::sparse_lu
{

std::string_view backend_name(Backend b) noexcept
{
  switch (b) {
    case Backend::builtin:
      return "builtin";
    case Backend::klu:
      return "klu";
    case Backend::eigen:
      return "eigen";
    case Backend::superlu:
      return "superlu";
  }
  return "?";
}

namespace
{
/// `text` equals the lowercase `name` up to ASCII case.  Locale-free
/// (std::tolower depends on the C locale) and allocation-free.
[[nodiscard]] constexpr bool ascii_iequals(std::string_view text,
                                           std::string_view name) noexcept
{
  return std::ranges::equal(text,
                            name,
                            [](char a, char b)
                            { return gtopt::detail::to_lower_char(a) == b; });
}
}  // namespace

std::optional<Backend> parse_backend(std::string_view name) noexcept
{
  for (const auto b :
       {
           Backend::builtin,
           Backend::klu,
           Backend::eigen,
           Backend::superlu,
       })
  {
    if (ascii_iequals(name, backend_name(b))) {
      return b;
    }
  }
  return std::nullopt;
}

std::string_view pivot_mode_name(PivotMode m) noexcept
{
  switch (m) {
    case PivotMode::relative:
      return "relative";
    case PivotMode::absolute:
      return "absolute";
  }
  return "?";
}

std::optional<PivotMode> parse_pivot_mode(std::string_view name) noexcept
{
  for (const auto m : {PivotMode::relative, PivotMode::absolute}) {
    if (ascii_iequals(name, pivot_mode_name(m))) {
      return m;
    }
  }
  return std::nullopt;
}

Pattern detail::finish_pattern(Index n,
                               ISpan<const RawEntry> entries,
                               IndexVector<Index>& slot)
{
  Pattern p;
  p.n = n;
  // m <= INT32_MAX: `add` throws std::length_error past it (IndexVector)
  const Index m = entries.size();
  // An entry outside [0, n) x [0, n) or n outside [0, INT32_MAX): no CSC
  // is built (it would index out of bounds); the empty col_ptr makes
  // `analyze` return `invalid`, every slot is -1.
  const bool in_range =
      n >= 0 && n < std::numeric_limits<Index>::max()
      && std::ranges::all_of(
          entries,
          [&](const RawEntry& e)
          { return e.row >= 0 && e.row < n && e.col >= 0 && e.col < n; });
  if (!in_range) {
    slot.assign(m, -1);
    return p;
  }
  // sort the entry indices by (col, row), merge duplicates.  Two
  // counting-sort passes (LSD: by row, then stably by column) give the
  // order of a stable comparison sort by (col, row), ties in `add`
  // order, in O(m + n) instead of O(m log m).
  IndexVector<Index> idx(m);
  {
    IndexVector<Index> by_row(m);
    IndexVector<Index> start(n + 1);
    const auto pass = [&](auto key, const auto& in, IndexVector<Index>& out)
    {
      std::ranges::fill(start, Index {0});
      for (const Index k : in) {
        ++start[key(entries[k]) + 1];
      }
      std::partial_sum(start.begin(), start.end(), start.begin());
      for (const Index k : in) {
        out[start[key(entries[k])]++] = k;
      }
    };
    pass([](const RawEntry& e) { return e.row; }, indices(entries), by_row);
    pass([](const RawEntry& e) { return e.col; }, by_row, idx);
  }
  slot.assign(m, -1);
  p.col_ptr.assign(n + 1, 0);
  p.row_idx.reserve(m);
  Index nnz = 0;
  Index last_row = -1;
  Index last_col = -1;
  for (const Index k : idx) {
    const auto& e = entries[k];
    if (e.row != last_row || e.col != last_col) {
      p.row_idx.push_back(e.row);
      ++nnz;
      ++p.col_ptr[e.col + 1];
      last_row = e.row;
      last_col = e.col;
    }
    slot[k] = nnz - 1;
  }
  std::partial_sum(p.col_ptr.begin(), p.col_ptr.end(), p.col_ptr.begin());
  return p;
}

// --------------------------------------------------------------------
// builtin backend: static pivot order (the caller's), up-looking LU
// with the row patterns of L and U computed once by `analyze`.
// --------------------------------------------------------------------
namespace
{

struct BuiltinSymbolic : detail::BuiltinRows
{
  Index n {0};
  /// Options::block_pivot_starts (empty: none declared): 1 at each k of
  /// a declared pair (k, k+1); u01[k] = 1 when U(k, :) starts with k+1
  /// (the block's B01 slot), l10[k] = 1 when L(k+1, :) ends with k (B10)
  IndexVector<char> block_start {}, u01 {}, l10 {};
};

struct BuiltinNumeric
{
  IndexVector<double> l, u, d, w;
  double tol {1e-12};
  PivotMode mode {PivotMode::relative};
  double growth_limit {0.0};  ///< 0 = off
  /// Options::pivot_perturbation / perturbation_limit
  bool perturb {false};
  std::int32_t perturb_limit {0};
  std::int32_t perturbations {0};  ///< of the last factor
  /// 2x2 block pivots of the last factor (sized n only when pairs are
  /// declared): blk[k] = 1 when (k, k+1) is a block pivot, its
  /// off-diagonals B01 / B10 (d[k], d[k+1] hold B00 / B11; the U slot of
  /// B01 and the L slot of B10 hold 0)
  IndexVector<char> blk {};
  IndexVector<double> b01 {}, b10 {};
  std::int32_t nblocks {0};
  /// Element growth of the last factor (NumericStats::last_growth, ...):
  /// max|U| / max|A| (U with its diagonal), and the largest per-row
  /// ratio max(|d_k|, max_j |u_kj|) / max_j |a_kj| with its row; -1 when
  /// not computed (`absolute` mode without growth_limit: no row maxima)
  /// or the factor failed before its end
  double growth {-1.0};
  double row_growth {-1.0};
  Index row_growth_row {-1};
};

/// The growth record of a factor: the totals and the worst row.
struct GrowthTrack
{
  double a_max {0.0};  ///< max |A|
  double u_max {0.0};  ///< max |U|, diagonal included
  Index u_arg {0};  ///< row of u_max
  double row_max {-1.0};  ///< worst per-row ratio
  Index row_arg {-1};

  /// rows [i, i + 1 or i] with their largest |A| and |U| entries
  void add(Index i, double a_row, double u_row) noexcept
  {
    a_max = std::max(a_max, a_row);
    if (u_row > u_max) {
      u_max = u_row;
      u_arg = i;
    }
    if (a_row > 0.0) {
      if (const double r = u_row / a_row; r > row_max) {
        row_max = r;
        row_arg = i;
      }
    }
  }
  /// into `f` (the stats of the facade)
  void store(BuiltinNumeric& f) const noexcept
  {
    f.growth = a_max > 0.0 ? u_max / a_max : -1.0;
    f.row_growth = row_max;
    f.row_growth_row = row_arg;
  }
};

/// [[a, b], [c, d]] [x; y] = [r; s] by Gaussian elimination with
/// partial pivoting inside the 2x2 block; r, s become x, y.  The caller
/// made sure the block is nonsingular (its determinant test).
void solve2(
    double a, double b, double c, double d, double& r, double& s) noexcept
{
  if (std::abs(c) > std::abs(a)) {
    std::swap(a, c);
    std::swap(b, d);
    std::swap(r, s);
  }
  const double m = c / a;
  const double y = (s - (m * r)) / (d - (m * b));
  const double x = (r - (b * y)) / a;
  r = x;
  s = y;
}

/// sqrt(eps) = 2^-26 exactly: the static-pivot perturbation (Li & Demmel)
constexpr double k_sqrt_eps = 0x1p-26;

Status builtin_analyze(const Pattern& p,
                       // the static pivot order needs no pivot option at
                       // analyze; only the declared block pairs shape it
                       const Options& opts,
                       void** out,
                       Index* index) noexcept
{
  try {
    auto s = std::make_unique<BuiltinSymbolic>();
    s->n = p.n;
    const std::span<const Index> starts {opts.block_pivot_starts};
    const auto st = detail::builtin_rows(
        p, std::numeric_limits<Index>::max(), *s, *index, starts);
    if (st != Status::ok) {
      return st;
    }
    if (!starts.empty()) {
      s->block_start.assign(p.n, 0);
      s->u01.assign(p.n, 0);
      s->l10.assign(p.n, 0);
      for (const Index k : starts) {
        s->block_start[k] = 1;
        s->u01[k] = static_cast<char>(s->u_ptr[k] < s->u_ptr[k + 1]
                                      && s->u_col[s->u_ptr[k]] == k + 1);
        s->l10[k] = static_cast<char>(s->l_ptr[k + 1] < s->l_ptr[k + 2]
                                      && s->l_col[s->l_ptr[k + 2] - 1] == k);
      }
    }
    *out = s.release();
    return Status::ok;
  } catch (const std::bad_alloc&) {
    return Status::out_of_memory;
  } catch (...) {
    return Status::failed;
  }
}

void builtin_free_symbolic(void* s) noexcept
{
  const std::unique_ptr<BuiltinSymbolic> own {static_cast<BuiltinSymbolic*>(s)};
}

std::size_t builtin_symbolic_bytes(const void* sp) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  return sizeof(s)
      + (sizeof(Index)
         * (s.a_ptr.capacity() + s.a_col.capacity() + s.a_pos.capacity()
            + s.l_ptr.capacity() + s.l_col.capacity() + s.u_ptr.capacity()
            + s.u_col.capacity()))
      + s.block_start.capacity() + s.u01.capacity() + s.l10.capacity();
}

Status builtin_create(  // the sizes come from the symbolic object
    const Pattern& /*p*/,
    const Options& opts,
    const void* sp,
    void** out) noexcept
{
  try {
    const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
    auto num = std::make_unique<BuiltinNumeric>();
    num->l.assign(s.l_col.size(), 0.0);
    num->u.assign(s.u_col.size(), 0.0);
    num->d.assign(s.n, 0.0);
    num->w.assign(s.n, 0.0);
    num->tol = opts.pivot_tolerance;
    num->mode = opts.pivot_mode;
    num->growth_limit = opts.growth_limit;
    num->perturb = opts.pivot_perturbation;
    num->perturb_limit = opts.perturbation_limit;
    if (!s.block_start.empty()) {
      num->blk.assign(s.n, 0);
      num->b01.assign(s.n, 0.0);
      num->b10.assign(s.n, 0.0);
    }
    *out = num.release();
    return Status::ok;
  } catch (const std::bad_alloc&) {
    return Status::out_of_memory;
  } catch (...) {
    // noexcept: any other exception (std::length_error from a size
    // past IndexVector's INT32_MAX, ...) must not reach std::terminate.
    // No test injects one: every size here comes from a symbolic that
    // `analyze` already built, so only bad_alloc is reachable.
    return Status::failed;
  }
}

// The pivot tests rely on strict IEEE 754 arithmetic: `v * 0.0` is NaN
// exactly when v is NaN or ±Inf, `x > tol` is false for a NaN x, and
// isfinite() is not folded to true.  -ffast-math / -ffinite-math-only
// let the compiler assume no NaN / Inf and drop all of it, silently
// accepting a non-finite factorisation.
static_assert(std::numeric_limits<double>::is_iec559,
              "the sparse LU pivot tests need IEEE 754 doubles");
#if defined(__FAST_MATH__) \
    || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__)
#  error "sparse_lu.cpp must not be built with -ffast-math / -ffinite-math-only"
#endif

/// One row of the up-looking LU with declared 2x2 block pairs
/// (`builtin_factor_blocks`): what the pivot tests read.
struct BlockRow
{
  double di {0.0};
  double a_row {0.0};
  double u_row {0.0};
  double poison {0.0};
  /// w[skip] when the row skipped the elimination by row `skip` (the
  /// B10 entry of a block's second row), else 0
  double skipped {0.0};
};

/// Row i of L, D, U: as `builtin_factor` (scalar pivots: the same
/// operations in the same order), except that (a) a block pivot (k, k+1)
/// used earlier eliminates columns k and k+1 together, [l_ik, l_ik+1] =
/// [w_k, w_k+1] B_k^-1, and (b) with `skip` >= 0 (the second row of a
/// block being tried) column `skip` is not eliminated: its value is
/// returned in `skipped` and its L slot holds 0.  Leaves w clean.
BlockRow builtin_block_row(const BuiltinSymbolic& s,
                           BuiltinNumeric& f,
                           const double* values,
                           Index i,
                           Index skip) noexcept
{
  double* w = f.w.data();
  const Index* l_col = s.l_col.data();
  const Index* u_col = s.u_col.data();
  double* l = f.l.data();
  double* u = f.u.data();
  const double* d = f.d.data();
  BlockRow r;
  for (Index q = s.a_ptr[i]; q < s.a_ptr[i + 1]; ++q) {
    const double v = values[s.a_pos[q]];
    w[s.a_col[q]] = v;
    r.a_row = std::max(r.a_row, std::abs(v));
    r.poison += v * 0.0;
  }
  const auto eliminate = [&](Index k, double lik)
  {
    // a block row's B01 slot holds 0: skip it (k + 1 is eliminated
    // with the block, not by this update)
    const Index q0 = s.u_ptr[k] + ((f.blk[k] != 0 && s.u01[k] != 0) ? 1 : 0);
    if (lik != 0.0) {
      for (Index q = q0; q < s.u_ptr[k + 1]; ++q) {
        w[u_col[q]] -= lik * u[q];
      }
    }
  };
  for (Index p = s.l_ptr[i]; p < s.l_ptr[i + 1]; ++p) {
    const Index k = l_col[p];
    if (k == skip) {
      r.skipped = w[k];
      r.poison += r.skipped * 0.0;
      l[p] = 0.0;
      w[k] = 0.0;
      continue;
    }
    if (f.blk[k] != 0) {
      // block (k, k+1): the symbolic union puts k + 1 at p + 1
      double lk = w[k];
      double lk1 = w[k + 1];
      solve2(d[k], f.b10[k], f.b01[k], d[k + 1], lk, lk1);  // B^T y = w
      l[p] = lk;
      l[p + 1] = lk1;
      w[k] = 0.0;
      w[k + 1] = 0.0;
      eliminate(k, lk);
      eliminate(k + 1, lk1);
      r.poison += (lk + lk1) * 0.0;
      ++p;
      continue;
    }
    const double lik = w[k] / d[k];
    l[p] = lik;
    w[k] = 0.0;
    eliminate(k, lik);
    r.poison += lik * 0.0;
  }
  r.di = w[i];
  f.d[i] = r.di;
  w[i] = 0.0;
  for (Index q = s.u_ptr[i]; q < s.u_ptr[i + 1]; ++q) {
    const double v = w[u_col[q]];
    u[q] = v;
    w[u_col[q]] = 0.0;
    r.u_row = std::max(r.u_row, std::abs(v));
    r.poison += v * 0.0;
  }
  return r;
}

/// `builtin_factor` with declared 2x2 block pairs (`Options::
/// block_pivot_starts`, relative mode).  Row k of a pair whose scalar
/// pivot fails: row k+1 is computed without the elimination by row k,
/// and the block B = [[d_k, u_k,k+1], [w_k+1,k, d_k+1]] is the pivot when
/// |det B| > tol · s_k · s_k+1.  Otherwise the scalar remedies of
/// `builtin_factor` (perturbation, else failure at k); row k+1 is then
/// recomputed as a scalar row by the next iteration (every row is
/// computed from A afresh).
Status builtin_factor_blocks(const BuiltinSymbolic& s,
                             BuiltinNumeric& f,
                             const double* values,
                             Index* index) noexcept
{
  const Index n = s.n;
  double* u = f.u.data();
  double* d = f.d.data();
  const bool growth = f.growth_limit > 0.0;
  GrowthTrack g;
  f.growth = -1.0;
  f.row_growth = -1.0;
  f.row_growth_row = -1;
  f.perturbations = 0;
  f.nblocks = 0;
  std::ranges::fill(f.blk, char {0});
  for (Index i = 0; i < n; ++i) {
    const auto r = builtin_block_row(s, f, values, i, -1);
    double di = r.di;
    const double s_i = std::max(r.a_row, r.u_row);
    const double scale = s_i + r.poison;
    if (!std::isfinite(di) || !(std::abs(di) > f.tol * scale)) {
      if (s.block_start[i] != 0 && std::isfinite(di) && std::isfinite(scale)) {
        const auto r2 = builtin_block_row(s, f, values, i + 1, i);
        const double b01 = s.u01[i] != 0 ? u[s.u_ptr[i]] : 0.0;
        const double b10 = r2.skipped;
        const double d1 = r2.di;
        const double s_1 =
            std::max({r2.a_row, r2.u_row, std::abs(b10)}) + r2.poison;
        const double det = (di * d1) - (b01 * b10);
        if (std::isfinite(det) && std::isfinite(s_1)
            && std::abs(det) > f.tol * s_i * s_1)
        {
          f.blk[i] = 1;
          f.b01[i] = b01;
          f.b10[i] = b10;
          if (s.u01[i] != 0) {
            u[s.u_ptr[i]] = 0.0;  // B01 lives in b01 now
          }
          ++f.nblocks;
          // the block's rows count together (relative mode: the row
          // maxima are always there)
          g.add(i,
                std::max(r.a_row, r2.a_row),
                std::max({std::abs(di),
                          std::abs(d1),
                          std::abs(b01),
                          std::abs(b10),
                          r.u_row,
                          r2.u_row}));
          ++i;  // row i + 1 is done
          continue;
        }
      }
      if (f.perturb && std::isfinite(di) && std::isfinite(scale) && s_i > 0.0
          && f.perturbations < f.perturb_limit)
      {
        di = std::copysign(k_sqrt_eps * s_i, di);
        d[i] = di;
        ++f.perturbations;
      } else {
        *index = i;
        return di == 0.0 ? Status::singular : Status::tiny_pivot;
      }
    }
    g.add(i, r.a_row, std::max(std::abs(di), r.u_row));
  }
  g.store(f);
  if (growth && g.u_max > f.growth_limit * g.a_max) {
    *index = g.u_arg;
    return Status::growth;
  }
  return Status::ok;
}

/// `builtin_solve` with 2x2 block pivots: the forward sweep is the same
/// (a block's L slot holds 0); the backward sweep keeps the second row of
/// a block undivided and solves the block at its first row.
void builtin_solve_blocks(const BuiltinSymbolic& s,
                          const BuiltinNumeric& f,
                          double* b) noexcept
{
  const Index n = s.n;
  const Index* l_ptr = s.l_ptr.data();
  const Index* l_col = s.l_col.data();
  const Index* u_ptr = s.u_ptr.data();
  const Index* u_col = s.u_col.data();
  const double* l = f.l.data();
  const double* u = f.u.data();
  const double* d = f.d.data();
  for (Index i = 0; i < n; ++i) {
    double acc = b[i];
    for (Index p = l_ptr[i]; p < l_ptr[i + 1]; ++p) {
      acc -= l[p] * b[l_col[p]];
    }
    b[i] = acc;
  }
  for (Index i = n; i-- > 0;) {
    const bool first = f.blk[i] != 0;
    const Index q0 = u_ptr[i] + ((first && s.u01[i] != 0) ? 1 : 0);
    double acc = b[i];
    for (Index q = q0; q < u_ptr[i + 1]; ++q) {
      acc -= u[q] * b[u_col[q]];
    }
    if (i > 0 && f.blk[i - 1] != 0) {
      b[i] = acc;  // second row of a block: solved with the first
    } else if (first) {
      double x1 = b[i + 1];
      solve2(d[i], f.b01[i], f.b10[i], d[i + 1], acc, x1);
      b[i] = acc;
      b[i + 1] = x1;
    } else {
      b[i] = acc / d[i];
    }
  }
}

/// `builtin_solve_transpose` with 2x2 block pivots: (D + U)^T y = b by
/// rows, a block solved with B^T at its first row before both rows of U
/// scatter; L^T unchanged (a block's L slot holds 0).
void builtin_solve_transpose_blocks(const BuiltinSymbolic& s,
                                    const BuiltinNumeric& f,
                                    double* b) noexcept
{
  const Index n = s.n;
  const Index* l_ptr = s.l_ptr.data();
  const Index* l_col = s.l_col.data();
  const Index* u_ptr = s.u_ptr.data();
  const Index* u_col = s.u_col.data();
  const double* l = f.l.data();
  const double* u = f.u.data();
  const double* d = f.d.data();
  const auto scatter = [&](Index i, Index q0, double yi)
  {
    if (yi != 0.0) {
      for (Index q = q0; q < u_ptr[i + 1]; ++q) {
        b[u_col[q]] -= u[q] * yi;
      }
    }
  };
  for (Index i = 0; i < n; ++i) {
    if (f.blk[i] != 0) {
      double y0 = b[i];
      double y1 = b[i + 1];
      solve2(d[i], f.b10[i], f.b01[i], d[i + 1], y0, y1);  // B^T y = b
      b[i] = y0;
      b[i + 1] = y1;
      scatter(i, u_ptr[i] + (s.u01[i] != 0 ? 1 : 0), y0);
      scatter(i + 1, u_ptr[i + 1], y1);
      ++i;
      continue;
    }
    const double yi = b[i] / d[i];
    b[i] = yi;
    scatter(i, u_ptr[i], yi);
  }
  for (Index i = n; i-- > 0;) {
    const double xi = b[i];
    if (xi != 0.0) {
      for (Index p = l_ptr[i]; p < l_ptr[i + 1]; ++p) {
        b[l_col[p]] -= l[p] * xi;
      }
    }
  }
}

/// The pivot tests (Options::pivot_mode, growth_limit) need, per row
/// k, the largest |a_kj| and |u_kj|; they are taken while the row is
/// scattered and copied out, so they cost one |·| and max per entry of
/// A and of L + U (and a multiply-add that turns any NaN / Inf of the
/// row into a NaN scale), nothing per elimination flop.
Status builtin_factor(const void* sp,
                      void* np,
                      const double* values,
                      Index* index) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  auto& f = *static_cast<BuiltinNumeric*>(np);
  if (!s.block_start.empty()) {
    return builtin_factor_blocks(s, f, values, index);
  }
  const Index n = s.n;
  double* w = f.w.data();
  const Index* l_col = s.l_col.data();
  const Index* u_col = s.u_col.data();
  double* l = f.l.data();
  double* u = f.u.data();
  double* d = f.d.data();
  const bool relative = f.mode == PivotMode::relative;
  const bool growth = f.growth_limit > 0.0;
  const bool scan = relative || growth;
  GrowthTrack g;  // growth and the stats, whenever the row maxima exist
  f.growth = -1.0;
  f.row_growth = -1.0;
  f.row_growth_row = -1;
  f.perturbations = 0;
  for (Index i = 0; i < n; ++i) {
    double a_row = 0.0;
    double u_row = 0.0;
    // NaN when row i of A, its L multipliers or its U entries hold a
    // NaN / Inf (v * 0.0 is NaN for a non-finite v, else 0).  Not
    // redundant: std::max drops a NaN operand, so a_row / u_row miss it,
    // and a non-finite entry off the pivot need not reach d_i (the
    // elimination only touches the columns of U(k,:), and the
    // `lik != 0.0` skip never forms 0 * Inf).  Without it a NaN / Inf
    // off the diagonal could pass the pivot test.
    double poison = 0.0;
    for (Index q = s.a_ptr[i]; q < s.a_ptr[i + 1]; ++q) {
      const double v = values[s.a_pos[q]];
      w[s.a_col[q]] = v;
      if (scan) {
        a_row = std::max(a_row, std::abs(v));
        poison += v * 0.0;
      }
    }
    for (Index p = s.l_ptr[i]; p < s.l_ptr[i + 1]; ++p) {
      const Index k = l_col[p];
      const double lik = w[k] / d[k];
      l[p] = lik;
      w[k] = 0.0;
      if (lik != 0.0) {
        for (Index q = s.u_ptr[k]; q < s.u_ptr[k + 1]; ++q) {
          w[u_col[q]] -= lik * u[q];
        }
      }
      if (scan) {
        poison += lik * 0.0;
      }
    }
    double di = w[i];
    d[i] = di;
    w[i] = 0.0;
    for (Index q = s.u_ptr[i]; q < s.u_ptr[i + 1]; ++q) {
      const double v = w[u_col[q]];
      u[q] = v;
      w[u_col[q]] = 0.0;
      if (scan) {
        u_row = std::max(u_row, std::abs(v));
        poison += v * 0.0;
      }
    }
    // rows below i were not started: w is clean on every return
    const double scale = relative ? std::max(a_row, u_row) + poison : 1.0;
    if (!std::isfinite(di) || !(std::abs(di) > f.tol * scale)) {
      // static-pivot perturbation (relative mode only, `analyze` checks):
      // a finite tiny pivot of a finite, nonzero row becomes
      // sign(d_i)·sqrt(eps)·s_i, within the cap
      const double s_i = std::max(a_row, u_row);
      if (f.perturb && std::isfinite(di) && std::isfinite(scale) && s_i > 0.0
          && f.perturbations < f.perturb_limit)
      {
        di = std::copysign(k_sqrt_eps * s_i, di);
        d[i] = di;
        ++f.perturbations;
      } else {
        *index = i;
        return di == 0.0 ? Status::singular : Status::tiny_pivot;
      }
    }
    if (scan) {
      g.add(i, a_row, std::max(std::abs(di), u_row));
    }
  }
  if (scan) {
    g.store(f);
  }
  if (growth && g.u_max > f.growth_limit * g.a_max) {
    *index = g.u_arg;
    return Status::growth;
  }
  return Status::ok;
}

Status builtin_solve(const void* sp, void* np, double* b) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
  if (f.nblocks > 0) {
    builtin_solve_blocks(s, f, b);
    return Status::ok;
  }
  // the hottest call of the Newton loop: hoist every array out of the
  // loops, as builtin_factor does (same operations, same order)
  const Index n = s.n;
  const Index* l_ptr = s.l_ptr.data();
  const Index* l_col = s.l_col.data();
  const Index* u_ptr = s.u_ptr.data();
  const Index* u_col = s.u_col.data();
  const double* l = f.l.data();
  const double* u = f.u.data();
  const double* d = f.d.data();
  for (Index i = 0; i < n; ++i) {
    double acc = b[i];
    for (Index p = l_ptr[i]; p < l_ptr[i + 1]; ++p) {
      acc -= l[p] * b[l_col[p]];
    }
    b[i] = acc;
  }
  for (Index i = n; i-- > 0;) {
    double acc = b[i];
    for (Index q = u_ptr[i]; q < u_ptr[i + 1]; ++q) {
      acc -= u[q] * b[u_col[q]];
    }
    b[i] = acc / d[i];
  }
  return Status::ok;
}

/// A = L (D + U), L unit lower, U strictly upper, both stored by rows
/// (static order: no permutation).  A^T x = b: (D + U)^T y = b, a
/// forward sweep by the rows of U (= the columns of U^T), then L^T x =
/// y, a backward sweep by the rows of L; each entry read once.
Status builtin_solve_transpose(const void* sp, void* np, double* b) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
  if (f.nblocks > 0) {
    builtin_solve_transpose_blocks(s, f, b);
    return Status::ok;
  }
  const Index n = s.n;
  const Index* l_ptr = s.l_ptr.data();
  const Index* l_col = s.l_col.data();
  const Index* u_ptr = s.u_ptr.data();
  const Index* u_col = s.u_col.data();
  const double* l = f.l.data();
  const double* u = f.u.data();
  const double* d = f.d.data();
  for (Index i = 0; i < n; ++i) {
    const double yi = b[i] / d[i];
    b[i] = yi;
    if (yi != 0.0) {
      for (Index q = u_ptr[i]; q < u_ptr[i + 1]; ++q) {
        b[u_col[q]] -= u[q] * yi;
      }
    }
  }
  for (Index i = n; i-- > 0;) {
    const double xi = b[i];
    if (xi != 0.0) {
      for (Index p = l_ptr[i]; p < l_ptr[i + 1]; ++p) {
        b[l_col[p]] -= l[p] * xi;
      }
    }
  }
  return Status::ok;
}

void builtin_free_numeric(void* np) noexcept
{
  const std::unique_ptr<BuiltinNumeric> own {static_cast<BuiltinNumeric*>(np)};
}

std::size_t builtin_numeric_bytes(const void* np) noexcept
{
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
  return sizeof(BuiltinNumeric)
      + (sizeof(double)
         * (f.l.capacity() + f.u.capacity() + f.d.capacity() + f.w.capacity()
            + f.b01.capacity() + f.b10.capacity()))
      + f.blk.capacity();
}

std::size_t builtin_fill(const void* np) noexcept
{
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
  // container sizes: summed as std::size_t (three Index sizes may
  // exceed INT32_MAX together)
  return f.l.std().size() + f.u.std().size() + f.d.std().size();
}

const char* builtin_version() noexcept
{
  return "gtopt";
}

constexpr Symbolic::Ops k_builtin_ops {
    .abi = k_backend_abi,
    .backend = Backend::builtin,
    .license = "AGPL-3.0-or-later (gtopt)",
    .version = builtin_version,
    .analyze = builtin_analyze,
    .free_symbolic = builtin_free_symbolic,
    .symbolic_bytes = builtin_symbolic_bytes,
    .create = builtin_create,
    .factor = builtin_factor,
    .refactor = builtin_factor,
    .solve = builtin_solve,
    .free_numeric = builtin_free_numeric,
    .numeric_bytes = builtin_numeric_bytes,
    .fill_nnz = builtin_fill,
    .solve_transpose = builtin_solve_transpose,
};

}  // namespace

namespace detail
{

Status builtin_rows(const Pattern& p,
                    Index fill_limit,
                    BuiltinRows& s,
                    Index& index,
                    std::span<const Index> block_starts) noexcept
{
  try {
    const Index n = p.n;
    // CSR of A
    s.a_ptr.assign(n + 1, 0);
    for (const Index r : p.row_idx) {
      ++s.a_ptr[r + 1];
    }
    for (Index i = 0; i < n; ++i) {
      s.a_ptr[i + 1] += s.a_ptr[i];
    }
    s.a_col.resize(p.nnz());
    s.a_pos.resize(p.nnz());
    {
      auto next = s.a_ptr;
      for (Index j = 0; j < n; ++j) {
        for (Index q = p.col_ptr[j]; q < p.col_ptr[j + 1]; ++q) {
          const Index at = next[p.row_idx[q]]++;
          s.a_col[at] = j;
          s.a_pos[at] = q;
        }
      }
    }
    // symbolic up-looking factorisation: row i of L∪U is the closure
    // of A(i,:) under "k < i in the row adds U(k,:)".  The closure is a
    // set, so the visiting order does not change it: a stack (DFS)
    // reaches the same columns as the former min-heap in increasing k,
    // without the O(log) heap operations, and the sort below fixes the
    // stored order.
    IndexVector<char> mark(n, 0);
    IndexVector<Index> stack;
    IndexVector<Index> row;
    // declared 2x2 pairs: partner[k] = k + 1, partner[k + 1] = k
    IndexVector<Index> partner;
    if (!block_starts.empty()) {
      partner.assign(n, -1);
      for (const Index k : block_starts) {
        partner[k] = k + 1;
        partner[k + 1] = k;
      }
    }
    s.l_ptr.assign(n + 1, 0);
    s.u_ptr.assign(n + 1, 0);
    s.l_col.clear();
    s.u_col.clear();
    for (Index i = 0; i < n; ++i) {
      row.clear();
      stack.clear();
      const auto add = [&](Index j)
      {
        if (mark[j] == 0) {
          mark[j] = 1;
          row.push_back(j);
          if (j < i) {
            stack.push_back(j);
          }
        }
      };
      // a pair (k, k+1) before row i enters it whole: a block pivot
      // eliminates both columns together (and scatters both U rows)
      const auto visit = [&](Index j)
      {
        add(j);
        if (!partner.empty() && j < i) {
          if (const Index pj = partner[j]; pj >= 0 && pj < i) {
            add(pj);
          }
        }
      };
      for (Index q = s.a_ptr[i]; q < s.a_ptr[i + 1]; ++q) {
        visit(s.a_col[q]);
      }
      while (!stack.empty()) {
        const Index k = stack.back();
        stack.pop_back();
        for (Index q = s.u_ptr[k]; q < s.u_ptr[k + 1]; ++q) {
          visit(s.u_col[q]);
        }
      }
      std::ranges::sort(row);
      bool has_diag = false;
      Index l_cnt = 0;
      Index u_cnt = 0;
      for (const Index j : row) {
        mark[j] = 0;
        if (j < i) {
          ++l_cnt;
        } else if (j > i) {
          ++u_cnt;
        } else {
          has_diag = true;
        }
      }
      if (!has_diag) {
        index = i;
        return Status::singular;  // structurally zero pivot
      }
      // checked before the row is stored: the fill offsets stay Index
      if (l_cnt > fill_limit - s.l_ptr[i] || u_cnt > fill_limit - s.u_ptr[i]) {
        index = i;
        return Status::out_of_memory;  // fill beyond the Index offsets
      }
      for (const Index j : row) {
        if (j < i) {
          s.l_col.push_back(j);
        } else if (j > i) {
          s.u_col.push_back(j);
        }
      }
      s.l_ptr[i + 1] = s.l_ptr[i] + l_cnt;
      s.u_ptr[i + 1] = s.u_ptr[i] + u_cnt;
    }
    // l_col / u_col grew by push_back: drop the growth slack, so the
    // shared symbolic holds (and symbolic_bytes reports) the fill only
    s.l_col.shrink_to_fit();
    s.u_col.shrink_to_fit();
    return Status::ok;
  } catch (const std::bad_alloc&) {
    return Status::out_of_memory;
  } catch (...) {
    return Status::failed;
  }
}

const Symbolic::Ops* builtin_ops() noexcept
{
  return &k_builtin_ops;
}
}  // namespace detail

// --------------------------------------------------------------------
// registry: the builtin and Eigen tables, the plugins probed once
// --------------------------------------------------------------------
namespace
{

/// Every backend, in enum (= registry slot) order.
constexpr std::array k_backends {
    Backend::builtin,
    Backend::klu,
    Backend::eigen,
    Backend::superlu,
};

/// The registry slot of `b`; nullopt for a value outside the enum (a
/// cast from an untrusted integer), which every caller reports as
/// `unavailable` instead of indexing past the tables.
[[nodiscard]] constexpr std::optional<std::size_t> slot(Backend b) noexcept
{
  const std::size_t i = std::to_underlying(b);
  if (i >= k_backends.size() || k_backends[i] != b) {
    return std::nullopt;
  }
  return i;
}

struct Registry
{
  struct Entry
  {
    const Symbolic::Ops* ops {nullptr};
    BackendInfo info {};
  };
  std::array<Entry, k_backends.size()> entries {};
  std::vector<BackendInfo> info {};  ///< `available_backends()`

  /// The entry of `b`, nullptr outside the enum.
  [[nodiscard]] const Entry* find(Backend b) const noexcept
  {
    const auto i = slot(b);
    return i ? &entries[*i] : nullptr;
  }
  /// The entry of an enumerator (build time only).
  [[nodiscard]] Entry& at(Backend b)
  {
    const auto i = slot(b);
    if (!i) {
      throw std::out_of_range("sparse LU: backend outside the enum");
    }
    return entries.at(*i);
  }
};

}  // namespace

namespace detail
{

std::filesystem::path exe_dir(const std::filesystem::path& self)
{
  if (self.empty()) {
    return platform::executable_path().parent_path();
  }
  // read_symlink returns the whole target (the old fixed readlink buffer
  // truncated a long path silently)
  std::error_code ec;
  const auto target = std::filesystem::read_symlink(self, ec);
  if (ec || target.empty()) {
    return {};
  }
  return target.parent_path();
}

std::vector<std::filesystem::path> plugin_search_dirs()
{
  const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
  const auto exe = detail::exe_dir();
  if (sealed::active()) {
    // The install's plugin directory only; files verified at load.
    const auto& trusted = sealed::running_trusted_files();
    return sealed::plugin_search_dirs(
        env != nullptr ? env : "", exe, trusted ? &*trusted : nullptr);
  }
  // Closed by default (closed_runtime.hpp), like the LP solver plugins.
  return closed_plugin_search_dirs(exe);
}

}  // namespace detail

namespace
{

std::string_view license_of(Backend b)
{
  switch (b) {
    case Backend::builtin:
      return "AGPL-3.0-or-later (gtopt)";
    case Backend::klu:
      return "LGPL-2.1-or-later (SuiteSparse KLU/AMD/COLAMD/BTF)";
    case Backend::eigen:
      return "MPL-2.0 (Eigen)";
    case Backend::superlu:
      return "BSD-3-Clause (SuperLU)";
  }
  return "";
}

}  // namespace

namespace
{

/// The sparse LU plugin kind (plugin_loader.hpp): a versioned table
/// `gtopt_sparse_lu_backend_v1()`; messages as before the shared loader.
struct SparseLuPluginKind
{
  static constexpr std::string_view label = "sparse LU plugin";
  static constexpr std::string_view prefix = "libgtopt_sparse_lu_";
  using Entry = PluginEntry;
  static constexpr const char* entry_symbol = k_plugin_entry;

  [[nodiscard]] static bool accepts(const Symbolic::Ops& ops) noexcept
  {
    return ops.abi == k_backend_abi;
  }

  [[nodiscard]] static std::string refusal_message(
      PluginLoadStage stage,
      const std::filesystem::path& path,
      std::string_view detail)
  {
    switch (stage) {
      case PluginLoadStage::insecure_location:
        return std::format(
            "{} {}: {}", path.string(), k_plugin_refused_marker, detail);
      case PluginLoadStage::open:
        return std::format(
            "{}: {}",
            path.string(),
            detail.empty() ? std::string_view {"dlopen"} : detail);
      case PluginLoadStage::missing_symbol:
        return std::format("{}: no {}", path.string(), detail);
      case PluginLoadStage::abi_mismatch:
        return std::format("{}: ABI mismatch", path.string());
      default:
        return std::format("{}: {}", path.string(), detail);
    }
  }
};

using SparseLuLoader = PluginLoader<SparseLuPluginKind>;

}  // namespace

std::string plugin_preload_refusal(const std::filesystem::path& path)
{
  if (const auto why = insecure_plugin_location(path); !why.empty()) {
    return SparseLuPluginKind::refusal_message(
        PluginLoadStage::insecure_location, path, why);
  }
  const auto id = plugin_load::check_build_id(path, plugin_check_policy());
  if (id.decision.verdict == IntegrityVerdict::refuse) {
    return id.decision.message;
  }
  plugin_load::log_warning(id.decision);
  return {};
}

namespace
{

// Plugin handles are NEVER dlclose()d, accepted or refused, as in
// SolverRegistry (source/solver_registry.cpp): Symbolic / Numeric
// objects held by other statics may still call a plugin's free_*
// during static destruction, and some libraries a plugin pulls in
// (UCX libucm hooks mmap / munmap) crash once their .so is unmapped.
// A handle is opened at most once per backend and search directory at
// the first registry use; the OS reclaims it at exit.

/// Pre-load checks, open, build tag, entry point and table ABI
/// (plugin_loader.hpp), then the backend id of the table.
[[nodiscard]] std::expected<const Symbolic::Ops*, std::string> load_plugin(
    const std::filesystem::path& path, Backend b)
{
  auto ops = SparseLuLoader::load(path, plugin_check_policy());
  if (!ops) {
    return std::unexpected(std::move(ops.error().message));
  }
  if ((*ops)->backend != b) {
    return std::unexpected(SparseLuPluginKind::refusal_message(
        PluginLoadStage::abi_mismatch, path, {}));
  }
  return *ops;
}

/// Find, open and check the plugin of `b` along the search path.
void probe_plugin(Registry& r, Backend b)
{
  auto& slot_entry = r.at(b);
  auto& info = slot_entry.info;
  const auto file = std::format(
      "libgtopt_sparse_lu_{}{}", backend_name(b), platform::plugin_suffix);
  for (const auto& dir : detail::plugin_search_dirs()) {
    std::error_code ec;
    const auto path = std::filesystem::weakly_canonical(dir / file, ec);
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      continue;
    }
    const auto ops = load_plugin(path, b);
    if (!ops) {
      info.note = ops.error();
      continue;
    }
    slot_entry.ops = *ops;
    info.available = true;
    info.version = (*ops)->version != nullptr ? (*ops)->version() : "";
    info.location = path.string();
    info.note.clear();
    return;
  }
  if (info.note.empty()) {
    // the external backends are opt-in at configure time: say how
    info.note = std::format(
        "{} not found (plugin search path); not built? reconfigure with "
        "-DGTOPT_SPARSE_LU_{}=ON",
        file,
        b == Backend::klu ? "KLU" : "SUPERLU");
  }
}

Registry build_registry()
{
  Registry r;
  for (const auto b : k_backends) {
    r.at(b).info = BackendInfo {
        .backend = b,
        .license = std::string(license_of(b)),
    };
  }
  auto& builtin = r.at(Backend::builtin);
  builtin.ops = detail::builtin_ops();
  builtin.info.available = true;
  builtin.info.version = "gtopt";
  builtin.info.location = "compiled in";
  auto& eigen = r.at(Backend::eigen);
  if (const auto* e = detail::eigen_ops(); e != nullptr) {
    eigen.ops = e;
    eigen.info.available = true;
    eigen.info.version = detail::eigen_version();
    eigen.info.location = "compiled in";
  } else {
    eigen.info.note =
        "built without Eigen; reconfigure with -DGTOPT_SPARSE_LU_EIGEN=ON";
  }
  probe_plugin(r, Backend::klu);
  probe_plugin(r, Backend::superlu);
  for (const auto& e : r.entries) {
    r.info.push_back(e.info);
  }
  return r;
}

const Registry& registry()
{
  // a function-local static: initialised once, thread-safe (C++11
  // magic statics), read-only afterwards
  static const Registry r = build_registry();
  return r;
}

/// `index` is the raw ABI value (an original column, -1 = none): its
/// one conversion to the typed `Error::col`.
Error make_error(Backend b, Status s, Index index, std::string_view what)
{
  const auto col = MaybeIdx<LuColTag>::from_raw(index);
  return Error {
      .status = s,
      .col = col,
      .message = std::format(
          "sparse LU ({}): {}{}",
          backend_name(b),
          what,
          col ? std::format(" at column {}", col.value_of()) : std::string {}),
  };
}

std::string_view status_text(Status s)
{
  switch (s) {
    case Status::ok:
      return "ok";
    case Status::singular:
      return "singular matrix";
    case Status::tiny_pivot:
      return "pivot below the tolerance or non-finite";
    case Status::growth:
      return "element growth above the limit (re-pivot or dense LU)";
    case Status::invalid:
      return "invalid input";
    case Status::unavailable:
      return "backend unavailable";
    case Status::out_of_memory:
      return "out of memory";
    case Status::failed:
      return "library error";
  }
  return "?";
}

/// Why `opts` is unusable, or empty.
std::string invalid_options(const Options& opts)
{
  if (!std::isfinite(opts.pivot_tolerance) || opts.pivot_tolerance < 0.0) {
    return std::format("pivot_tolerance must be finite and >= 0 (got {})",
                       opts.pivot_tolerance);
  }
  if (!std::isfinite(opts.growth_limit)
      || (opts.growth_limit != 0.0 && opts.growth_limit < 1.0))
  {
    return std::format(
        "growth_limit must be 0 (off) or a finite value >= 1 (got {})",
        opts.growth_limit);
  }
  if (opts.refine_max_iter < 0) {
    return std::format("refine_max_iter must be >= 0 (got {})",
                       opts.refine_max_iter);
  }
  if (!std::isfinite(opts.refine_tol) || opts.refine_tol < 0.0) {
    return std::format("refine_tol must be finite and >= 0 (got {})",
                       opts.refine_tol);
  }
  if (opts.pivot_perturbation) {
    if (opts.refine_max_iter < 1 && !opts.caller_refines) {
      return "pivot_perturbation needs refinement: refine_max_iter >= 1, "
             "or caller_refines when the caller corrects the solves itself "
             "(FGMRES); the perturbed factors alone solve A + E, not A";
    }
    if (opts.pivot_mode != PivotMode::relative) {
      return "pivot_perturbation needs pivot_mode relative (the perturbation "
             "is sqrt(eps) times the row scale of the relative test)";
    }
    if (opts.perturbation_limit < 1) {
      return std::format(
          "perturbation_limit must be >= 1 with pivot_perturbation (got {})",
          opts.perturbation_limit);
    }
    if (!(opts.pivot_tolerance < k_sqrt_eps)) {
      return std::format(
          "pivot_perturbation needs pivot_tolerance < sqrt(eps) = {} (got "
          "{}): the perturbed pivot must pass the test",
          k_sqrt_eps,
          opts.pivot_tolerance);
    }
  }
  return {};
}

/// Why `opts.block_pivot_starts` is unusable for an n x n pattern, or
/// empty: k in [0, n − 2], strictly increasing by >= 2 (disjoint pairs),
/// relative pivot mode.
std::string block_pivot_defect(const Options& opts, Index n)
{
  const auto& starts = opts.block_pivot_starts;
  if (starts.empty()) {
    return {};
  }
  if (opts.pivot_mode != PivotMode::relative) {
    return "block_pivot_starts needs pivot_mode relative (the 2x2 test "
           "uses the row scales of the relative test)";
  }
  Index prev = -2;
  for (std::size_t j = 0; j < starts.size(); ++j) {
    const Index k = starts[j];
    if (k < 0 || k > n - 2) {
      return std::format(
          "block_pivot_starts[{}] = {} is outside [0, n - 2 = {}]",
          j,
          k,
          n - 2);
    }
    if (k < prev + 2) {
      return std::format(
          "block_pivot_starts[{}] = {}: pairs must be increasing and "
          "disjoint (after {})",
          j,
          k,
          prev);
    }
    prev = k;
  }
  return {};
}

/// O(n + nnz) structural check of a raw CSC pattern, run before any
/// backend indexes it: n in [0, INT32_MAX) (so n + 1, the col_ptr size,
/// is an Index), col_ptr of size n + 1 from 0 to nnz and non-decreasing
/// (checked over the whole array before a single row index is read, so
/// every col_ptr value is a valid bound of row_idx), rows in [0, n) and
/// strictly increasing in each column (sorted, no duplicates).
/// nnz <= INT32_MAX follows from col_ptr.back() == nnz.  Returns what is
/// wrong, naming the first bad column / CSC slot, or "" when well formed.
[[nodiscard]] std::string pattern_defect(const Pattern& p)
{
  if (p.n < 0 || p.n == std::numeric_limits<Index>::max()) {
    return std::format("n = {} is outside [0, INT32_MAX)", p.n);
  }
  if (p.col_ptr.size() != p.n + 1) {
    return std::format("col_ptr has {} entries, expected n + 1 = {}",
                       p.col_ptr.size(),
                       p.n + 1);
  }
  if (p.col_ptr.front() != 0) {
    return std::format("col_ptr[0] = {}, expected 0", p.col_ptr.front());
  }
  if (p.col_ptr.back() != p.row_idx.size()) {
    return std::format("col_ptr[n] = {} but row_idx has {} entries",
                       p.col_ptr.back(),
                       p.row_idx.size());
  }
  // col_ptr[j] is the first CSC slot of LU column j
  if (const auto it = std::ranges::is_sorted_until(p.col_ptr);
      it != p.col_ptr.end())
  {
    const auto at = it - p.col_ptr.begin();  // col_ptr[at - 1] > col_ptr[at]
    return std::format("col_ptr decreases at column {} ({} > {})",
                       at - 1,
                       *std::prev(it),
                       *it);
  }
  for (Index j = 0; j < p.n; ++j) {
    const auto first = p.row_idx.begin() + p.col_ptr[j];
    const auto rows =
        std::ranges::subrange(first, p.row_idx.begin() + p.col_ptr[j + 1]);
    // row_idx[q] is the LU row of CSC slot q
    if (const auto bad = std::ranges::find_if(
            rows, [&](Index r) { return r < 0 || r >= p.n; });
        bad != rows.end())
    {
      return std::format("column {}: row {} at CSC slot {} is outside [0, {})",
                         j,
                         *bad,
                         bad - p.row_idx.begin(),
                         p.n);
    }
    if (const auto dup =
            std::ranges::adjacent_find(rows, std::greater_equal {});
        dup != rows.end())
    {
      return std::format(
          "column {}: rows not strictly increasing at CSC slot {} ({} then {})",
          j,
          (dup - p.row_idx.begin()) + 1,
          *dup,
          *std::next(dup));
    }
  }
  return {};
}

}  // namespace

const std::vector<BackendInfo>& available_backends()
{
  return registry().info;
}

bool is_available(Backend b)
{
  const auto* e = registry().find(b);
  return e != nullptr && e->ops != nullptr;
}

BackendInfo backend_info(Backend b)
{
  if (const auto* e = registry().find(b); e != nullptr) {
    return e->info;
  }
  return BackendInfo {
      .backend = b,
      .note = "unknown backend",
  };
}

Backend choose_auto(Index /*n*/, int /*threads*/)
{
  // The bake-off rule (docs/planning-options.md): the builtin LU at every
  // size and thread count.  Through the Newton loop it matched or beat
  // KLU on IEEE 118 and ACTIVSg2000 at 1-16 threads with less memory per
  // thread and no allocation after the first factor; SuperLU and Eigen
  // were 2-4x slower.  There is no automatic fallback to another backend:
  // a builtin failure (singular / tiny_pivot / growth) is returned to the
  // caller, and a pivoting backend runs only when it is named.
  return Backend::builtin;
}

Symbolic::Symbolic(Backend backend,
                   Pattern pattern,
                   const Ops* ops,
                   void* handle,
                   Options opts) noexcept
    : m_backend_(backend)
    , m_pattern_(std::move(pattern))
    , m_ops_(ops)
    , m_handle_(handle, SymbolicDeleter {.ops = ops})
    , m_opts_(std::move(opts))
{
}

void Symbolic::SymbolicDeleter::operator()(void* handle) const noexcept
{
  ops->free_symbolic(handle);
}

void Symbolic::NumericDeleter::operator()(void* handle) const noexcept
{
  ops->free_numeric(handle);
}

std::size_t Symbolic::memory_bytes() const noexcept
{
  return sizeof(*this)
      + (sizeof(Index)
         * (m_pattern_.col_ptr.capacity() + m_pattern_.row_idx.capacity()))
      + (m_handle_ != nullptr ? m_ops_->symbolic_bytes(m_handle_.get()) : 0);
}

Expected<SymbolicPtr> analyze(Backend backend,
                              Pattern pattern,
                              const Options& opts)
{
  const auto* entry = registry().find(backend);
  if (entry == nullptr || entry->ops == nullptr) {
    return std::unexpected(make_error(
        backend, Status::unavailable, -1, backend_info(backend).note));
  }
  const auto* ops = entry->ops;
  if (const auto why = pattern_defect(pattern); !why.empty()) {
    return std::unexpected(make_error(
        backend, Status::invalid, -1, "malformed CSC pattern: " + why));
  }
  if (const auto why = invalid_options(opts); !why.empty()) {
    return std::unexpected(make_error(backend, Status::invalid, -1, why));
  }
  if (const auto why = block_pivot_defect(opts, pattern.n); !why.empty()) {
    return std::unexpected(make_error(backend, Status::invalid, -1, why));
  }
  // written through `void**` by the backend, then owned by Symbolic
  void* handle = nullptr;  // NOLINT(misc-const-correctness)
  Index index = -1;
  const auto st = ops->analyze(pattern, opts, &handle, &index);
  if (st != Status::ok) {
    return std::unexpected(make_error(backend, st, index, status_text(st)));
  }
  return std::make_shared<const Symbolic>(
      backend, std::move(pattern), ops, handle, opts);
}

namespace
{
/// A 64-bit hash of what `SymbolicCache` compares: equal (backend,
/// options, pattern) give equal keys, so a key mismatch skips the
/// O(nnz) comparison.  -0.0 is hashed as +0.0 (they compare equal).
[[nodiscard]] std::uint64_t cache_key(Backend backend,
                                      const Pattern& p,
                                      const Options& o) noexcept
{
  std::uint64_t h = 0x9E3779B97F4A7C15ULL;
  const auto mix = [&h](std::uint64_t v)
  {
    h = (h ^ v) * 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 31U;
  };
  const auto mix_real = [&](double x)
  { mix(std::bit_cast<std::uint64_t>(x + 0.0)); };
  mix(std::to_underlying(backend));
  mix_real(o.pivot_tolerance);
  mix_real(o.pivot_threshold);
  mix(o.profile ? 1U : 0U);
  mix(std::to_underlying(o.pivot_mode));
  mix_real(o.growth_limit);
  mix(std::bit_cast<std::uint32_t>(o.refine_max_iter));
  mix_real(o.refine_tol);
  mix(o.pivot_perturbation ? 1U : 0U);
  mix(std::bit_cast<std::uint32_t>(o.perturbation_limit));
  mix(o.caller_refines ? 1U : 0U);
  mix(o.block_pivot_starts.size());
  for (const Index k : o.block_pivot_starts) {
    mix(std::bit_cast<std::uint32_t>(k));
  }
  mix(std::bit_cast<std::uint32_t>(p.n));
  mix(std::bit_cast<std::uint32_t>(p.col_ptr.size()));
  for (const Index v : p.col_ptr) {
    mix(std::bit_cast<std::uint32_t>(v));
  }
  for (const Index v : p.row_idx) {
    mix(std::bit_cast<std::uint32_t>(v));
  }
  return h;
}
}  // namespace

Expected<SymbolicPtr> SymbolicCache::get(Backend backend,
                                         const Pattern& pattern,
                                         const Options& opts)
{
  // O(nnz) once per lookup; each cached entry then costs a key compare,
  // and the full comparison runs only on a key match
  const auto key = cache_key(backend, pattern, opts);
  const auto match = [&](const Item& item)
  {
    const auto& s = *item.symbolic;
    return item.key == key && s.backend() == backend && s.options() == opts
        && s.pattern() == pattern;
  };
  {
    const std::scoped_lock lock(m_mutex_);
    if (const auto it = std::ranges::find_if(m_items_, match);
        it != m_items_.end())
    {
      ++m_hits_;
      return it->symbolic;
    }
  }
  // analyse outside the lock; keep the first entry stored
  auto sym = analyze(backend, pattern, opts);
  if (!sym) {
    return sym;
  }
  const std::scoped_lock lock(m_mutex_);
  if (const auto it = std::ranges::find_if(m_items_, match);
      it != m_items_.end())
  {
    ++m_hits_;
    return it->symbolic;
  }
  if (m_items_.size() < m_capacity_) {
    m_items_.push_back(Item {.key = key, .symbolic = *sym});
  }
  return sym;
}

std::size_t SymbolicCache::size() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_items_.size();
}

std::int32_t SymbolicCache::hits() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_hits_;
}

Numeric::Numeric(SymbolicPtr symbolic) noexcept
    : m_symbolic_(std::move(symbolic))
    , m_handle_(nullptr,
                Symbolic::NumericDeleter {
                    .ops = m_symbolic_ ? m_symbolic_->ops() : nullptr,
                })
{
}

namespace
{
/// The builtin numeric object behind `handle` when `sym` is the builtin
/// backend (same TU: its per-factor counters reach `NumericStats`
/// without a backend-table entry), else nullptr.
[[nodiscard]] const BuiltinNumeric* builtin_numeric(const Symbolic& sym,
                                                    const void* handle) noexcept
{
  return sym.ops() == &k_builtin_ops && handle != nullptr
      ? static_cast<const BuiltinNumeric*>(handle)
      : nullptr;
}

using Clock = std::chrono::steady_clock;
double since(Clock::time_point t0)
{
  return std::chrono::duration<double>(Clock::now() - t0).count();
}
}  // namespace

Expected<> Numeric::factor(std::span<const double> values)
{
  if (!m_symbolic_
      || std::cmp_not_equal(values.size(), m_symbolic_->pattern().nnz()))
  {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: factor without a symbolic / wrong value count",
    });
  }
  const auto& sym = *m_symbolic_;
  const auto* ops = sym.ops();
  if (m_handle_ == nullptr) {
    // written through `void**` by the backend, then owned by m_handle_
    void* handle = nullptr;  // NOLINT(misc-const-correctness)
    const auto st =
        ops->create(sym.pattern(), sym.options(), sym.handle(), &handle);
    m_handle_.reset(handle);
    if (st != Status::ok) {
      return std::unexpected(
          make_error(sym.backend(), st, -1, status_text(st)));
    }
  }
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  Index index = -1;
  const auto st =
      ops->factor(sym.handle(), m_handle_.get(), values.data(), &index);
  ++m_stats_.factors;
  if (prof) {
    m_stats_.factor_seconds += since(t0);
  }
  m_factored_ = st == Status::ok;
  note_builtin_factor();
  if (st != Status::ok) {
    return std::unexpected(
        make_error(sym.backend(), st, index, status_text(st)));
  }
  return {};
}

Expected<> Numeric::refactor(std::span<const double> values)
{
  if (!factored()) {
    return factor(values);
  }
  const auto& sym = *m_symbolic_;
  if (std::cmp_not_equal(values.size(), sym.pattern().nnz())) {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: refactor with a wrong value count",
    });
  }
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  Index index = -1;
  const auto st =
      sym.ops()->refactor(sym.handle(), m_handle_.get(), values.data(), &index);
  ++m_stats_.refactors;
  if (prof) {
    m_stats_.factor_seconds += since(t0);
  }
  m_factored_ = st == Status::ok;
  note_builtin_factor();
  if (st != Status::ok) {
    return std::unexpected(
        make_error(sym.backend(), st, index, status_text(st)));
  }
  return {};
}

void Numeric::note_builtin_factor() noexcept
{
  const auto* f = builtin_numeric(*m_symbolic_, m_handle_.get());
  if (f == nullptr) {
    return;
  }
  m_stats_.last_perturbations = f->perturbations;
  m_stats_.perturbations += f->perturbations;
  m_stats_.last_block_pivots = f->nblocks;
  m_stats_.block_pivots += f->nblocks;
  m_stats_.last_growth = f->growth;
  m_stats_.last_row_growth = f->row_growth;
  m_stats_.last_row_growth_row = f->row_growth_row;
  m_stats_.max_growth = std::max(m_stats_.max_growth, f->growth);
}

Status Numeric::raw_solve(std::span<double> rhs, bool transpose)
{
  const auto& sym = *m_symbolic_;
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  const auto* ops = sym.ops();
  const auto st = transpose
      ? ops->solve_transpose(sym.handle(), m_handle_.get(), rhs.data())
      : ops->solve(sym.handle(), m_handle_.get(), rhs.data());
  ++m_stats_.solves;
  if (prof) {
    m_stats_.solve_seconds += since(t0);
  }
  return st;
}

Expected<> Numeric::solve(std::span<double> rhs)
{
  // never reaches ops->solve unfactored: KLU / SuperLU dereference their
  // factors there, which are null before a factor or after a failed one
  if (!factored() || std::cmp_not_equal(rhs.size(), m_symbolic_->pattern().n)) {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: solve before a factor / wrong rhs size",
    });
  }
  const auto st = raw_solve(rhs, /*transpose=*/false);
  if (st != Status::ok) {
    return std::unexpected(
        make_error(m_symbolic_->backend(), st, -1, status_text(st)));
  }
  return {};
}

Expected<> Numeric::solve_transpose(std::span<double> rhs)
{
  if (!factored() || std::cmp_not_equal(rhs.size(), m_symbolic_->pattern().n)) {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message =
            "sparse LU: transpose solve before a factor / wrong rhs size",
    });
  }
  const auto& sym = *m_symbolic_;
  if (sym.ops()->solve_transpose == nullptr) {
    return std::unexpected(Error {
        .status = Status::unavailable,
        .message = std::format("sparse LU {}: no transpose solve",
                               backend_name(sym.backend())),
    });
  }
  const auto st = raw_solve(rhs, /*transpose=*/true);
  if (st != Status::ok) {
    return std::unexpected(make_error(sym.backend(), st, -1, status_text(st)));
  }
  return {};
}

Expected<> Numeric::solve(std::span<const double> values, std::span<double> rhs)
{
  return refined_solve(values, rhs, /*transpose=*/false);
}

Expected<> Numeric::solve_transpose(std::span<const double> values,
                                    std::span<double> rhs)
{
  return refined_solve(values, rhs, /*transpose=*/true);
}

namespace
{
/// r = b − op(A) x and den = |op(A)||x| + |b| (op(A) = A or A^T, A in
/// the CSC order of `p`); returns berr = max_i |r_i| / den_i, 0/0 read
/// as 0, anything else non-finite as +Inf.  No allocation.
double residual_berr(const Pattern& p,
                     const double* v,
                     const double* x,
                     const double* b,
                     double* r,
                     double* den,
                     bool transpose) noexcept
{
  const Index n = p.n;
  const Index* col_ptr = p.col_ptr.data();
  const Index* row_idx = p.row_idx.data();
  if (transpose) {
    // (A^T x)_j = column j of A dotted with x
    for (Index j = 0; j < n; ++j) {
      double acc = b[j];
      double mag = std::abs(b[j]);
      for (Index q = col_ptr[j]; q < col_ptr[j + 1]; ++q) {
        const double xi = x[row_idx[q]];
        acc -= v[q] * xi;
        mag += std::abs(v[q]) * std::abs(xi);
      }
      r[j] = acc;
      den[j] = mag;
    }
  } else {
    for (Index i = 0; i < n; ++i) {
      r[i] = b[i];
      den[i] = std::abs(b[i]);
    }
    for (Index j = 0; j < n; ++j) {
      const double xj = x[j];
      const double axj = std::abs(xj);
      for (Index q = col_ptr[j]; q < col_ptr[j + 1]; ++q) {
        r[row_idx[q]] -= v[q] * xj;
        den[row_idx[q]] += std::abs(v[q]) * axj;
      }
    }
  }
  constexpr double inf = std::numeric_limits<double>::infinity();
  double berr = 0.0;
  for (Index i = 0; i < n; ++i) {
    const double ri = std::abs(r[i]);
    if (ri == 0.0 && den[i] == 0.0) {
      continue;  // 0 / 0: an empty row solved exactly
    }
    const double q = ri / den[i];
    if (!std::isfinite(q)) {
      return inf;  // NaN / Inf, or a residual over a zero denominator
    }
    berr = std::max(berr, q);
  }
  return berr;
}
}  // namespace

Expected<> Numeric::refined_solve(std::span<const double> values,
                                  std::span<double> rhs,
                                  bool transpose)
{
  if (!m_symbolic_
      || std::cmp_not_equal(values.size(), m_symbolic_->pattern().nnz()))
  {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: refined solve with a wrong value count",
    });
  }
  const auto& sym = *m_symbolic_;
  const auto max_iter = sym.options().refine_max_iter;
  if (max_iter <= 0) {
    return transpose ? solve_transpose(rhs) : solve(rhs);  // off: plain
  }
  const auto n = static_cast<std::size_t>(sym.pattern().n);
  if (!factored() || rhs.size() != n) {
    return transpose ? solve_transpose(rhs) : solve(rhs);  // their error
  }
  if (m_ref_b_.size() != n) {
    m_ref_b_.assign(n, 0.0);
    m_ref_r_.assign(n, 0.0);
    m_ref_den_.assign(n, 0.0);
    m_ref_x_.assign(n, 0.0);
  }
  std::ranges::copy(rhs, m_ref_b_.begin());
  if (auto r = transpose ? solve_transpose(rhs) : solve(rhs); !r) {
    return r;
  }
  const auto& p = sym.pattern();
  const double* v = values.data();
  const double* x = rhs.data();
  const auto berr_of = [&]
  {
    return residual_berr(p,
                         v,
                         x,
                         m_ref_b_.data(),
                         m_ref_r_.data(),
                         m_ref_den_.data(),
                         transpose);
  };
  double best = berr_of();
  ++m_stats_.refined_solves;
  m_stats_.last_berr_initial = best;
  std::int32_t steps = 0;
  const double tol = sym.options().refine_tol;
  while (steps < max_iter && best > tol) {
    std::ranges::copy(rhs, m_ref_x_.begin());
    // the correction d = op(A)^-1 r, in place in r
    if (const auto st = raw_solve(m_ref_r_, transpose); st != Status::ok) {
      std::ranges::copy(m_ref_x_, rhs.begin());
      break;  // keep the best x; the solve itself worked once
    }
    for (std::size_t i = 0; i < n; ++i) {
      rhs[i] += m_ref_r_[i];
    }
    ++steps;
    const double berr = berr_of();
    if (!(berr < best)) {
      // no progress: undo, so berr never grows (Arioli–Demmel–Duff)
      std::ranges::copy(m_ref_x_, rhs.begin());
      break;
    }
    const bool stagnating = berr > 0.5 * best;
    best = berr;
    if (stagnating) {
      break;  // not halved: further steps would not pay
    }
  }
  m_stats_.refine_steps += steps;
  m_stats_.last_refine_steps = steps;
  m_stats_.last_berr = best;
  return {};
}

std::size_t Numeric::memory_bytes() const noexcept
{
  return sizeof(*this)
      + (sizeof(double)
         * (m_ref_b_.capacity() + m_ref_r_.capacity() + m_ref_den_.capacity()
            + m_ref_x_.capacity()))
      + (m_handle_ != nullptr
             ? m_symbolic_->ops()->numeric_bytes(m_handle_.get())
             : 0);
}

void multiply(const Pattern& p,
              std::span<const double> values,
              std::span<const double> x,
              std::span<double> y,
              bool transpose) noexcept
{
  const Index n = p.n;
  const Index* col_ptr = p.col_ptr.data();
  const Index* row_idx = p.row_idx.data();
  const double* v = values.data();
  const double* xp = x.data();
  double* yp = y.data();
  if (transpose) {
    for (Index j = 0; j < n; ++j) {
      double acc = 0.0;
      for (Index q = col_ptr[j]; q < col_ptr[j + 1]; ++q) {
        acc += v[q] * xp[row_idx[q]];
      }
      yp[j] = acc;
    }
    return;
  }
  std::fill_n(yp, n, 0.0);
  for (Index j = 0; j < n; ++j) {
    const double xj = xp[j];
    for (Index q = col_ptr[j]; q < col_ptr[j + 1]; ++q) {
      yp[row_idx[q]] += v[q] * xj;
    }
  }
}

std::optional<double> backward_error(const Pattern& p,
                                     std::span<const double> values,
                                     std::span<const double> x,
                                     std::span<const double> b,
                                     bool transpose)
{
  const auto n = static_cast<std::size_t>(std::max<Index>(p.n, 0));
  if (p.col_ptr.size() != p.n + 1 || std::cmp_not_equal(values.size(), p.nnz())
      || x.size() != n || b.size() != n)
  {
    return std::nullopt;
  }
  std::vector<double> r(n, 0.0);
  std::vector<double> den(n, 0.0);
  return residual_berr(
      p, values.data(), x.data(), b.data(), r.data(), den.data(), transpose);
}

std::size_t Numeric::fill_nnz() const noexcept
{
  return factored() ? m_symbolic_->ops()->fill_nnz(m_handle_.get()) : 0;
}

}  // namespace gtopt::sparse_lu
