// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sparse_lu.cpp
 * @brief     gtopt's sparse LU: the gtopt-lu adapter and the plugins
 *
 * The numerical tests of the LU live in gtopt-lu (its own doctest
 * suite).  Here: the adapter (gtopt names are the gtlu types, the
 * registry readers see the plugins), the plugin loader (search path,
 * pre-load checks, ABI) and every backend this build has (builtin, and
 * KLU / SuperLU / Eigen when configured) on the same systems.
 */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtlu/sparse_lu.hpp>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/index_vector.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/sparse_lu_backend.hpp>
#include <unistd.h>

#include "config_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
// inside the layer's namespace: no using-directive leaks into the
// other tests of a unity batch
namespace gtopt::sparse_lu
{

namespace
{

/// The backends this build can run (builtin always).
std::vector<Backend> backends()
{
  std::vector<Backend> out;
  for (const auto& b : sparse_lu::available_backends()) {
    if (b.available) {
      out.push_back(b.backend);
    }
  }
  return out;
}

/// A random sparse non-symmetric n x n system with a structurally full
/// diagonal (dominant when `dominant`): pattern + CSC values.
struct LuSystem
{
  Pattern pattern;
  std::vector<double> values;
};

LuSystem random_system(int n, double density, std::uint32_t seed, bool dominant)
{
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> u(-1.0, 1.0);
  std::bernoulli_distribution keep(density);
  RawPatternBuilder pb(n);
  std::vector<double> v;
  std::vector<double> row_sum(static_cast<std::size_t>(n), 0.0);
  struct E
  {
    int r;
    int c;
    double v;
  };
  std::vector<E> es;
  for (int c = 0; c < n; ++c) {
    for (int r = 0; r < n; ++r) {
      if (r != c && keep(rng)) {
        es.push_back({.r = r, .c = c, .v = u(rng)});
        row_sum[static_cast<std::size_t>(r)] += std::abs(es.back().v);
      }
    }
  }
  for (int i = 0; i < n; ++i) {
    const double d =
        dominant ? row_sum[static_cast<std::size_t>(i)] + 1.0 : u(rng) + 2.0;
    es.push_back({.r = i, .c = i, .v = (i % 2 == 0) ? d : -d});
  }
  for (const auto& e : es) {
    pb.add(e.r, e.c);
  }
  IndexVector<Index> slot;
  LuSystem s {
      .pattern = pb.finish(slot),
      .values = {},
  };
  s.values.assign(s.pattern.nnz(), 0.0);
  for (const Index k : indices(slot)) {
    s.values[static_cast<std::size_t>(slot[k])] += es[k].v;
  }
  return s;
}

/// y = A x for a CSC matrix.
std::vector<double> multiply(const LuSystem& s, const std::vector<double>& x)
{
  std::vector<double> y(x.size(), 0.0);
  const auto& p = s.pattern;
  for (int c = 0; c < p.n; ++c) {
    for (int q = p.col_ptr[c]; q < p.col_ptr[c + 1]; ++q) {
      y[static_cast<std::size_t>(p.row_idx[q])] +=
          s.values[static_cast<std::size_t>(q)]
          * x[static_cast<std::size_t>(c)];
    }
  }
  return y;
}

double max_abs_diff(const std::vector<double>& a, const std::vector<double>& b)
{
  double d = 0.0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    d = std::max(d, std::abs(a[i] - b[i]));
  }
  return d;
}

/// Solve with `backend` and return x for the known solution `xs`.
double solve_error(Backend backend,
                   const LuSystem& s,
                   const std::vector<double>& xs)
{
  auto sym = sparse_lu::analyze(backend, s.pattern);
  REQUIRE(sym.has_value());
  Numeric num(*sym);
  REQUIRE(num.factor(s.values).has_value());
  auto b = multiply(s, xs);
  REQUIRE(num.solve(b).has_value());
  return max_abs_diff(b, xs);
}

}  // namespace

