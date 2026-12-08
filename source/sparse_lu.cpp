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

#include <gtopt/as_label.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/sparse_lu_backend.hpp>
#include <spdlog/spdlog.h>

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
};

struct BuiltinNumeric
{
  IndexVector<double> l, u, d, w;
  double tol {1e-12};
  PivotMode mode {PivotMode::relative};
  double growth_limit {0.0};  ///< 0 = off
};

Status builtin_analyze(const Pattern& p,
                       // the static pivot order needs no option at
                       // analyze; the pivot options act at factor time
                       const Options& /*opts*/,
                       void** out,
                       Index* index) noexcept
{
  try {
    auto s = std::make_unique<BuiltinSymbolic>();
    s->n = p.n;
    const auto st =
        detail::builtin_rows(p, std::numeric_limits<Index>::max(), *s, *index);
    if (st != Status::ok) {
      return st;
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
            + s.u_col.capacity()));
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
  double a_max = 0.0;  // max |A| (growth)
  double u_max = 0.0;  // max |U|, diagonal included (growth)
  Index u_arg = 0;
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
    const double di = w[i];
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
      *index = i;
      return di == 0.0 ? Status::singular : Status::tiny_pivot;
    }
    if (growth) {
      a_max = std::max(a_max, a_row);
      if (const double r = std::max(std::abs(di), u_row); r > u_max) {
        u_max = r;
        u_arg = i;
      }
    }
  }
  if (growth && u_max > f.growth_limit * a_max) {
    *index = u_arg;
    return Status::growth;
  }
  return Status::ok;
}

Status builtin_solve(const void* sp, void* np, double* b) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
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

void builtin_free_numeric(void* np) noexcept
{
  const std::unique_ptr<BuiltinNumeric> own {static_cast<BuiltinNumeric*>(np)};
}

std::size_t builtin_numeric_bytes(const void* np) noexcept
{
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
  return sizeof(BuiltinNumeric)
      + (sizeof(double)
         * (f.l.capacity() + f.u.capacity() + f.d.capacity() + f.w.capacity()));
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
};

}  // namespace

