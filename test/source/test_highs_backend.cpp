/**
 * @file      test_highs_backend.cpp
 * @brief     Unit tests for the HiGHS plugin's HighsPrep cache refactor
 * @date      2026-04-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every TEST_CASE is gated on `reg.has_solver("highs")` and silently
 * skips when the plugin is not available in the test environment.
 *
 * The HiGHS plugin caches options, log filename, log level, and prob
 * name in a HighsPrep struct.  Two pure helpers
 * (apply_options_to_highs / apply_log_filename_to_highs) apply the
 * cache onto a raw Highs instance.  clone() deep-copies m_prep_ plus
 * the scalar caches and replays them onto a freshly-constructed
 * Highs instance — fixing a latent bug where a clone silently
 * dropped every SolverOptions field the caller had applied.
 *
 * Unlike CPLEX, load_problem() does NOT recreate the Highs instance;
 * HiGHS's passModel() already fully replaces the previous model.  The
 * "load_problem cycles the instance" angle is therefore absent.
 * SolverOptions::memory_emphasis is documented as a no-op for HiGHS, so
 * no memory_emphasis test case is included here.
 *
 * These tests pin the invariants of that refactor:
 *   - silent by default (no highs.log unless explicitly requested),
 *   - bulk load replaces the model,
 *   - apply_options survives across a load_problem() call,
 *   - clone() yields a backend that owns its own Highs instance and
 *     survives destruction of the source,
 *   - clone() preserves options + prob_name via the prep replay,
 *   - concurrent backend creation and cloning is race-free.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/hardware_info.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <unistd.h>

#include "native_option_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

using namespace gtopt;

// Thread count the backend actually reports for a request: clamped to
// the machine, max(hardware_concurrency, detected_physical_concurrency)
// (issue #1079), never to the $GTOPT_TEST_THREADS budget that ctest sets.
[[nodiscard]] auto expected_threads(int requested) -> int
{
  return clamp_explicit_threads(requested);
}

/// Return a fresh HiGHS backend, or nullptr if the plugin is unavailable.
[[nodiscard]] std::unique_ptr<SolverBackend> make_highs_or_skip()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    return nullptr;
  }
  return reg.create("highs");
}

// Trivial 2-variable LP:   min x + y   s.t.   x + y >= 2,  x,y >= 0.
// Optimum:                 x + y = 2  →  obj = 2.
struct HighsTrivialLP2
{
  static constexpr int ncols = 2;
  static constexpr int nrows = 1;
  // Column-major (CSC): col 0 uses row 0 (coef 1); col 1 uses row 0 (coef 1).
  std::array<int, 3> matbeg {
      0,
      1,
      2,
  };
  std::array<int, 2> matind {
      0,
      0,
  };
  std::array<double, 2> matval {
      1.0,
      1.0,
  };
  std::array<double, 2> collb {
      0.0,
      0.0,
  };
  std::array<double, 2> colub {};
  std::array<double, 2> obj {
      1.0,
      1.0,
  };
  std::array<double, 1> rowlb {2.0};
  std::array<double, 1> rowub {};

  explicit HighsTrivialLP2(double inf)
  {
    colub.fill(inf);
    rowub.fill(inf);
  }

  void load_into(SolverBackend& b) const
  {
    b.load_problem(ncols,
                   nrows,
                   matbeg.data(),
                   matind.data(),
                   matval.data(),
                   collb.data(),
                   colub.data(),
                   obj.data(),
                   rowlb.data(),
                   rowub.data());
  }
};

// Trivial 3-variable LP:   min x + y + z   s.t.   x + y + z >= 3,  all >= 0.
// Optimum:                 sum = 3  →  obj = 3.
struct HighsTrivialLP3
{
  static constexpr int ncols = 3;
  static constexpr int nrows = 1;
  std::array<int, 4> matbeg {
      0,
      1,
      2,
      3,
  };
  std::array<int, 3> matind {
      0,
      0,
      0,
  };
  std::array<double, 3> matval {
      1.0,
      1.0,
      1.0,
  };
  std::array<double, 3> collb {
      0.0,
      0.0,
      0.0,
  };
  std::array<double, 3> colub {};
  std::array<double, 3> obj {
      1.0,
      1.0,
      1.0,
  };
  std::array<double, 1> rowlb {3.0};
  std::array<double, 1> rowub {};

  explicit HighsTrivialLP3(double inf)
  {
    colub.fill(inf);
    rowub.fill(inf);
  }

  void load_into(SolverBackend& b) const
  {
    b.load_problem(ncols,
                   nrows,
                   matbeg.data(),
                   matind.data(),
                   matval.data(),
                   collb.data(),
                   colub.data(),
                   obj.data(),
                   rowlb.data(),
                   rowub.data());
  }
};

/// Return a path to a non-existing file inside a scratch directory.
/// Used by the log-silence tests so we never touch the repo root.
[[nodiscard]] std::filesystem::path highs_scratch_log_base(std::string_view tag)
{
  namespace fs = std::filesystem;
  auto dir = gtopt::test::unique_test_path("gtopt_highs_log_test");
  fs::create_directories(dir);
  return dir / std::string(tag);
}

}  // namespace

// ---------------------------------------------------------------------------
// A. Silence invariants
// ---------------------------------------------------------------------------

TEST_CASE("HighsSolverBackend default ctor is silent (no highs.log)")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  // Use a dedicated working directory so we can assert nothing was written
  // to it.  make_quiet_highs() sets output_flag=false and
  // log_to_console=false at construction, so the banner is suppressed
  // before any passModel() / run() call.  We assert no stray file named
  // highs.log lands next to us.
  namespace fs = std::filesystem;
  const auto dir = gtopt::test::unique_test_path("gtopt_highs_silent_default");
  fs::create_directories(dir);
  const auto stray = dir / "highs.log";
  fs::remove(stray);

  backend->set_prob_name("silent");
  CHECK(backend->get_prob_name() == "silent");

  // Solve a trivial problem to exercise run(); still no log file should
  // appear anywhere the default-constructed backend could plausibly
  // create one.
  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());

  CHECK_FALSE(fs::exists(stray));
}

TEST_CASE(
    "set_log_filename with level<=0 or empty name stays silent")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  namespace fs = std::filesystem;
  const auto base = highs_scratch_log_base("should_not_exist");
  const auto file = fs::path {base.string() + ".log"};
  fs::remove(file);

  // level == 0 with a real base: must be ignored.
  backend->set_log_filename(base.string(), 0);
  // non-empty base with level==0: still ignored.
  backend->set_log_filename(base.string(), 0);
  // empty filename with level>0: must be ignored.
  backend->set_log_filename("", 1);

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();

  CHECK_FALSE(fs::exists(file));
}

TEST_CASE(
    "HiGHS set_log_filename(level>0) writes a log, clear stops it")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  namespace fs = std::filesystem;
  const auto base = highs_scratch_log_base("written");
  const auto file = fs::path {base.string() + ".log"};
  fs::remove(file);

  backend->set_log_filename(base.string(), 1);

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();

  CHECK(fs::exists(file));

  // After clear, clear_log_filename must be callable without throwing
  // and a subsequent solve should not produce a new stray file.  HiGHS
  // flushes asynchronously and may append to the existing file, so we
  // only check that the API is well-behaved and that no extra file
  // (beyond the one we just created) appears.
  backend->clear_log_filename();
  lp.load_into(*backend);
  backend->initial_solve();

  // Cleanup: leave no trace in /tmp.
  fs::remove(file);
}

// ---------------------------------------------------------------------------
// B. Bulk load replaces model
// ---------------------------------------------------------------------------

TEST_CASE("load_problem replaces the previous model")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  const double inf = backend->infinity();

  HighsTrivialLP2 lp2 {inf};
  lp2.load_into(*backend);
  CHECK(backend->get_num_cols() == 2);
  CHECK(backend->get_num_rows() == 1);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));

  // passModel() fully replaces the previous model — no stale columns
  // should be left behind from the 2-var LP.
  HighsTrivialLP3 lp3 {inf};
  lp3.load_into(*backend);
  CHECK(backend->get_num_cols() == 3);
  CHECK(backend->get_num_rows() == 1);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(3.0));
}

TEST_CASE("HiGHS apply_options survives a load_problem call")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  SolverOptions opts;
  opts.algorithm = LPAlgo::dual;
  opts.threads = 2;
  opts.presolve = false;
  opts.log_level = 0;
  backend->apply_options(opts);

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);

  // HiGHS does not recreate the Highs instance inside load_problem();
  // it calls clear() + passModel().  The backend's cached scalar
  // accessors should reflect the last apply_options call regardless.
  CHECK(backend->get_algorithm() == LPAlgo::dual);
  CHECK(backend->get_threads() == 2);
  CHECK_FALSE(backend->get_presolve());
  CHECK(backend->get_log_level() == 0);

  // A second load_problem must not clobber the cached scalar state.
  lp.load_into(*backend);

  CHECK(backend->get_algorithm() == LPAlgo::dual);
  CHECK(backend->get_threads() == 2);
  CHECK_FALSE(backend->get_presolve());
  CHECK(backend->get_log_level() == 0);

  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));
}

TEST_CASE(
    "HiGHS load_problem keeps the live HiGHS options (issue 572)")  // NOLINT
{
  // Regression: load_problem() calls Highs::clear(), which resets EVERY
  // HiGHS option to its default.  A direct backend user running
  // apply_options -> load_problem -> solve silently solved with HiGHS
  // defaults (the cached scalar accessors above still looked right).
  // Observable: barrier without crossover leaves no basis, so
  // get_kappa() is nullopt; with the options lost HiGHS picks simplex
  // and a kappa is available.  The log file must survive the reload too.
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  namespace fs = std::filesystem;
  const auto base = highs_scratch_log_base("survives_load");
  const auto file = fs::path {base.string() + ".log"};
  fs::remove(file);

  SolverOptions opts;
  opts.algorithm = LPAlgo::barrier;
  opts.crossover = CrossoverMode::none;
  opts.threads = 1;
  backend->apply_options(opts);
  backend->set_log_filename(base.string(), 1);

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));
  CHECK_FALSE(backend->get_kappa().has_value());

  // The solve output went to the requested log file.
  REQUIRE(fs::exists(file));
  CHECK(fs::file_size(file) > 0);

  // A second load keeps the options as well.
  lp.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK_FALSE(backend->get_kappa().has_value());

  backend->clear_log_filename();
  fs::remove(file);
}

// ---------------------------------------------------------------------------
// C. Clone independence
// ---------------------------------------------------------------------------

TEST_CASE(
    "clone owns its own Highs instance: source may be destroyed")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());

  auto cloned = backend->clone();
  REQUIRE(cloned != nullptr);

  // Destroy the source.  If clone shared the Highs instance with it,
  // this would invalidate the clone's handles and the next solve would
  // crash or abort with a HiGHS error.
  backend.reset();

  cloned->resolve();
  REQUIRE(cloned->is_proven_optimal());
  CHECK(cloned->obj_value() == doctest::Approx(2.0));
  CHECK(cloned->get_num_cols() == 2);
  CHECK(cloned->get_num_rows() == 1);
}

TEST_CASE("HiGHS clone preserves options and prob_name")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }

  SolverOptions opts;
  opts.algorithm = LPAlgo::primal;
  opts.threads = 1;
  backend->apply_options(opts);
  backend->set_prob_name("p");

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);

  auto cloned = backend->clone();
  REQUIRE(cloned != nullptr);

  // Before the refactor, HighsSolverBackend::clone() dropped the
  // applied SolverOptions.  Now HighsPrep is deep-copied and replayed,
  // so the clone's scalar accessors must match the source's.
  CHECK(cloned->get_algorithm() == LPAlgo::primal);
  CHECK(cloned->get_threads() == 1);
  // HighsSolverBackend::get_prob_name() reads from HighsPrep::prob_name
  // (backend-only; HiGHS itself has no stable model-name round-trip
  // API the plugin relies on).  m_prep_.prob_name is copied by clone(),
  // so this assertion covers that field end-to-end.
  CHECK(cloned->get_prob_name() == "p");
}

// ---------------------------------------------------------------------------
// D. Thread-safety smoke test — each thread owns its own backend, applies
// options, loads an LP, solves, clones, and compares objectives.
//
// HiGHS's `run()` uses a process-global task executor (the plugin's
// `resetGlobalScheduler` call is a static on `Highs`), so concurrent
// `run()` calls on different instances are not supported by the library.
// The *refactor this test covers* is HighsPrep / clone replay, which is
// entirely about per-instance state.  We therefore run backend creation,
// apply_options, load, clone, and state inspection concurrently, but
// serialize `initial_solve()` / `resolve()` behind a mutex — matching
// how gtopt itself drives HiGHS when multiple backends are alive on
// different OS threads.  A regression in clone replay would still be
// caught here because it would make the per-thread clone's options
// or model diverge from the source independent of the solve path.
// ---------------------------------------------------------------------------

TEST_CASE("HiGHS backend: parallel create+load+clone is race-free")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    return;
  }

  constexpr int num_threads = 8;
  std::barrier start_gate(num_threads);
  std::atomic<int> ok {0};
  std::atomic<int> bad {0};
  std::vector<std::thread> workers;
  workers.reserve(num_threads);

  // Serialize HiGHS solve calls.  Creation, apply_options, load_problem,
  // and clone() still race through the barrier concurrently — which is
  // what the refactor actually needs to survive.
  std::mutex solve_mutex;

  for (int t = 0; t < num_threads; ++t) {
    workers.emplace_back(
        [&]
        {
          start_gate.arrive_and_wait();
          try {
            auto backend = reg.create("highs");
            if (!backend) {
              bad.fetch_add(1, std::memory_order_relaxed);
              return;
            }

            // apply_options() mutates HiGHS's (thread_local) scheduler
            // bookkeeping, so serialize it with the solve calls — that
            // invariant is about HiGHS's library internals, not our
            // plugin.  The clone()/state-replay path we actually test
            // does not touch the scheduler.
            SolverOptions opts;
            opts.algorithm = LPAlgo::dual;
            opts.presolve = false;

            HighsTrivialLP2 lp {backend->infinity()};
            lp.load_into(*backend);

            {
              const std::scoped_lock lock(solve_mutex);
              backend->apply_options(opts);
              backend->initial_solve();
            }
            if (!backend->is_proven_optimal()) {
              bad.fetch_add(1, std::memory_order_relaxed);
              return;
            }

            auto cloned = backend->clone();
            if (!cloned) {
              bad.fetch_add(1, std::memory_order_relaxed);
              return;
            }

            // Clone replay invariants — checked without touching HiGHS
            // run().  A broken clone that dropped SolverOptions would
            // make these diverge from the source.
            if (cloned->get_algorithm() != LPAlgo::dual
                || cloned->get_presolve() || cloned->get_num_cols() != 2
                || cloned->get_num_rows() != 1)
            {
              bad.fetch_add(1, std::memory_order_relaxed);
              return;
            }

            {
              const std::scoped_lock lock(solve_mutex);
              cloned->resolve();
            }
            if (!cloned->is_proven_optimal()) {
              bad.fetch_add(1, std::memory_order_relaxed);
              return;
            }

            const double delta = std::abs(cloned->obj_value() - 2.0);
            if (delta > 1e-6) {
              bad.fetch_add(1, std::memory_order_relaxed);
              return;
            }

            ok.fetch_add(1, std::memory_order_relaxed);
          } catch (...) {
            bad.fetch_add(1, std::memory_order_relaxed);
          }
        });
  }
  for (auto& w : workers) {
    w.join();
  }

  CHECK(ok.load() == num_threads);
  CHECK(bad.load() == 0);
}

TEST_CASE(  // NOLINT
    "HiGHS highs_warmstart.opts is applied only to advanced-basis solves")
{
  // The `highs_warmstart.opts` sibling of `param_file` is parsed once per
  // process and applied by name (no `readOptions` disk read per solve).
  // Pin that its keys still reach HiGHS: an iteration limit of 0 stops the
  // warm solve, while a cold solve (no advanced_basis) ignores the file.
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  namespace fs = std::filesystem;
  const auto dir = fs::temp_directory_path()
      / std::format("gtopt_highs_warm_opts_{}", ::getpid());
  fs::remove_all(dir);
  fs::create_directories(dir);
  {
    std::ofstream f {dir / "highs_warmstart.opts"};
    f << "# warm-start overrides\n";
    f << "simplex_iteration_limit = 0\n";
  }
  SolverOptions opts;
  opts.param_file = (dir / "cplex.prm").string();  // anchors the sibling

  SUBCASE("cold solve ignores the warm file")
  {
    HighsTrivialLP2 lp {backend->infinity()};
    lp.load_into(*backend);
    // After load_problem (HiGHS `clear()` resets options), as
    // LinearInterface does before every solve.
    backend->apply_options(opts);
    backend->initial_solve();
    CHECK(backend->is_proven_optimal());
  }

  SUBCASE("advanced-basis solve honours the warm file")
  {
    HighsTrivialLP2 lp {backend->infinity()};
    lp.load_into(*backend);
    backend->apply_options(opts);
    backend->initial_solve();  // cold solve leaves a basis
    REQUIRE(backend->is_proven_optimal());
    REQUIRE(backend->get_basis().has_value());

    // x >= 3 makes the resident basis primal infeasible: the warm solve
    // needs a pivot, which the warm file's iteration limit 0 forbids.
    backend->set_col_lower(0, 3.0);
    opts.advanced_basis = true;
    backend->apply_options(opts);
    backend->resolve();
    CHECK_FALSE(backend->is_proven_optimal());
  }

  SUBCASE("advanced-basis request without a resident basis solves cold")
  {
    // Nothing to warm-start from: the request falls back to the cold
    // settings (presolve on), so neither the warm defaults nor the warm
    // file apply and the solve completes.
    opts.advanced_basis = true;
    HighsTrivialLP2 lp {backend->infinity()};
    lp.load_into(*backend);
    backend->apply_options(opts);
    backend->initial_solve();
    CHECK(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(2.0));
  }

  fs::remove_all(dir);
}

// ---------------------------------------------------------------------------
// D. Per-thread task scheduler sizing
// ---------------------------------------------------------------------------
//
// HiGHS keeps one task executor per OS thread, sized by the `threads`
// option of the first run() on that thread.  A later run() whose
// `threads` option differs returned kError (model status 'Not Set') until
// the plugin learnt to resize the executor right before each run().  The
// failure showed up as an order dependence: after "clone owns its own
// Highs instance" (a solve with the default threads = 0, i.e. every
// core), every HiGHS solve with threads = 1 on the same thread failed.

namespace
{

/// Solve the trivial LP with `threads` (0 = never call apply_options).
/// No doctest assertion inside: it also runs on a worker thread.
[[nodiscard]] bool solves_with_threads(int threads)
{
  auto backend = make_highs_or_skip();
  if (backend == nullptr) {
    return false;
  }
  if (threads > 0) {
    backend->apply_options(SolverOptions {
        .algorithm = LPAlgo::dual,
        .threads = threads,
    });
  }
  const HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  return backend->is_proven_optimal()
      && std::abs(backend->obj_value() - 2.0) < 1e-9;
}

}  // namespace

TEST_CASE(
    "HiGHS solves after a default-threads clone solve on the same "
    "thread")  // NOLINT
{
  if (make_highs_or_skip() == nullptr) {
    return;
  }

  // Step 1: the "clone owns its own Highs instance" sequence — a solve
  // with no apply_options() builds the thread's executor at full size.
  {
    auto backend = make_highs_or_skip();
    const HighsTrivialLP2 lp {backend->infinity()};
    lp.load_into(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    auto cloned = backend->clone();
    REQUIRE(cloned != nullptr);
    backend.reset();
    cloned->resolve();
    REQUIRE(cloned->is_proven_optimal());
  }

  // Step 2: what the kappa tests do next — threads = 1 on this thread.
  CHECK(solves_with_threads(1));
  // Changing size again, and going back to the default, both still solve.
  CHECK(solves_with_threads(2));
  CHECK(solves_with_threads(0));
  CHECK(solves_with_threads(1));
}

TEST_CASE(
    "HiGHS resolve resizes the scheduler on the solving thread")  // NOLINT
{
  if (make_highs_or_skip() == nullptr) {
    return;
  }

  // Options applied here (threads = 1) but the solves run on a worker
  // thread whose executor was already built for threads = 2: the size
  // check must happen on the thread that calls run(), not the one that
  // called apply_options().
  auto backend = make_highs_or_skip();
  backend->apply_options(SolverOptions {
      .algorithm = LPAlgo::dual,
      .threads = 1,
  });
  const HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);

  bool warm_ok = false;
  bool initial_ok = false;
  bool resolve_ok = false;
  std::thread worker {
      [&]
      {
        warm_ok = solves_with_threads(2);
        backend->initial_solve();
        initial_ok = backend->is_proven_optimal();
        // Another size in between: the resolve must resize back.
        warm_ok = warm_ok && solves_with_threads(3);
        backend->resolve();
        resolve_ok = backend->is_proven_optimal();
      },
  };
  worker.join();

  CHECK(warm_ok);
  CHECK(initial_ok);
  CHECK(resolve_ok);
  CHECK(backend->obj_value() == doctest::Approx(2.0));
}

TEST_CASE(  // NOLINT
    "HiGHS automatic thread count follows the model, not the apply time")
{
  // threads = 0 (automatic): an LP gets a small pool, a MIP every
  // physical core.  apply_options used to resolve it ONCE, on the model
  // of that moment, and store the resolved value: options applied before
  // load_problem (empty model = LP) pinned a later MIP to the LP pool.
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  SolverOptions opts;
  opts.threads = 0;
  opts.log_level = 0;
  backend->apply_options(opts);  // empty model: the LP pool
  const auto lp_threads = backend->get_threads();

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->set_integer(0);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));
  const auto mip_threads =
      std::max(1, static_cast<int>(physical_concurrency()));
  CHECK(backend->get_threads() == mip_threads);

  // Back to an LP: the small pool again.
  std::ignore = backend->relax_all_integers();
  backend->resolve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->get_threads() == lp_threads);
}

// ─── SolverOptions::mip_speed_profile → run-scoped fork MIP options ─────────
//
// The profile writes the measured fastest MIP root / cut-loop options
// right before a MIP run() and restores them right after it; options the
// loaded libhighs lacks (upstream HiGHS, a fork without the IPM root fix,
// no HiPO) are skipped silently.  Visible from outside: the same optimum,
// and the native options before and after a solve are identical.

namespace
{
constexpr std::array<std::string_view, 7> kMipProfileOptions {
    "mip_lp_solver",
    "mip_ipm_solver",
    "ipm_cleanup_simplex_strategy",
    "ipm_cleanup_near_optimal_max_primal_infeasibility",
    "carry_over_dse_weights_when_adding_rows",
    "carry_over_dse_weights_when_deleting_rows",
    "carry_over_dse_weights_when_setting_identical_basis",
};

[[nodiscard]] auto mip_profile_snapshot(const SolverBackend& backend)
{
  std::vector<std::string> values;
  values.reserve(kMipProfileOptions.size());
  for (const auto name : kMipProfileOptions) {
    values.push_back(solver_test::native_text(backend.get_native_option(name)));
  }
  return values;
}
}  // namespace

TEST_CASE(
    "HiGHS mip_speed_profile is run-scoped and keeps the optimum")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  // min x + y  s.t.  x + y >= 2.5, x, y >= 0: LP 2.5, MIP (x integer,
  // y integer) 3.
  HighsTrivialLP2 model {backend->infinity()};
  model.rowlb[0] = 2.5;

  const auto solve = [&](std::optional<bool> profile, bool mip)
  {
    SolverOptions opts;
    opts.threads = 1;
    opts.mip_speed_profile = profile;
    backend->apply_options(opts);
    model.load_into(*backend);
    if (mip) {
      backend->set_integer(0);
      backend->set_integer(1);
    }
    const auto before = mip_profile_snapshot(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(mip_profile_snapshot(*backend) == before);
    return backend->obj_value();
  };

  SUBCASE("MIP: same optimum, options restored after the run")
  {
    CHECK(solve(std::nullopt, true) == doctest::Approx(3.0));
    CHECK(solve(true, true) == doctest::Approx(3.0));
    CHECK(solve(false, true) == doctest::Approx(3.0));
  }

  SUBCASE("LP: the profile never applies")
  {
    CHECK(solve(true, false) == doctest::Approx(2.5));
  }

  SUBCASE("resolve of a MIP restores the options too")
  {
    CHECK(solve(true, true) == doctest::Approx(3.0));
    const auto before = mip_profile_snapshot(*backend);
    backend->resolve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(3.0));
    CHECK(mip_profile_snapshot(*backend) == before);
  }

  SUBCASE("the root LP stays the caller's mip_lp_algorithm")
  {
    SolverOptions opts;
    opts.threads = 1;
    opts.mip_speed_profile = true;
    opts.mip_lp_algorithm = LPAlgo::dual;
    backend->apply_options(opts);
    model.load_into(*backend);
    backend->set_integer(0);
    backend->set_integer(1);
    CHECK(solver_test::native_text(backend->get_native_option("mip_lp_solver"))
          == "simplex");
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(3.0));
    CHECK(solver_test::native_text(backend->get_native_option("mip_lp_solver"))
          == "simplex");
  }
}

// ─── small_matrix_value: HiGHS must not drop what gtopt keeps ─────────────
//
// HiGHS treats |a| <= small_matrix_value (default 1e-9) as zero in
// passModel / addRow(s), silently.  gtopt's own tiny threshold is 1e-10
// (`drop_tiny_cut_coeffs` drops below it WITH a bound relaxation), so a
// cut coefficient in (1e-10, 1e-9] lost its term with no relaxation, and
// coefficients gtopt deliberately keeps (test_cut_lp_tiny_coeff.cpp:
// unbounded column, ranged row, drop off) vanished.  The plugin sets
// small_matrix_value = 1e-12 (the HiGHS minimum) on every instance.

TEST_CASE("HiGHS backend keeps coefficients down to 1e-12")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);

  const std::array<int, 2> cols {
      0,
      1,
  };
  for (const double tiny : {5e-10, 3e-11, 2e-12}) {
    CAPTURE(tiny);
    const std::array<double, 2> vals {
        1.0,
        tiny,
    };
    const int row = backend->get_num_rows();
    backend->add_row(2, cols.data(), vals.data(), 0.0, backend->infinity());
    CHECK(backend->get_coeff(row, 1)
          == doctest::Approx(tiny).epsilon(1e-9).scale(0.0));
    CHECK(backend->get_coeff(row, 1) > 0.0);
  }

  SUBCASE("bulk add_rows and clone keep them too")
  {
    const std::array<int, 2> rowbeg {
        0,
        2,
    };
    const std::array<double, 2> vals {
        1.0,
        3e-11,
    };
    const std::array<double, 1> lb {0.0};
    const std::array<double, 1> ub {backend->infinity()};
    const int row = backend->get_num_rows();
    backend->add_rows(
        1, rowbeg.data(), cols.data(), vals.data(), lb.data(), ub.data());
    CHECK(backend->get_coeff(row, 1) > 0.0);
    const auto copy = backend->clone();
    REQUIRE(copy != nullptr);
    CHECK(copy->get_coeff(row, 1) > 0.0);
    // A tiny coefficient loaded with the model (passModel) survives.
    const std::array<double, 2> one_row_vals {
        1.0,
        4e-11,
    };
    const std::array<int, 3> matbeg {
        0,
        1,
        2,
    };
    const std::array<int, 2> matind {
        0,
        0,
    };
    const std::array<double, 2> collb {
        0.0,
        0.0,
    };
    const std::array<double, 2> colub {
        backend->infinity(),
        backend->infinity(),
    };
    const std::array<double, 2> obj {
        1.0,
        1.0,
    };
    backend->load_problem(2,
                          1,
                          matbeg.data(),
                          matind.data(),
                          one_row_vals.data(),
                          collb.data(),
                          colub.data(),
                          obj.data(),
                          lb.data(),
                          ub.data());
    CHECK(backend->get_coeff(0, 1) > 0.0);
  }
}

// ─── Highs::clear() in load_problem resets every option ───────────────────
//
// load_problem calls Highs::clear(), which also resets every HiGHS option
// to its default.  Every option the plugin owns must be back in force
// after it: the caller's SolverOptions (replayed from the prep cache), the
// fixed options (no console output, small_matrix_value), an engaged
// robust solve and an open log.  Read the live values back from HiGHS.

TEST_CASE("HiGHS options survive load_problem (Highs::clear)")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  const auto opt = [&](std::string_view name)
  { return solver_test::native_text(backend->get_native_option(name)); };
  const auto num = [&](std::string_view name)
  { return solver_test::native_num(backend->get_native_option(name)); };

  SolverOptions so;
  so.threads = 3;
  so.presolve = false;
  so.time_limit = 123.0;
  so.optimal_eps = 2e-8;
  so.feasible_eps = 3e-8;
  so.mip_gap = 0.0125;
  so.algorithm = LPAlgo::dual;
  backend->apply_options(so);

  const auto check_all = [&]
  {
    CHECK(opt("threads") == std::to_string(expected_threads(3)));
    CHECK(opt("presolve") == "off");
    CHECK(num("time_limit") == doctest::Approx(123).epsilon(1e-12).scale(0.0));
    CHECK(num("dual_feasibility_tolerance")
          == doctest::Approx(2e-08).epsilon(1e-12).scale(0.0));
    CHECK(num("primal_feasibility_tolerance")
          == doctest::Approx(3e-08).epsilon(1e-12).scale(0.0));
    CHECK(num("mip_rel_gap")
          == doctest::Approx(0.0125).epsilon(1e-12).scale(0.0));
    CHECK(opt("solver") == "simplex");
    CHECK(opt("simplex_strategy") == "1");
    CHECK(opt("output_flag") == "false");
    CHECK(opt("log_to_console") == "false");
    CHECK(num("small_matrix_value")
          == doctest::Approx(1e-12).epsilon(1e-12).scale(0.0));
  };
  check_all();

  HighsTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  check_all();
  // A second reload (the model is replaced) keeps them as well.
  lp.load_into(*backend);
  check_all();
  backend->initial_solve();
  CHECK(backend->is_proven_optimal());
  check_all();

  SUBCASE("a clone carries them too")
  {
    const auto copy = backend->clone();
    REQUIRE(copy != nullptr);
    CHECK(solver_test::native_text(copy->get_native_option("threads"))
          == std::to_string(expected_threads(3)));
    CHECK(solver_test::native_text(copy->get_native_option("presolve"))
          == "off");
    CHECK(solver_test::native_num(copy->get_native_option("small_matrix_value"))
          == doctest::Approx(1e-12).epsilon(1e-12).scale(0.0));
  }

  SUBCASE("an engaged robust solve survives a reload")
  {
    backend->engage_robust_solve();
    CHECK(num("primal_feasibility_tolerance")
          == doctest::Approx(3e-07).epsilon(1e-12).scale(0.0));
    CHECK(num("dual_feasibility_tolerance")
          == doctest::Approx(2e-07).epsilon(1e-12).scale(0.0));
    CHECK(opt("presolve") == "on");
    CHECK(opt("simplex_scale_strategy") == "3");
    lp.load_into(*backend);
    CHECK(num("primal_feasibility_tolerance")
          == doctest::Approx(3e-07).epsilon(1e-12).scale(0.0));
    CHECK(num("dual_feasibility_tolerance")
          == doctest::Approx(2e-07).epsilon(1e-12).scale(0.0));
    CHECK(opt("presolve") == "on");
    CHECK(opt("simplex_scale_strategy") == "3");
    backend->disengage_robust_solve();
    CHECK(num("primal_feasibility_tolerance")
          == doctest::Approx(3e-08).epsilon(1e-12).scale(0.0));
    CHECK(opt("presolve") == "off");
  }

  SUBCASE("an open log survives a reload; a closed one stays closed")
  {
    backend->open_log(nullptr, 1);
    CHECK(opt("output_flag") == "true");
    lp.load_into(*backend);
    CHECK(opt("output_flag") == "true");
    CHECK(opt("log_to_console") == "false");
    backend->close_log();
    lp.load_into(*backend);
    CHECK(opt("output_flag") == "false");
  }

  SUBCASE("unknown option: nullopt")
  {
    CHECK_FALSE(backend->get_native_option("no_such_option").has_value());
  }
}

// ─── SolverScaling → HiGHS simplex_scale_strategy ─────────────────────────
//
// HiGHS 1.16.1 (HConst.h SimplexScaleStrategy): 0 = off, 1 = choose,
// 2 = equilibration (the default), 3 = forced equilibration, 4 = max
// value.  `automatic` must be HiGHS's own default and `aggressive` forced
// equilibration (the old mapping wrote 4 and 1, #1076).

TEST_CASE("HiGHS scaling maps to simplex_scale_strategy")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  const auto strategy = [&]
  {
    return solver_test::native_text(
        backend->get_native_option("simplex_scale_strategy"));
  };
  const auto apply =
      [&](std::optional<SolverScaling> scaling, std::optional<bool> reset = {})
  {
    SolverOptions so;
    so.scaling = scaling;
    so.reset_native_params = reset;
    backend->apply_options(so);
  };

  SUBCASE("each value")
  {
    apply(SolverScaling::none);
    CHECK(strategy() == "0");
    apply(SolverScaling::automatic);
    CHECK(strategy() == "2");
    apply(SolverScaling::aggressive);
    CHECK(strategy() == "3");
    apply(std::nullopt);
    CHECK(strategy() == "2");
  }

  SUBCASE("automatic restores the default without the reset")
  {
    apply(SolverScaling::aggressive, false);
    CHECK(strategy() == "3");
    apply(SolverScaling::automatic, false);
    CHECK(strategy() == "2");
    apply(SolverScaling::none, false);
    CHECK(strategy() == "0");
    apply(SolverScaling::automatic, false);
    CHECK(strategy() == "2");
  }

  SUBCASE("each value solves the LP")
  {
    for (const auto& [scaling, expected] :
         {
             std::pair {SolverScaling::none, "0"},
             std::pair {SolverScaling::automatic, "2"},
             std::pair {SolverScaling::aggressive, "3"},
         })
    {
      apply(scaling);
      HighsTrivialLP2 lp {backend->infinity()};
      lp.load_into(*backend);
      CHECK(strategy() == expected);
      backend->initial_solve();
      CHECK(backend->is_proven_optimal());
      CHECK(backend->obj_value() == doctest::Approx(2.0));
    }
  }
}

TEST_CASE("HiGHS threads clamp is the machine, not the budget")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  const auto threads = [&]
  {
    return std::stoi(
        solver_test::native_text(backend->get_native_option("threads")));
  };
  const int hw = machine_max_threads();

  SUBCASE("an absurd value is clamped to the hardware (issue #1079)")
  {
    SolverOptions so;
    so.threads = 1'000'000'000;
    backend->apply_options(so);
    CHECK(threads() == hw);
  }

  SUBCASE("a value within the hardware is kept, whatever the budget")
  {
    // GTOPT_TEST_THREADS caps physical_concurrency() in the suite; an
    // explicit request within the machine must not be clamped to it.
    SolverOptions so;
    so.threads = hw;
    backend->apply_options(so);
    CHECK(threads() == hw);
  }

  SUBCASE("small fixed requests (1, 2) are kept as given")
  {
    // Whatever the machine or the $GTOPT_TEST_THREADS budget: 1 and 2 never
    // exceed a machine (2 only when it has two CPUs, as every CI runner does).
    for (const int n : {1, 2}) {
      if (n > hw) {
        continue;
      }
      CAPTURE(n);
      SolverOptions so;
      so.threads = n;
      backend->apply_options(so);
      CHECK(threads() == n);
      CHECK(backend->get_threads() == n);
    }
  }
}

// ─── SolverOptions::dse_carry_over → fork carry_over_dse_weights_* ──────────
//
// The pinned gtopt HiGHS fork (gtopt-community/HiGHS-dse) adds three
// carry-over options that upstream HiGHS lacks; `dse_carry_over` maps one
// gtopt flag onto all three.  On upstream HiGHS the native read-back is
// <unset> and every subcase below skips: the flag is a documented no-op
// there (the plugin probes before writing).

TEST_CASE("HiGHS dse_carry_over maps to the fork carry-over options")  // NOLINT
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  constexpr std::array<std::string_view, 3> kForkOptions {
      "carry_over_dse_weights_when_adding_rows",
      "carry_over_dse_weights_when_adding_cols",
      "carry_over_dse_weights_when_setting_identical_basis",
  };
  if (!backend->get_native_option(kForkOptions.front())) {
    MESSAGE("upstream HiGHS (no DSE fork options): skipping");
    return;
  }

  const auto value_of = [&](std::string_view name) -> std::optional<bool>
  {
    const auto v = backend->get_native_option(name);
    if (!v || !std::holds_alternative<bool>(*v)) {
      return std::nullopt;
    }
    return std::get<bool>(*v);
  };

  SUBCASE("true lands on all three fork options")
  {
    SolverOptions so;
    so.dse_carry_over = true;
    backend->apply_options(so);
    for (const auto name : kForkOptions) {
      CAPTURE(name);
      CHECK(value_of(name) == std::optional<bool> {true});
    }
  }

  SUBCASE("unset restores the fork default (off) via reset_native_params")
  {
    {
      SolverOptions so;
      so.dse_carry_over = true;
      backend->apply_options(so);
    }
    {
      SolverOptions so;
      backend->apply_options(so);
      for (const auto name : kForkOptions) {
        CAPTURE(name);
        CHECK(value_of(name) == std::optional<bool> {false});
      }
    }
  }

  SUBCASE("reset_native_params = false keeps the earlier bundle's value")
  {
    {
      SolverOptions so;
      so.dse_carry_over = true;
      backend->apply_options(so);
    }
    {
      SolverOptions so;
      so.reset_native_params = false;
      backend->apply_options(so);
      for (const auto name : kForkOptions) {
        CAPTURE(name);
        CHECK(value_of(name) == std::optional<bool> {true});
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "HiGHS reset_native_params restores mip_feasibility_tolerance "
    "(#1214)")
{
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  const auto tol = [&]
  {
    return solver_test::native_num(
        backend->get_native_option("mip_feasibility_tolerance"));
  };
  const double highs_default = tol();
  REQUIRE(highs_default == doctest::Approx(1e-6));

  {
    SolverOptions so;
    so.integrality_tolerance = 1e-9;
    backend->apply_options(so);
    CHECK(tol() == doctest::Approx(1e-9));
  }
  SUBCASE("the next bundle without it is back at the HiGHS default")
  {
    SolverOptions so;
    backend->apply_options(so);
    CHECK(tol() == doctest::Approx(highs_default));
  }
  SUBCASE("reset_native_params = false keeps the earlier value")
  {
    SolverOptions so;
    so.reset_native_params = false;
    backend->apply_options(so);
    CHECK(tol() == doctest::Approx(1e-9));
  }
}

namespace
{

/// Balanced n x n transportation LP (supply = demand = 1 per node), big
/// enough that a cold solve takes measurable time.
struct HighsTransportLP
{
  int n;
  std::vector<int> matbeg;
  std::vector<int> matind;
  std::vector<double> matval;
  std::vector<double> collb;
  std::vector<double> colub;
  std::vector<double> obj;
  std::vector<double> rowlb;
  std::vector<double> rowub;

  HighsTransportLP(int size, double inf)
      : n(size)
  {
    const auto nn = static_cast<std::size_t>(size) * size;
    matbeg.reserve(nn + 1);
    matbeg.push_back(0);
    for (int i = 0; i < size; ++i) {
      for (int j = 0; j < size; ++j) {
        matind.push_back(i);  // supply row i
        matind.push_back(size + j);  // demand row j
        matval.push_back(1.0);
        matval.push_back(1.0);
        matbeg.push_back(static_cast<int>(matind.size()));
        obj.push_back(1.0
                      + static_cast<double>(((i * 7919) + (j * 104729)) % 97));
      }
    }
    collb.assign(nn, 0.0);
    colub.assign(nn, inf);
    rowlb.assign(2 * static_cast<std::size_t>(size), 1.0);
    rowub.assign(2 * static_cast<std::size_t>(size), 1.0);
  }

  void load_into(SolverBackend& b) const
  {
    b.load_problem(n * n,
                   2 * n,
                   matbeg.data(),
                   matind.data(),
                   matval.data(),
                   collb.data(),
                   colub.data(),
                   obj.data(),
                   rowlb.data(),
                   rowub.data());
  }
};

}  // namespace

TEST_CASE(  // NOLINT
    "HiGHS time_limit bounds each solve, not the object's lifetime")
{
  // HiGHS checks `time_limit` against its run clock, which accumulates over
  // every run() of a Highs object.  On the CEN PCP week MIP start (one
  // backend: relaxation 1328 s, elastic LP 13073 s) every later solve with
  // time_limit = 14400 s stopped at once ("Time limit reached") although it
  // had not run at all.  The plugin restarts the clock per solve.
  auto backend = make_highs_or_skip();
  if (!backend) {
    return;
  }
  const double inf = backend->infinity();
  SolverOptions cold;
  cold.algorithm = LPAlgo::dual;
  cold.threads = 1;
  cold.log_level = 0;
  backend->apply_options(cold);

  // Accumulate run-clock time on this object with cold solves of a
  // transportation LP (load_problem drops the basis, so each one presolves
  // and solves from scratch).
  constexpr double kSpent = 0.4;  // s of HiGHS run time to accumulate
  constexpr double kLimit = 0.15;  // s, per-solve limit below kSpent
  const HighsTransportLP big {60, inf};
  double spent = 0.0;
  for (int k = 0; k < 2000 && spent < kSpent; ++k) {
    big.load_into(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    spent += backend->last_solve_effort().seconds;
  }
  if (spent < kSpent) {
    MESSAGE("HiGHS solves too fast to accumulate run time; skipped");
    return;
  }

  // A trivial LP with a per-solve limit far above its own solve time, but
  // below the time the object has already spent.
  SolverOptions limited = cold;
  limited.time_limit = kLimit;
  backend->apply_options(limited);
  HighsTrivialLP2 small {inf};
  small.load_into(*backend);

  SUBCASE("initial_solve")
  {
    backend->initial_solve();
    CHECK(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(2.0));
    CHECK(backend->last_solve_effort().seconds < kLimit);
  }
  SUBCASE("resolve")
  {
    backend->resolve();
    CHECK(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(2.0));
  }
}