TEST_CASE("sparse LU: backend registry and names")  // NOLINT
{
  const auto all = sparse_lu::available_backends();
  REQUIRE(all.size() == 4);
  CHECK(all[0].backend == Backend::builtin);
  CHECK(all[0].available);
  CHECK(sparse_lu::is_available(Backend::builtin));
  for (const auto& b : all) {
    CHECK(parse_backend(backend_name(b.backend)) == b.backend);
    CHECK_FALSE(b.license.empty());
    if (!b.available) {
      CHECK_FALSE(b.note.empty());
      // opt-in at configure time: a plugin that is not built names the
      // gtopt option that builds it, Eigen the gtopt-lu one
      if (b.backend == Backend::eigen) {
        CHECK(b.note.contains("-DGTLU_EIGEN=ON"));
      } else if (b.note.contains("not found")) {
        CHECK(b.note.contains("-DGTOPT_SPARSE_LU_"));
      }
      auto sym = sparse_lu::analyze(
          b.backend, Pattern {.n = 1, .col_ptr = {0, 1}, .row_idx = {0}});
      REQUIRE_FALSE(sym.has_value());
      CHECK(sym.error().status == Status::unavailable);
    }
    MESSAGE(std::format("{}: {} {} {}",
                        backend_name(b.backend),
                        b.available ? "available" : "missing",
                        b.version,
                        b.available ? b.location : b.note));
  }
  CHECK(parse_backend("KLU") == Backend::klu);
  CHECK(parse_backend("SuperLU") == Backend::superlu);
  CHECK_FALSE(parse_backend("umfpack").has_value());
  CHECK_FALSE(parse_backend("").has_value());
  CHECK_FALSE(parse_backend("kl").has_value());
  CHECK(sparse_lu::is_available(choose_auto(200, 1)));
  CHECK(sparse_lu::is_available(choose_auto(20000, 16)));
}

TEST_CASE("sparse LU: pattern builder merges duplicates")  // NOLINT
{
  RawPatternBuilder pb(3);
  pb.add(2, 0);
  pb.add(0, 0);
  pb.add(1, 1);
  pb.add(0, 0);  // duplicate
  pb.add(2, 2);
  pb.add(0, 2);
  IndexVector<Index> slot;
  const auto p = pb.finish(slot);
  CHECK(p.n == 3);
  CHECK(p.col_ptr == std::vector<int> {0, 2, 3, 5});
  CHECK(p.row_idx == std::vector<int> {0, 2, 1, 0, 2});
  CHECK(slot == std::vector<int> {1, 0, 2, 0, 4, 3});
  // malformed patterns are refused
  auto bad = sparse_lu::analyze(
      Backend::builtin, Pattern {.n = 2, .col_ptr = {0, 1}, .row_idx = {0}});
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().status == Status::invalid);
  auto unsorted = sparse_lu::analyze(
      Backend::builtin,
      Pattern {.n = 2, .col_ptr = {0, 2, 3}, .row_idx = {1, 0, 1}});
  REQUIRE_FALSE(unsorted.has_value());
  CHECK(unsorted.error().status == Status::invalid);
}