namespace detail
{

Status builtin_rows(const Pattern& p,
                    Index fill_limit,
                    BuiltinRows& s,
                    Index& index) noexcept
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
    s.l_ptr.assign(n + 1, 0);
    s.u_ptr.assign(n + 1, 0);
    s.l_col.clear();
    s.u_col.clear();
    for (Index i = 0; i < n; ++i) {
      row.clear();
      stack.clear();
      const auto visit = [&](Index j)
      {
        if (mark[j] == 0) {
          mark[j] = 1;
          row.push_back(j);
          if (j < i) {
            stack.push_back(j);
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

/// The LP solver plugins' search path (see SolverRegistry).
std::vector<std::filesystem::path> plugin_dirs()
{
  const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
  const auto exe = detail::exe_dir();
  if (sealed::active()) {
    // The install's plugin directory only; files verified at load.
    const auto& trusted = sealed::running_trusted_files();
    return sealed::plugin_search_dirs(
        env != nullptr ? env : "", exe, trusted ? &*trusted : nullptr);
  }
  return detail::plugin_dirs(env != nullptr ? env : "", exe);
}

}  // namespace

namespace detail
{

std::filesystem::path exe_dir(const std::filesystem::path& self)
{
  // read_symlink returns the whole target (the old fixed readlink buffer
  // truncated a long path silently)
  std::error_code ec;
  const auto target = std::filesystem::read_symlink(self, ec);
  if (ec || target.empty()) {
    return {};
  }
  return target.parent_path();
}

std::vector<std::filesystem::path> plugin_dirs(std::string_view env,
                                               const std::filesystem::path& exe)
{
  std::vector<std::filesystem::path> dirs;
  if (!env.empty()) {
    dirs.emplace_back(env);
  }
  if (!exe.empty()) {
    dirs.push_back(exe / ".." / "lib" / "gtopt" / "plugins");
    dirs.push_back(exe / "plugins");
    dirs.push_back(exe / ".." / "plugins");
    dirs.push_back(exe);
  }
  dirs.emplace_back("/usr/local/lib/gtopt/plugins");
  return dirs;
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

std::string plugin_preload_refusal(const std::filesystem::path& path)
{
  if (auto why = insecure_plugin_location(path); !why.empty()) {
    return std::format(
        "{} {}: {}", path.string(), k_plugin_refused_marker, why);
  }
  if (const auto elf = read_elf_identity(path)) {
    const auto manifest = read_build_id_manifest(path);
    const auto d = check_plugin_build_id(
        path.string(),
        manifest ? std::optional<std::string_view> {*manifest} : std::nullopt,
        elf->build_id.empty() ? std::nullopt
                              : std::optional<std::string_view> {elf->build_id},
        SolverRegistry::plugin_check_policy());
    if (d.verdict == IntegrityVerdict::refuse) {
      return d.message;
    }
    if (d.verdict == IntegrityVerdict::warn) {
      spdlog::warn("{}", d.message);
    }
  }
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

/// Pre-load integrity checks, then dlopen (sealed: from the verified
/// descriptor).  The handle, or why the file is refused.
[[nodiscard]] std::expected<void*, std::string> open_plugin(
    const std::filesystem::path& path)
{
  // Same integrity checks as the LP / NLP plugins before and after the
  // dlopen (location, build-id manifest, build tag).
  if (auto why = plugin_preload_refusal(path); !why.empty()) {
    return std::unexpected(std::move(why));
  }
  if (sealed::active()) {
    // Verified against the signed install manifest, loaded from the
    // verified descriptor (include/gtopt/sealed_loader.hpp).
    auto verified = sealed::dlopen_running(path, platform::dynlib_now_local);
    if (!verified) {
      return std::unexpected(
          sealed::load_refusal("sparse LU plugin", path, verified.error()));
    }
    return *verified;
  }
  void* h = platform::dynlib_open(path);
  if (h == nullptr) {
    const auto err = platform::dynlib_last_error();
    return std::unexpected(std::format(
        "{}: {}", path.string(), err.empty() ? std::string {"dlopen"} : err));
  }
  return h;
}

/// Post-load checks of an open plugin `h` for backend `b`: the build
/// tag, the entry point and the table's ABI / backend.  The table, or
/// why it is refused (the handle stays open, see above).
[[nodiscard]] std::expected<const Symbolic::Ops*, std::string> check_plugin(
    void* h, const std::filesystem::path& path, Backend b)
{
  using tag_fn = const char* (*)();
  // dlsym returns void*; POSIX guarantees the conversion.
  void* tag_sym = platform::dynlib_symbol(h, "gtopt_plugin_build_tag");
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  auto* tag = reinterpret_cast<tag_fn>(tag_sym);
  const char* t = tag != nullptr ? tag() : nullptr;
  const auto d = check_plugin_build_tag(
      path.string(),
      build_info().build_tag,
      t != nullptr ? std::optional<std::string_view> {t} : std::nullopt,
      SolverRegistry::plugin_check_policy());
  if (d.verdict == IntegrityVerdict::refuse) {
    return std::unexpected(d.message);
  }
  if (d.verdict == IntegrityVerdict::warn) {
    spdlog::warn("{}", d.message);
  }
  auto* sym = platform::dynlib_symbol(h, k_plugin_entry);
  if (sym == nullptr) {
    return std::unexpected(
        std::format("{}: no {}", path.string(), k_plugin_entry));
  }
  // dlsym returns void*; POSIX guarantees the object-to-function
  // pointer conversion, which C++ only spells as reinterpret_cast.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto entry_point = reinterpret_cast<PluginEntry>(sym);
  const auto* ops = entry_point();
  if (ops == nullptr || ops->abi != k_backend_abi || ops->backend != b) {
    return std::unexpected(std::format("{}: ABI mismatch", path.string()));
  }
  return ops;
}

/// Find, open and check the plugin of `b` along the search path.
void probe_plugin(Registry& r, Backend b)
{
  auto& slot_entry = r.at(b);
  auto& info = slot_entry.info;
  const auto file = std::format("libgtopt_sparse_lu_{}{}",
                                backend_name(b),
                                platform::shared_library_suffix);
  for (const auto& dir : plugin_dirs()) {
    std::error_code ec;
    const auto path = std::filesystem::weakly_canonical(dir / file, ec);
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      continue;
    }
    const auto h = open_plugin(path);
    if (!h) {
      info.note = h.error();
      continue;
    }
    const auto ops = check_plugin(*h, path, b);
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
  // were 2-4x slower.  Its tiny-pivot failures fall back to a re-pivot or
  // the dense LU in the caller, so no backend is needed for robustness.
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
    , m_opts_(opts)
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
  if (st != Status::ok) {
    return std::unexpected(
        make_error(sym.backend(), st, index, status_text(st)));
  }
  return {};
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
  const auto& sym = *m_symbolic_;
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  const auto st = sym.ops()->solve(sym.handle(), m_handle_.get(), rhs.data());
  ++m_stats_.solves;
  if (prof) {
    m_stats_.solve_seconds += since(t0);
  }
  if (st != Status::ok) {
    return std::unexpected(make_error(sym.backend(), st, -1, status_text(st)));
  }
  return {};
}

std::size_t Numeric::memory_bytes() const noexcept
{
  return sizeof(*this)
      + (m_handle_ != nullptr
             ? m_symbolic_->ops()->numeric_bytes(m_handle_.get())
             : 0);
}

std::size_t Numeric::fill_nnz() const noexcept
{
  return factored() ? m_symbolic_->ops()->fill_nnz(m_handle_.get()) : 0;
}

}  // namespace gtopt::sparse_lu
