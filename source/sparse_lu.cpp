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
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <dlfcn.h>
#include <gtopt/build_info.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/sparse_lu_backend.hpp>
#include <spdlog/spdlog.h>
#include <unistd.h>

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

bool parse_backend(std::string_view name, Backend& out) noexcept
{
  std::string s(name);
  std::ranges::transform(s,
                         s.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  for (const auto b :
       {Backend::builtin, Backend::klu, Backend::eigen, Backend::superlu})
  {
    if (s == backend_name(b)) {
      out = b;
      return true;
    }
  }
  return false;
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

bool parse_pivot_mode(std::string_view name, PivotMode& out) noexcept
{
  std::string s(name);
  std::ranges::transform(s,
                         s.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  for (const auto m : {PivotMode::relative, PivotMode::absolute}) {
    if (s == pivot_mode_name(m)) {
      out = m;
      return true;
    }
  }
  return false;
}

Pattern PatternBuilder::finish(std::vector<int>& slot) const
{
  Pattern p;
  p.n = m_n_;
  const auto m = m_entries_.size();
  // An entry outside [0, n) x [0, n), a negative n or more entries than
  // an int slot holds: no CSC is built (it would index out of bounds);
  // the empty col_ptr makes `analyze` return `invalid`, every slot is -1.
  const bool in_range =
      m_n_ >= 0
      && m <= static_cast<std::size_t>(std::numeric_limits<int>::max())
      && std::ranges::all_of(
          m_entries_,
          [&](const Entry& e)
          { return e.row >= 0 && e.row < m_n_ && e.col >= 0 && e.col < m_n_; });
  if (!in_range) {
    slot.assign(m, -1);
    return p;
  }
  const auto n = static_cast<std::size_t>(m_n_);
  // sort the entry indices by (col, row), merge duplicates
  std::vector<int> idx(m);
  for (std::size_t k = 0; k < m; ++k) {
    idx[k] = static_cast<int>(k);
  }
  std::ranges::stable_sort(
      idx,
      [&](int a, int b)
      {
        const auto& ea = m_entries_[static_cast<std::size_t>(a)];
        const auto& eb = m_entries_[static_cast<std::size_t>(b)];
        return std::pair {ea.col, ea.row} < std::pair {eb.col, eb.row};
      });
  slot.assign(m, -1);
  p.col_ptr.assign(n + 1, 0);
  p.row_idx.reserve(m);
  int last_row = -1;
  int last_col = -1;
  for (const int k : idx) {
    const auto& e = m_entries_[static_cast<std::size_t>(k)];
    if (e.row != last_row || e.col != last_col) {
      p.row_idx.push_back(e.row);
      ++p.col_ptr[static_cast<std::size_t>(e.col) + 1];
      last_row = e.row;
      last_col = e.col;
    }
    slot[static_cast<std::size_t>(k)] = static_cast<int>(p.row_idx.size()) - 1;
  }
  for (std::size_t j = 0; j < n; ++j) {
    p.col_ptr[j + 1] += p.col_ptr[j];
  }
  return p;
}

// --------------------------------------------------------------------
// builtin backend: static pivot order (the caller's), up-looking LU
// with the row patterns of L and U computed once by `analyze`.
// --------------------------------------------------------------------
namespace
{

struct BuiltinSymbolic
{
  int n {0};
  /// CSR view of A: row i = a_col / a_pos [a_ptr[i], a_ptr[i+1]),
  /// a_pos the CSC slot of the value
  std::vector<int> a_ptr, a_col, a_pos;
  /// row patterns of L (strictly lower) and U (strictly upper), sorted
  std::vector<int> l_ptr, l_col, u_ptr, u_col;
};

struct BuiltinNumeric
{
  std::vector<double> l, u, d, w;
  double tol {1e-12};
  PivotMode mode {PivotMode::relative};
  double growth_limit {0.0};  ///< 0 = off
};

Status builtin_analyze(const Pattern& p,
                       const Options& /*opts*/,
                       void** out,
                       int* index) noexcept
{
  try {
    auto s = std::make_unique<BuiltinSymbolic>();
    const auto n = static_cast<std::size_t>(p.n);
    s->n = p.n;
    // CSR of A
    s->a_ptr.assign(n + 1, 0);
    for (const int r : p.row_idx) {
      ++s->a_ptr[static_cast<std::size_t>(r) + 1];
    }
    for (std::size_t i = 0; i < n; ++i) {
      s->a_ptr[i + 1] += s->a_ptr[i];
    }
    s->a_col.resize(p.nnz());
    s->a_pos.resize(p.nnz());
    {
      auto next = s->a_ptr;
      for (std::size_t j = 0; j < n; ++j) {
        for (int q = p.col_ptr[j]; q < p.col_ptr[j + 1]; ++q) {
          const auto r =
              static_cast<std::size_t>(p.row_idx[static_cast<std::size_t>(q)]);
          const auto at = static_cast<std::size_t>(next[r]++);
          s->a_col[at] = static_cast<int>(j);
          s->a_pos[at] = q;
        }
      }
    }
    // symbolic up-looking factorisation: row i of L∪U = A(i,:) ∪
    // U(k,:) for every k < i reached, in increasing k
    std::vector<char> mark(n, 0);
    std::vector<int> heap;
    std::vector<int> row;
    const auto cmp = std::greater<> {};
    s->l_ptr.assign(n + 1, 0);
    s->u_ptr.assign(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) {
      row.clear();
      heap.clear();
      const auto visit = [&](int j)
      {
        const auto uj = static_cast<std::size_t>(j);
        if (mark[uj] == 0) {
          mark[uj] = 1;
          row.push_back(j);
          if (uj < i) {
            heap.push_back(j);
            std::ranges::push_heap(heap, cmp);
          }
        }
      };
      for (int q = s->a_ptr[i]; q < s->a_ptr[i + 1]; ++q) {
        visit(s->a_col[static_cast<std::size_t>(q)]);
      }
      while (!heap.empty()) {
        std::ranges::pop_heap(heap, cmp);
        const auto k = static_cast<std::size_t>(heap.back());
        heap.pop_back();
        for (int q = s->u_ptr[k]; q < s->u_ptr[k + 1]; ++q) {
          visit(s->u_col[static_cast<std::size_t>(q)]);
        }
      }
      std::ranges::sort(row);
      bool has_diag = false;
      for (const int j : row) {
        const auto uj = static_cast<std::size_t>(j);
        mark[uj] = 0;
        if (uj < i) {
          s->l_col.push_back(j);
        } else if (uj > i) {
          s->u_col.push_back(j);
        } else {
          has_diag = true;
        }
      }
      if (!has_diag) {
        *index = static_cast<int>(i);
        return Status::singular;  // structurally zero pivot
      }
      if (std::max(s->l_col.size(), s->u_col.size())
          > static_cast<std::size_t>(std::numeric_limits<int>::max()))
      {
        return Status::out_of_memory;  // fill beyond int offsets
      }
      s->l_ptr[i + 1] = static_cast<int>(s->l_col.size());
      s->u_ptr[i + 1] = static_cast<int>(s->u_col.size());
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
      + (sizeof(int)
         * (s.a_ptr.capacity() + s.a_col.capacity() + s.a_pos.capacity()
            + s.l_ptr.capacity() + s.l_col.capacity() + s.u_ptr.capacity()
            + s.u_col.capacity()));
}

Status builtin_create(const Pattern& /*p*/,
                      const Options& opts,
                      const void* sp,
                      void** out) noexcept
{
  try {
    const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
    auto num = std::make_unique<BuiltinNumeric>();
    const auto n = static_cast<std::size_t>(s.n);
    num->l.assign(s.l_col.size(), 0.0);
    num->u.assign(s.u_col.size(), 0.0);
    num->d.assign(n, 0.0);
    num->w.assign(n, 0.0);
    num->tol = opts.pivot_tolerance;
    num->mode = opts.pivot_mode;
    num->growth_limit = opts.growth_limit;
    *out = num.release();
    return Status::ok;
  } catch (const std::bad_alloc&) {
    return Status::out_of_memory;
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
                      int* index) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  auto& f = *static_cast<BuiltinNumeric*>(np);
  const auto n = static_cast<std::size_t>(s.n);
  double* w = f.w.data();
  const int* l_col = s.l_col.data();
  const int* u_col = s.u_col.data();
  double* l = f.l.data();
  double* u = f.u.data();
  double* d = f.d.data();
  const bool relative = f.mode == PivotMode::relative;
  const bool growth = f.growth_limit > 0.0;
  const bool scan = relative || growth;
  double a_max = 0.0;  // max |A| (growth)
  double u_max = 0.0;  // max |U|, diagonal included (growth)
  std::size_t u_arg = 0;
  for (std::size_t i = 0; i < n; ++i) {
    double a_row = 0.0;
    double u_row = 0.0;
    double poison = 0.0;  // NaN when the row holds a NaN / Inf
    for (int q = s.a_ptr[i]; q < s.a_ptr[i + 1]; ++q) {
      const double v = values[s.a_pos[static_cast<std::size_t>(q)]];
      w[s.a_col[static_cast<std::size_t>(q)]] = v;
      if (scan) {
        a_row = std::max(a_row, std::abs(v));
        poison += v * 0.0;
      }
    }
    for (int p = s.l_ptr[i]; p < s.l_ptr[i + 1]; ++p) {
      const auto k = static_cast<std::size_t>(l_col[p]);
      const double lik = w[k] / d[k];
      l[p] = lik;
      w[k] = 0.0;
      if (lik != 0.0) {
        for (int q = s.u_ptr[k]; q < s.u_ptr[k + 1]; ++q) {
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
    for (int q = s.u_ptr[i]; q < s.u_ptr[i + 1]; ++q) {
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
      *index = static_cast<int>(i);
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
    *index = static_cast<int>(u_arg);
    return Status::tiny_pivot;
  }
  return Status::ok;
}

Status builtin_solve(const void* sp, void* np, double* b) noexcept
{
  const auto& s = *static_cast<const BuiltinSymbolic*>(sp);
  const auto& f = *static_cast<const BuiltinNumeric*>(np);
  const auto n = static_cast<std::size_t>(s.n);
  for (std::size_t i = 0; i < n; ++i) {
    double acc = b[i];
    for (int p = s.l_ptr[i]; p < s.l_ptr[i + 1]; ++p) {
      acc -= f.l[static_cast<std::size_t>(p)]
          * b[s.l_col[static_cast<std::size_t>(p)]];
    }
    b[i] = acc;
  }
  for (std::size_t i = n; i-- > 0;) {
    double acc = b[i];
    for (int q = s.u_ptr[i]; q < s.u_ptr[i + 1]; ++q) {
      acc -= f.u[static_cast<std::size_t>(q)]
          * b[s.u_col[static_cast<std::size_t>(q)]];
    }
    b[i] = acc / f.d[i];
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
  return f.l.size() + f.u.size() + f.d.size();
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

struct Registry
{
  std::array<const Symbolic::Ops*, 4> ops {};
  std::array<std::shared_ptr<const void>, 4> handles {};
  std::vector<BackendInfo> info {};
};

std::filesystem::path exe_dir()
{
  std::array<char, 4096> buf {};
  const auto len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
  if (len <= 0) {
    return {};
  }
  buf[static_cast<std::size_t>(len)] = '\0';
  return std::filesystem::path(buf.data()).parent_path();
}

/// The LP solver plugins' search path (see SolverRegistry).
std::vector<std::filesystem::path> plugin_dirs()
{
  if (sealed::active()) {
    // The install's plugin directory only; files verified at load.
    const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
    const auto& trusted = sealed::running_trusted_files();
    return sealed::plugin_search_dirs(
        env != nullptr ? env : "", exe_dir(), trusted ? &*trusted : nullptr);
  }
  std::vector<std::filesystem::path> dirs;
  if (const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
      env != nullptr && *env != '\0')
  {
    dirs.emplace_back(env);
  }
  if (const auto e = exe_dir(); !e.empty()) {
    dirs.push_back(e / ".." / "lib" / "gtopt" / "plugins");
    dirs.push_back(e / "plugins");
    dirs.push_back(e / ".." / "plugins");
    dirs.push_back(e);
  }
  dirs.emplace_back("/usr/local/lib/gtopt/plugins");
  return dirs;
}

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

void probe_plugin(Registry& r, Backend b)
{
  const auto i = static_cast<std::size_t>(b);
  auto& info = r.info[i];
  const auto file = std::format("libgtopt_sparse_lu_{}.so", backend_name(b));
  for (const auto& dir : plugin_dirs()) {
    std::error_code ec;
    const auto path = std::filesystem::weakly_canonical(dir / file, ec);
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      continue;
    }
    // Same integrity checks as the LP / NLP plugins before and after the
    // dlopen (location, build-id manifest, build tag).
    if (auto why = plugin_preload_refusal(path); !why.empty()) {
      info.note = std::move(why);
      continue;
    }
    void* h = nullptr;
    if (sealed::active()) {
      // Verified against the signed install manifest, loaded from the
      // verified descriptor (include/gtopt/sealed_loader.hpp).
      auto verified = sealed::dlopen_running(path, RTLD_NOW | RTLD_LOCAL);
      if (!verified) {
        info.note =
            sealed::load_refusal("sparse LU plugin", path, verified.error());
        continue;
      }
      h = *verified;
    } else {
      h = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    if (h == nullptr) {
      const char* err = ::dlerror();
      info.note =
          std::format("{}: {}", path.string(), err != nullptr ? err : "dlopen");
      continue;
    }
    {
      using tag_fn = const char* (*)();
      // dlsym returns void*; POSIX guarantees the conversion.
      void* tag_sym = ::dlsym(h, "gtopt_plugin_build_tag");
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      auto* tag = reinterpret_cast<tag_fn>(tag_sym);
      const char* t = tag != nullptr ? tag() : nullptr;
      const auto d = check_plugin_build_tag(
          path.string(),
          build_info().build_tag,
          t != nullptr ? std::optional<std::string_view> {t} : std::nullopt,
          SolverRegistry::plugin_check_policy());
      if (d.verdict == IntegrityVerdict::refuse) {
        info.note = d.message;
        ::dlclose(h);
        continue;
      }
      if (d.verdict == IntegrityVerdict::warn) {
        spdlog::warn("{}", d.message);
      }
    }
    auto* sym = ::dlsym(h, k_plugin_entry);
    if (sym == nullptr) {
      info.note = std::format("{}: no {}", path.string(), k_plugin_entry);
      ::dlclose(h);
      continue;
    }
    // dlsym returns void*; POSIX guarantees the object-to-function
    // pointer conversion, which C++ only spells as reinterpret_cast.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto entry = reinterpret_cast<PluginEntry>(sym);
    const auto* ops = entry();
    if (ops == nullptr || ops->abi != k_backend_abi || ops->backend != b) {
      info.note = std::format("{}: ABI mismatch", path.string());
      ::dlclose(h);
      continue;
    }
    r.ops[i] = ops;
    r.handles[i] = std::shared_ptr<void>(h, [](void* p) { ::dlclose(p); });
    info.available = true;
    info.version = ops->version != nullptr ? ops->version() : "";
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
  for (const auto b :
       {Backend::builtin, Backend::klu, Backend::eigen, Backend::superlu})
  {
    r.info.push_back(BackendInfo {
        .backend = b,
        .license = std::string(license_of(b)),
    });
  }
  r.ops[0] = detail::builtin_ops();
  r.info[0].available = true;
  r.info[0].version = "gtopt";
  r.info[0].location = "compiled in";
  if (const auto* e = detail::eigen_ops(); e != nullptr) {
    r.ops[2] = e;
    r.info[2].available = true;
    r.info[2].version = detail::eigen_version();
    r.info[2].location = "compiled in";
  } else {
    r.info[2].note =
        "built without Eigen; reconfigure with -DGTOPT_SPARSE_LU_EIGEN=ON";
  }
  probe_plugin(r, Backend::klu);
  probe_plugin(r, Backend::superlu);
  return r;
}

const Registry& registry()
{
  // a function-local static: initialised once, thread-safe (C++11
  // magic statics), read-only afterwards
  static const Registry r = build_registry();
  return r;
}

Error make_error(Backend b, Status s, int index, std::string_view what)
{
  return Error {
      .status = s,
      .index = index,
      .message = std::format(
          "sparse LU ({}): {}{}",
          backend_name(b),
          what,
          index >= 0 ? std::format(" at pivot {}", index) : std::string {}),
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
      return "pivot below the tolerance, non-finite or element growth "
             "above the limit";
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
/// backend indexes it: n >= 0, col_ptr of size n + 1 from 0 to nnz and
/// non-decreasing (checked over the whole array before a single row
/// index is read, so every col_ptr value is a valid bound of row_idx),
/// rows in [0, n) and strictly increasing in each column (sorted, no
/// duplicates).  nnz <= INT_MAX follows from col_ptr.back() == nnz.
[[nodiscard]] bool valid(const Pattern& p) noexcept
{
  if (p.n < 0) {
    return false;
  }
  const auto n = static_cast<std::size_t>(p.n);
  if (p.col_ptr.size() != n + 1 || p.col_ptr.front() != 0
      || std::cmp_not_equal(p.col_ptr.back(), p.row_idx.size()))
  {
    return false;
  }
  for (std::size_t j = 0; j < n; ++j) {
    if (p.col_ptr[j] > p.col_ptr[j + 1]) {
      return false;
    }
  }
  for (std::size_t j = 0; j < n; ++j) {
    const auto begin = static_cast<std::size_t>(p.col_ptr[j]);
    const auto end = static_cast<std::size_t>(p.col_ptr[j + 1]);
    for (std::size_t q = begin; q < end; ++q) {
      const int r = p.row_idx[q];
      if (r < 0 || r >= p.n || (q > begin && p.row_idx[q - 1] >= r)) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

const std::vector<BackendInfo>& available_backends()
{
  return registry().info;
}

bool is_available(Backend b)
{
  return registry().ops[static_cast<std::size_t>(b)] != nullptr;
}

Backend choose_auto(int n, int threads)
{
  // The bake-off rule (docs/planning-options.md): the builtin LU at every
  // size and thread count.  Through the Newton loop it matched or beat
  // KLU on IEEE 118 and ACTIVSg2000 at 1-16 threads with less memory per
  // thread and no allocation after the first factor; SuperLU and Eigen
  // were 2-4x slower.  Its tiny-pivot failures fall back to a re-pivot or
  // the dense LU in the caller, so no backend is needed for robustness.
  (void)n;
  (void)threads;
  return Backend::builtin;
}

Symbolic::Symbolic(Backend backend,
                   Pattern pattern,
                   const Ops* ops,
                   void* handle,
                   std::shared_ptr<const void> keep_alive,
                   Options opts) noexcept
    : m_backend_(backend)
    , m_pattern_(std::move(pattern))
    , m_ops_(ops)
    , m_handle_(handle)
    , m_keep_alive_(std::move(keep_alive))
    , m_opts_(opts)
{
}

Symbolic::~Symbolic()
{
  if (m_handle_ != nullptr) {
    m_ops_->free_symbolic(m_handle_);
  }
}

std::size_t Symbolic::memory_bytes() const noexcept
{
  return sizeof(*this)
      + (sizeof(int)
         * (m_pattern_.col_ptr.capacity() + m_pattern_.row_idx.capacity()))
      + (m_handle_ != nullptr ? m_ops_->symbolic_bytes(m_handle_) : 0);
}

Expected<SymbolicPtr> analyze(Backend backend,
                              Pattern pattern,
                              const Options& opts)
{
  const auto& reg = registry();
  const auto i = static_cast<std::size_t>(backend);
  const auto* ops = reg.ops[i];
  if (ops == nullptr) {
    return std::unexpected(
        make_error(backend, Status::unavailable, -1, reg.info[i].note));
  }
  if (!valid(pattern)) {
    return std::unexpected(
        make_error(backend, Status::invalid, -1, "malformed CSC pattern"));
  }
  if (const auto why = invalid_options(opts); !why.empty()) {
    return std::unexpected(make_error(backend, Status::invalid, -1, why));
  }
  // written through `void**` by the backend, then owned by Symbolic
  void* handle = nullptr;  // NOLINT(misc-const-correctness)
  int index = -1;
  const auto st = ops->analyze(pattern, opts, &handle, &index);
  if (st != Status::ok) {
    return std::unexpected(make_error(backend, st, index, status_text(st)));
  }
  return std::make_shared<const Symbolic>(
      backend, std::move(pattern), ops, handle, reg.handles[i], opts);
}

Expected<SymbolicPtr> SymbolicCache::get(Backend backend,
                                         const Pattern& pattern,
                                         const Options& opts)
{
  const auto match = [&](const SymbolicPtr& s)
  {
    return s->backend() == backend && s->options() == opts
        && s->pattern() == pattern;
  };
  {
    const std::scoped_lock lock(m_mutex_);
    for (const auto& s : m_items_) {
      if (match(s)) {
        ++m_hits_;
        return s;
      }
    }
  }
  // analyse outside the lock; keep the first entry stored
  auto sym = analyze(backend, pattern, opts);
  if (!sym) {
    return sym;
  }
  const std::scoped_lock lock(m_mutex_);
  for (const auto& s : m_items_) {
    if (match(s)) {
      ++m_hits_;
      return s;
    }
  }
  if (m_items_.size() < m_capacity_) {
    m_items_.push_back(*sym);
  }
  return sym;
}

std::size_t SymbolicCache::size() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_items_.size();
}

long SymbolicCache::hits() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_hits_;
}

Numeric::Numeric(SymbolicPtr symbolic) noexcept
    : m_symbolic_(std::move(symbolic))
    , m_ops_(m_symbolic_ ? m_symbolic_->ops() : nullptr)
{
}

Numeric::~Numeric()
{
  release();
}

void Numeric::release() noexcept
{
  if (m_handle_ != nullptr) {
    m_ops_->free_numeric(m_handle_);
    m_handle_ = nullptr;
  }
  m_factored_ = false;
}

Numeric::Numeric(Numeric&& other) noexcept
    : m_symbolic_(std::move(other.m_symbolic_))
    , m_ops_(std::exchange(other.m_ops_, nullptr))
    , m_handle_(std::exchange(other.m_handle_, nullptr))
    , m_factored_(std::exchange(other.m_factored_, false))
    , m_stats_(other.m_stats_)
{
}

Numeric& Numeric::operator=(Numeric&& other) noexcept
{
  if (this != &other) {
    release();
    m_symbolic_ = std::move(other.m_symbolic_);
    m_ops_ = std::exchange(other.m_ops_, nullptr);
    m_handle_ = std::exchange(other.m_handle_, nullptr);
    m_factored_ = std::exchange(other.m_factored_, false);
    m_stats_ = other.m_stats_;
  }
  return *this;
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
  if (m_ops_ == nullptr || values.size() != m_symbolic_->pattern().nnz()) {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: factor without a symbolic / wrong value count",
    });
  }
  const auto& sym = *m_symbolic_;
  if (m_handle_ == nullptr) {
    const auto st =
        m_ops_->create(sym.pattern(), sym.options(), sym.handle(), &m_handle_);
    if (st != Status::ok) {
      return std::unexpected(
          make_error(sym.backend(), st, -1, status_text(st)));
    }
  }
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  int index = -1;
  const auto st =
      m_ops_->factor(sym.handle(), m_handle_, values.data(), &index);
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
  if (!m_factored_) {
    return factor(values);
  }
  const auto& sym = *m_symbolic_;
  if (values.size() != sym.pattern().nnz()) {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: refactor with a wrong value count",
    });
  }
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  int index = -1;
  const auto st =
      m_ops_->refactor(sym.handle(), m_handle_, values.data(), &index);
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
  if (!m_factored_ || std::cmp_not_equal(rhs.size(), m_symbolic_->pattern().n))
  {
    return std::unexpected(Error {
        .status = Status::invalid,
        .message = "sparse LU: solve before a factor / wrong rhs size",
    });
  }
  const auto& sym = *m_symbolic_;
  const bool prof = sym.options().profile;
  const auto t0 = prof ? Clock::now() : Clock::time_point {};
  const auto st = m_ops_->solve(sym.handle(), m_handle_, rhs.data());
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
      + (m_handle_ != nullptr ? m_ops_->numeric_bytes(m_handle_) : 0);
}

std::size_t Numeric::fill_nnz() const noexcept
{
  return m_handle_ != nullptr && m_factored_ ? m_ops_->fill_nnz(m_handle_) : 0;
}

}  // namespace gtopt::sparse_lu