TEST_CASE("sparse LU: plugin pre-load integrity checks")  // NOLINT
{
  // The KLU / SuperLU plugins are dlopen'ed after the same checks as the
  // LP / NLP plugins: a world-writable location is refused.  POSIX only:
  // fs::permissions does not change the Windows DACL that is checked.
  if constexpr (gtopt::platform::is_windows) {
    return;
  }
  const auto dir = std::filesystem::path {std::getenv("TMPDIR") != nullptr
                                              ? std::getenv("TMPDIR")
                                              : "/tmp"}
      / std::format("gtopt_sparse_lu_plugin_{}", ::getpid());
  std::filesystem::create_directories(dir);
  const auto lib = dir / "libgtopt_sparse_lu_klu.so";
  std::ofstream(lib) << "not an ELF";
  std::filesystem::permissions(dir, std::filesystem::perms::all);
  const auto why = plugin_preload_refusal(lib);
  CHECK_FALSE(why.empty());
  CHECK(why.contains("writable"));
  std::filesystem::permissions(dir,
                               std::filesystem::perms::owner_all
                                   | std::filesystem::perms::group_read
                                   | std::filesystem::perms::group_exec);
  // A safe location and no ELF identity: nothing to refuse before dlopen
  // (the dlopen itself then fails).
  CHECK(plugin_preload_refusal(lib).empty());
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("sparse LU: random systems on every backend")  // NOLINT
{
  for (const auto be : backends()) {
    CAPTURE(std::string {backend_name(be)});
    for (const int n : {1, 2, 7, 40, 200}) {
      for (const double dens : {0.02, 0.1, 0.3}) {
        CAPTURE(n);
        CAPTURE(dens);
        const auto s = random_system(
            n, dens, static_cast<std::uint32_t>(n * 31), /*dominant=*/true);
        std::vector<double> xs(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
          xs[static_cast<std::size_t>(i)] = std::sin(1.0 + i);
        }
        CHECK(solve_error(be, s, xs) < 1e-10);
      }
    }
    // non-dominant but well-posed (the pivoting backends pivot; the
    // builtin's static order holds on this diagonal)
    const auto s = random_system(60, 0.08, 7, /*dominant=*/false);
    std::vector<double> xs(60, 1.0);
    CHECK(solve_error(be, s, xs) < 1e-8);
  }
}

TEST_CASE(
    "sparse LU: refactor with the same pattern, stats and memory")  // NOLINT
{
  for (const auto be : backends()) {
    CAPTURE(std::string {backend_name(be)});
    auto s = random_system(120, 0.05, 11, /*dominant=*/true);
    auto sym = sparse_lu::analyze(be, s.pattern, Options {.profile = true});
    REQUIRE(sym.has_value());
    Numeric num(*sym);
    CHECK_FALSE(num.factored());
    std::vector<double> rhs(120, 1.0);
    CHECK_FALSE(num.solve(rhs).has_value());  // before a factor
    REQUIRE(num.factor(s.values).has_value());
    CHECK(num.fill_nnz() >= s.pattern.nnz());
    CHECK(num.memory_bytes() > 0);
    std::vector<double> xs(120);
    for (std::size_t i = 0; i < xs.size(); ++i) {
      xs[i] = std::cos(0.3 * static_cast<double>(i));
    }
    for (int round = 1; round <= 5; ++round) {
      for (std::size_t k = 0; k < s.values.size(); ++k) {
        s.values[k] *= 1.0 + (0.01 * round * std::sin(static_cast<double>(k)));
      }
      REQUIRE(num.refactor(s.values).has_value());
      auto b = multiply(s, xs);
      REQUIRE(num.solve(b).has_value());
      CHECK(max_abs_diff(b, xs) < 1e-10);
    }
    CHECK(num.stats().factors == 1);
    CHECK(num.stats().refactors == 5);
    CHECK(num.stats().solves == 5);
    CHECK(num.stats().factor_seconds > 0.0);
    // wrong sizes are refused, not undefined
    std::vector<double> shorter(s.values.size() - 1, 1.0);
    CHECK(num.refactor(shorter).error().status == Status::invalid);
    std::vector<double> small(3, 1.0);
    CHECK(num.solve(small).error().status == Status::invalid);
    // a moved-from Numeric is empty, the moved-to one still solves
    Numeric other(std::move(num));
    auto b = multiply(s, xs);
    REQUIRE(other.solve(b).has_value());
    CHECK(max_abs_diff(b, xs) < 1e-10);
    CHECK((*sym)->memory_bytes() >= sizeof(Symbolic));
  }
}

TEST_CASE("sparse LU: singular systems are reported")  // NOLINT
{
  for (const auto be : backends()) {
    CAPTURE(std::string {backend_name(be)});
    // two identical rows: numerically singular
    RawPatternBuilder pb(3);
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 3; ++c) {
        pb.add(r, c);
      }
    }
    IndexVector<Index> slot;
    auto p = pb.finish(slot);
    const std::vector<double> vals {1, 1, 2, 2, 2, 4, 3, 3, 5};  // CSC
    auto sym = sparse_lu::analyze(be, p);
    if (!sym) {
      CHECK(sym.error().status == Status::singular);
      continue;
    }
    Numeric num(*sym);
    auto r = num.factor(vals);
    REQUIRE_FALSE(r.has_value());
    CHECK((r.error().status == Status::singular
           || r.error().status == Status::tiny_pivot));
    CHECK_FALSE(num.factored());
    // structurally singular: an empty column
    const Pattern hole {.n = 2, .col_ptr = {0, 2, 2}, .row_idx = {0, 1}};
    auto hs = sparse_lu::analyze(be, hole);
    if (hs) {
      Numeric hn(*hs);
      CHECK_FALSE(hn.factor(std::vector<double> {1.0, 2.0}).has_value());
    } else {
      CHECK(hs.error().status != Status::ok);
    }
  }
}

TEST_CASE("sparse LU: one shared Symbolic, many threads")  // NOLINT
{
  // the thread-safety contract: the Symbolic is read-only and shared,
  // each thread owns its Numeric (run this under TSan)
  for (const auto be : backends()) {
    CAPTURE(std::string {backend_name(be)});
    const auto base = random_system(150, 0.04, 23, /*dominant=*/true);
    auto sym = sparse_lu::analyze(be, base.pattern);
    REQUIRE(sym.has_value());
    const SymbolicPtr& shared = *sym;
    constexpr int threads = 16;
    std::vector<double> err(threads, 1.0);
    {
      std::vector<std::jthread> pool;
      pool.reserve(threads);
      for (int t = 0; t < threads; ++t) {
        pool.emplace_back(
            [&, t]
            {
              Numeric num(shared);
              auto s = base;
              double worst = 0.0;
              std::vector<double> xs(150);
              for (int round = 0; round < 40; ++round) {
                for (std::size_t k = 0; k < s.values.size(); ++k) {
                  s.values[k] = base.values[k]
                      * (1.0 + (0.001 * (t + 1) * std::cos(round + k)));
                }
                for (std::size_t i = 0; i < xs.size(); ++i) {
                  xs[i] = std::sin(0.1 * (t + round + static_cast<int>(i)));
                }
                const auto ok =
                    round == 0 ? num.factor(s.values) : num.refactor(s.values);
                if (!ok) {
                  worst = 1.0;
                  break;
                }
                auto b = multiply(s, xs);
                if (!num.solve(b)) {
                  worst = 1.0;
                  break;
                }
                worst = std::max(worst, max_abs_diff(b, xs));
              }
              err[static_cast<std::size_t>(t)] = worst;
            });
      }
    }
    for (int t = 0; t < threads; ++t) {
      CAPTURE(t);
      CHECK(err[static_cast<std::size_t>(t)] < 1e-10);
    }
  }
}

TEST_CASE("sparse LU: the symbolic cache shares one analysis")  // NOLINT
{
  for (const auto be : backends()) {
    CAPTURE(std::string {backend_name(be)});
    const auto a = random_system(80, 0.05, 3, /*dominant=*/true);
    const auto b =
        random_system(80, 0.05, 4, /*dominant=*/true);  // another pattern
    SymbolicCache cache(2);
    constexpr int threads = 16;
    std::vector<SymbolicPtr> got(threads);
    std::vector<double> err(threads, 1.0);
    {
      std::vector<std::jthread> pool;
      pool.reserve(threads);
      for (int t = 0; t < threads; ++t) {
        pool.emplace_back(
            [&, t]
            {
              const auto& s = (t % 2 == 0) ? a : b;
              auto sym = cache.get(be, s.pattern);
              if (!sym) {
                return;
              }
              got[static_cast<std::size_t>(t)] = *sym;
              Numeric num(*sym);
              std::vector<double> xs(80, 0.5);
              if (num.factor(s.values)) {
                auto rhs = multiply(s, xs);
                if (num.solve(rhs)) {
                  err[static_cast<std::size_t>(t)] = max_abs_diff(rhs, xs);
                }
              }
            });
      }
    }
    CHECK(cache.size() == 2);
    for (int t = 0; t < threads; ++t) {
      CAPTURE(t);
      CHECK(err[static_cast<std::size_t>(t)] < 1e-10);
      REQUIRE(got[static_cast<std::size_t>(t)] != nullptr);
      CHECK(got[static_cast<std::size_t>(t)]->pattern()
            == ((t % 2 == 0) ? a : b).pattern);
    }
    // after the race every lookup returns the stored entry
    const auto again = cache.get(be, a.pattern);
    REQUIRE(again.has_value());
    CHECK(again->get() == cache.get(be, a.pattern)->get());
    CHECK(cache.hits() >= 2);
    // other options are another entry; past the capacity: not stored
    const auto c = random_system(30, 0.1, 5, /*dominant=*/true);
    REQUIRE(cache.get(be, c.pattern).has_value());
    CHECK(cache.size() == 2);
  }
}

TEST_CASE("sparse LU plugins: solve before / after a failed factor")  // NOLINT
{
  // The KLU / SuperLU entry points used to dereference a null numeric
  // factor (`num->f`, `num.l.Store`) when `solve` came before `factor`
  // or after a failed one.  They now return Status::failed.  Driven
  // through the plugin's own table: the layer's Numeric already refuses
  // such calls before reaching the plugin.
  int tested = 0;
  for (const auto& b : sparse_lu::available_backends()) {
    if (!b.available
        || (b.backend != Backend::klu && b.backend != Backend::superlu))
    {
      continue;
    }
    CAPTURE(std::string {backend_name(b.backend)});
    // the plugin's own table, through the layer's typed accessor (the
    // layer keeps the plugin loaded)
    const auto an = sparse_lu::analyze(b.backend,
                                       Pattern {
                                           .n = 1,
                                           .col_ptr = {0, 1},
                                           .row_idx = {0},
                                       });
    REQUIRE(an.has_value());
    REQUIRE((an && (*an)->backend() == b.backend));
    const Symbolic::Ops* ops = an ? (*an)->ops() : nullptr;
    REQUIRE(ops != nullptr);
    REQUIRE(ops->abi == k_backend_abi);

    // 2 x 2 diagonal
    const Pattern p {
        .n = 2,
        .col_ptr = {0, 1, 2},
        .row_idx = {0, 1},
    };
    const Options o {};
    void* sym = nullptr;
    int index = -1;
    REQUIRE(ops->analyze(p, o, &sym, &index) == Status::ok);
    void* num = nullptr;
    REQUIRE(ops->create(p, o, sym, &num) == Status::ok);
    std::vector<double> rhs {1.0, 2.0};
    CHECK(ops->solve(sym, num, rhs.data()) == Status::failed);

    // a singular matrix: the factor fails, solve still refuses
    const std::vector<double> zero {0.0, 0.0};
    CHECK(ops->factor(sym, num, zero.data(), &index) != Status::ok);
    CHECK(ops->solve(sym, num, rhs.data()) == Status::failed);

    // a good factor solves; a failed refactor refuses again
    const std::vector<double> good {2.0, 4.0};
    REQUIRE(ops->factor(sym, num, good.data(), &index) == Status::ok);
    REQUIRE(ops->solve(sym, num, rhs.data()) == Status::ok);
    CHECK(rhs[0] == doctest::Approx(0.5));
    CHECK(rhs[1] == doctest::Approx(0.5));
    CHECK(ops->refactor(sym, num, zero.data(), &index) != Status::ok);
    CHECK(ops->solve(sym, num, rhs.data()) == Status::failed);

    ops->free_numeric(num);
    ops->free_symbolic(sym);
    ++tested;
  }
  if (tested == 0) {
    MESSAGE("no KLU / SuperLU plugin built: skipped");
  }
}

TEST_CASE("sparse LU adapter: gtopt names are the gtopt-lu types")  // NOLINT
{
  static_assert(std::is_same_v<sparse_lu::Pattern, gtlu::Pattern>);
  static_assert(std::is_same_v<sparse_lu::Numeric, gtlu::Numeric>);
  static_assert(std::is_same_v<sparse_lu::Options, gtlu::Options>);
  static_assert(std::is_same_v<sparse_lu::Backend, gtlu::Backend>);
  // composition, not inheritance: gtlu::SymbolicCache::get is not
  // virtual, so a gtopt cache reached as a gtlu::SymbolicCache& would
  // skip the plugin probe; the adapter must not convert to it
  static_assert(!std::is_base_of_v<gtlu::SymbolicCache, SymbolicCache>);
  static_assert(!std::is_convertible_v<SymbolicCache&, gtlu::SymbolicCache&>);
  // one strict index type set for gtopt, gtopt-lu and gtopt-dynamics
  static_assert(std::is_same_v<gtopt::Index, gtlu::Index>);
  static_assert(std::is_same_v<gtopt::IndexVector<Index>,
                               gtlu::IndexVector<gtlu::Index>>);
  static_assert(std::is_same_v<gtopt::Idx<LuRowTag>, LuRow>);
  static_assert(std::is_same_v<gtopt::MaybeIdx<LuColTag>,
                               gtlu::MaybeIdx<gtlu::LuColTag>>);
  CHECK(lu_version() == gtlu::version());
  CHECK_FALSE(lu_version().empty());
  // the builtin backend is gtopt-lu's, under its own licence
  const auto info = sparse_lu::backend_info(Backend::builtin);
  CHECK(info.available);
  CHECK(info.license.contains("MIT OR Apache-2.0"));
}

TEST_CASE("sparse LU adapter: the pinned gtopt-lu defaults")  // NOLINT
{
  // gtopt's docs and CHANGELOG describe these library defaults of the
  // pinned gtopt-lu (CMakeLists.txt, CPMAddPackage gtopt_lu): a repin
  // that changes one of them must trip here and update the docs
  // (docs/planning-options.md, "Threshold pivoting" and following)
  const Options o {};
  CHECK(o.pivoting == Pivoting::static_order);
  CHECK(o.ordering == Ordering::btf_amd);
  CHECK(o.threshold_u == doctest::Approx(0.1));
  CHECK_FALSE(o.threshold_fallback);  // on in the AC check, not here
  CHECK(o.threshold_retry_partial);
  CHECK(o.pivot_mode == PivotMode::relative);
  CHECK(o.pivot_tolerance == doctest::Approx(1e-12));
  CHECK(o.growth_limit == doctest::Approx(1e8));
  CHECK(o.scaling == Scaling::none);
  CHECK(o.refine_max_iter == 0);
  CHECK(o.refine_tol
        == doctest::Approx(4.0 * std::numeric_limits<double>::epsilon()));
  // the always-on roundoff floor of the builtin pivot tests:
  // |d| <= 1e3·eps·s fails whatever pivot_tolerance / pivot_mode say
  static_assert(gtlu::detail::k_pivot_roundoff
                == 1e3 * std::numeric_limits<double>::epsilon());
  // [[1, 1], [1, 1 + 1e-15]]: the second pivot cancels to ~4.4 eps,
  // under the floor (2.2e-13); it fails also in absolute mode with a
  // zero tolerance (before the floor, it factored on it)
  const Pattern p {
      .n = 2,
      .col_ptr = {0, 2, 4},
      .row_idx = {0, 1, 0, 1},
  };
  const std::vector<double> vals {1.0, 1.0, 1.0, 1.0 + 1e-15};
  for (const auto mode : {PivotMode::relative, PivotMode::absolute}) {
    CAPTURE(std::string {pivot_mode_name(mode)});
    Options strict0;
    strict0.pivot_mode = mode;
    strict0.pivot_tolerance = 0.0;
    auto sym = sparse_lu::analyze(Backend::builtin, p, strict0);
    REQUIRE(sym.has_value());
    Numeric num(*sym);
    const auto r = num.factor(vals);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().status == Status::tiny_pivot);
  }
}

TEST_CASE("sparse LU adapter: readers install the plugin probe")  // NOLINT
{
  // after any gtopt reader, a plugin backend that is not built says why
  // (gtopt's note, not gtopt-lu's "no probe installed"), also when it
  // is read through gtlu:: directly
  CHECK(sparse_lu::is_available(Backend::builtin));
  for (const auto b : {Backend::klu, Backend::superlu}) {
    const auto info = gtlu::backend_info(b);
    CAPTURE(std::string {backend_name(b)});
    CHECK_FALSE(info.note.contains("set_external_backend_probe"));
    CHECK(info.available == sparse_lu::is_available(b));
  }
  install_plugin_backends();  // idempotent
  SymbolicCache cache(4);
  const Pattern p {
      .n = 1,
      .col_ptr = {0, 1},
      .row_idx = {0},
  };
  auto sym = cache.get(Backend::builtin, p);
  REQUIRE(sym.has_value());
  CHECK(cache.size() == 1);
}

TEST_CASE("sparse LU: exe_dir and the closed plugin search path")  // NOLINT
{
  namespace fs = std::filesystem;
  namespace pd = plugin_detail;
  const auto dir = gtopt::test::unique_test_dir("sparse_lu_exe_dir");

  SUBCASE("exe_dir is the parent of the link target")
  {
    if constexpr (gtopt::platform::is_windows) {
      return;  // needs a symlink (a Windows privilege)
    }
    const auto link = dir / "self";
    fs::create_symlink("/opt/gtopt/bin/gtopt", link);
    CHECK(pd::exe_dir(link) == fs::path {"/opt/gtopt/bin"});
  }

  SUBCASE("a long target is read whole, never truncated")
  {
    if constexpr (gtopt::platform::is_windows) {
      return;  // needs a symlink (a Windows privilege)
    }
    // close to PATH_MAX: the old fixed 4096-byte readlink buffer kept
    // only a prefix of a longer target without an error
    fs::path target {"/"};
#ifdef __APPLE__
    // Darwin caps a symlink target at PATH_MAX = 1024 (ENAMETOOLONG).
    constexpr int segments = 9;
#else
    constexpr int segments = 39;
#endif
    for (int i = 0; i < segments; ++i) {
      target /= std::string(100, static_cast<char>('a' + (i % 26)));
    }
    target /= "gtopt";
    const auto link = dir / "long";
    fs::create_symlink(target, link);
    CHECK(pd::exe_dir(link) == target.parent_path());
  }

  SUBCASE("an unreadable link gives an empty path")
  {
    CHECK(pd::exe_dir(dir / "missing").empty());
    CHECK(pd::exe_dir(dir).empty());  // a directory, not a link
  }

  SUBCASE("the running test binary has a directory")
  {
    CHECK_FALSE(pd::exe_dir().empty());
  }

  SUBCASE("the search path is closed: an external GTOPT_PLUGIN_DIR is out")
  {
    // gtoptTests runs in its build tree; the scratch dir lies outside it.
    REQUIRE_FALSE(path_inside(dir, running_own_tree().root));
    const test::config::ScopedEnv env {"GTOPT_PLUGIN_DIR", dir.string()};
    const test::config::ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS",
                                         std::nullopt};
    const auto dirs = pd::plugin_search_dirs();
    CHECK(std::ranges::find(dirs, dir) == dirs.end());
    CHECK(std::ranges::find(dirs, fs::path {"/usr/local/lib/gtopt/plugins"})
          == dirs.end());
  }

  SUBCASE("opt-in: GTOPT_ALLOW_EXTERNAL_PLUGINS=1 searches it first")
  {
    const test::config::ScopedEnv env {"GTOPT_PLUGIN_DIR", dir.string()};
    const test::config::ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "1"};
    const auto dirs = pd::plugin_search_dirs();
    REQUIRE_FALSE(dirs.empty());
    CHECK(dirs.front() == dir);
  }

  SUBCASE("probe_plugin: only klu / superlu, a missing one names its option")
  {
    const auto none = pd::probe_plugin(Backend::builtin);
    CHECK(none.ops == nullptr);
    CHECK_FALSE(none.info.note.empty());
    const test::config::ScopedEnv env {"GTOPT_PLUGIN_DIR", dir.string()};
    const test::config::ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "1"};
    for (const auto b : {Backend::klu, Backend::superlu}) {
      const auto got = pd::probe_plugin(b);
      if (got.ops == nullptr) {
        CHECK(got.info.note.contains("-DGTOPT_SPARSE_LU_"));
      } else {
        CHECK(got.ops->backend == b);
        CHECK(got.ops->abi == k_backend_abi);
        CHECK_FALSE(got.info.location.empty());
      }
    }
  }
  fs::remove_all(dir);
}

}  // namespace gtopt::sparse_lu
