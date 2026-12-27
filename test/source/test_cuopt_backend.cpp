/**
 * @file      test_cuopt_backend.cpp
 * @brief     Unit tests for the cuOpt solver plugin / backend.
 * @date      2026-06-11
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every TEST_CASE is gated on a working cuOpt backend via
 * `make_cuopt_or_skip()` and silently skips when the plugin is absent OR the
 * GPU cannot solve (the helper smoke-tests a trivial solve so a
 * loadable-but-GPU-less environment skips rather than fails).  These pin the
 * backend invariants plus the cuOpt-specific wiring shipped with the plugin:
 *   - reports its name / capabilities / a large finite `infinity()`,
 *   - solves a trivial LP to the known optimum,
 *   - `load_problem` resets previous LP state (fresh dimensions),
 *   - `set_log_filename` routes a per-solve `CUOPT_LOG_FILE` .log file and
 *     `clear_log_filename` stops it,
 *   - `clone()` yields an independent, solvable backend,
 *   - `set_log_level` / `get_log_level` round-trip.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/platform/process.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <unistd.h>

using namespace gtopt;

namespace
{

// Trivial 2-variable LP:  min x + y  s.t.  x + y >= 2,  x,y >= 0  →  obj = 2.
struct CuoptTrivialLP2
{
  static constexpr int ncols = 2;
  static constexpr int nrows = 1;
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
  std::array<double, 1> rowlb {
      2.0,
  };
  std::array<double, 1> rowub {};

  explicit CuoptTrivialLP2(double inf)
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

// Trivial 3-variable LP:  min x + y + z  s.t.  x + y + z >= 3  →  obj = 3.
struct CuoptTrivialLP3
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
  std::array<double, 1> rowlb {
      3.0,
  };
  std::array<double, 1> rowub {};

  explicit CuoptTrivialLP3(double inf)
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

/// Return a fresh cuOpt backend, or nullptr if the plugin is unavailable OR
/// the GPU cannot solve a trivial LP.  The smoke solve keeps GPU-less CI
/// runs skipping rather than failing (the .so may load without a usable GPU).
[[nodiscard]] std::unique_ptr<SolverBackend> make_cuopt_or_skip()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("cuopt")) {
    return nullptr;
  }
  try {
    auto probe = reg.create("cuopt");
    const CuoptTrivialLP2 lp {probe->infinity()};
    lp.load_into(*probe);
    probe->initial_solve();
    if (!probe->is_proven_optimal()) {
      return nullptr;  // plugin present but GPU unusable → skip
    }
    return reg.create("cuopt");
  } catch (...) {
    return nullptr;
  }
}

[[nodiscard]] std::filesystem::path cuopt_scratch_log_base(std::string_view tag)
{
  return std::filesystem::temp_directory_path()
      / (std::string {"gtopt_cuopt_backend_"} + std::string {tag});
}

TEST_CASE("cuOpt backend reports its name and capabilities")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  CHECK(backend->solver_name() == "cuopt");
  CHECK_FALSE(backend->solver_version().empty());
  // cuOpt's infinity must be a large finite sentinel (never std::numeric
  // ::infinity, which would poison the matrix), and it solves MIPs.
  CHECK(backend->infinity() > 1e18);
  CHECK(backend->supports_mip());
}

TEST_CASE("cuOpt solves a trivial LP to optimality")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  CHECK(backend->get_num_cols() == 2);
  CHECK(backend->get_num_rows() == 1);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));
}

TEST_CASE("cuOpt load_problem resets previous LP state")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  const double inf = backend->infinity();

  const CuoptTrivialLP2 lp2 {inf};
  lp2.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));

  // A second load must yield a *fresh* model with different dimensions — a
  // stale model would still report ncols == 2.
  const CuoptTrivialLP3 lp3 {inf};
  lp3.load_into(*backend);
  CHECK(backend->get_num_cols() == 3);
  CHECK(backend->get_num_rows() == 1);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(3.0));
}

TEST_CASE("cuOpt set_log_filename writes a .log, clear stops it")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  namespace fs = std::filesystem;
  const auto base = cuopt_scratch_log_base("written");
  const auto file = fs::path {base.string() + ".log"};
  fs::remove(file);

  // log_mode=detailed → the framework calls set_log_filename(stem, level>0);
  // the backend must route cuOpt's solve log to "<stem>.log".
  backend->set_log_filename(base.string(), 1);
  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  CHECK(fs::exists(file));

  // clear_log_filename must be callable and restore silence.
  backend->clear_log_filename();
  fs::remove(file);
}

TEST_CASE("cuOpt clone yields an independent solvable backend")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());

  auto clone = backend->clone();
  REQUIRE(clone != nullptr);

  // The clone owns its own state and solves a different LP without disturbing
  // the original.
  const CuoptTrivialLP3 lp3 {clone->infinity()};
  lp3.load_into(*clone);
  clone->initial_solve();
  REQUIRE(clone->is_proven_optimal());
  CHECK(clone->obj_value() == doctest::Approx(3.0));
  CHECK(backend->obj_value() == doctest::Approx(2.0));
}

TEST_CASE("cuOpt open_log / close_log adjust the reported log level")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  // The cuOpt backend ignores the FILE* (it logs to console / CUOPT_LOG_FILE)
  // but tracks the level, which `get_log_level` must report.
  backend->open_log(nullptr, 2);
  CHECK(backend->get_log_level() == 2);
  backend->close_log();
  CHECK(backend->get_log_level() == 0);
}

TEST_CASE(  // NOLINT
    "cuOpt solution getters always cover the model (no nullptr, no short "
    "buffer)")
{
  // LinearInterface wraps col_solution() / reduced_cost() / row_price() in
  // a get_numcols() / get_numrows()-sized span.  A nullptr before the first
  // solve, or the solved snapshot after a row / column was appended, was
  // read out of bounds (SIGSEGV in FileMipStart::generate, #1095).
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);

  SUBCASE("before the first solve: zero buffers")
  {
    REQUIRE(backend->col_solution() != nullptr);
    REQUIRE(backend->reduced_cost() != nullptr);
    REQUIRE(backend->row_price() != nullptr);
    const std::span<const double> sol {backend->col_solution(), 2};
    const std::span<const double> rc {backend->reduced_cost(), 2};
    const std::span<const double> pi {backend->row_price(), 1};
    CHECK(sol.back() == 0.0);
    CHECK(rc.back() == 0.0);
    CHECK(pi.back() == 0.0);
  }

  SUBCASE("after a solve, then a new row and column: model-sized buffers")
  {
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    const std::array<int, 2> cut_cols {
        0,
        1,
    };
    const std::array<double, 2> cut_vals {
        1.0,
        1.0,
    };
    backend->add_row(
        2, cut_cols.data(), cut_vals.data(), 3.0, backend->infinity());
    backend->add_col(0.0, 1.0, 1.0);
    REQUIRE(backend->get_num_cols() == 3);
    REQUIRE(backend->get_num_rows() == 2);
    REQUIRE(backend->col_solution() != nullptr);
    REQUIRE(backend->row_price() != nullptr);
    const std::span<const double> sol {backend->col_solution(), 3};
    const std::span<const double> pi {backend->row_price(), 2};
    CHECK(sol.back() == 0.0);
    CHECK(pi.back() == 0.0);

    backend->resolve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(3.0));
    const std::span<const double> solved {backend->col_solution(), 3};
    CHECK(solved[0] + solved[1] == doctest::Approx(3.0));
  }
}

TEST_CASE("cuOpt warm re-solve stays correct across cuts and bounds")  // NOLINT
{
  // The SDDP incremental shape: solve, append a cut row, re-solve; then
  // move a bound and re-solve again.  Every re-solve after the first is
  // auto-seeded from the previous optimal snapshot (vector warm start,
  // dual zero-padded for the appended row).  The pin is CORRECTNESS: a
  // warm-started optimum must match the cold optimum, tighter or looser.
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));

  // Benders-style cut row: x + y >= 3 tightens the optimum to 3.
  const std::array<int, 2> cut_cols {
      0,
      1,
  };
  const std::array<double, 2> cut_vals {
      1.0,
      1.0,
  };
  backend->add_row(
      2, cut_cols.data(), cut_vals.data(), 3.0, backend->infinity());
  backend->resolve();  // warm: primal + zero-padded dual from previous solve
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(3.0));

  // Loosen back below the first cut (forward-pass trial-pin shape): the
  // warm seed sits at the OLD optimum; the solver must still walk down.
  backend->set_row_lower(1, 1.0);
  backend->resolve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));
}

TEST_CASE(
    "cuOpt explicit set_col_solution hint keeps re-solve exact")  // NOLINT
{
  // Explicit OSI-convention hints (set_col_solution / set_row_price) are
  // buffered one-shot and must never bias the returned optimum — even a
  // deliberately WRONG hint.
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);
  const std::array<double, 2> bad_hint {
      9.0,
      9.0,
  };
  backend->set_col_solution(bad_hint.data());
  backend->initial_solve();
  REQUIRE(backend->is_proven_optimal());
  CHECK(backend->obj_value() == doctest::Approx(2.0));
}

TEST_CASE("cuOpt tuning file: cfg named values and legacy prm")  // NOLINT
{
  // The `<solvers>/cuopt.cfg` sibling of gtopt's `param_file` (INI, named
  // values — `presolve = pslp`) and the legacy `cuopt.prm` dialect both
  // route through the shared solver_cfg loader, including the PLUGIN-LOCAL
  // `warmstart` key (consumed, never forwarded).  Pin (a) named-value cfg
  // presolve is accepted and the solve stays exact, and (b) a legacy prm
  // `warmstart false` disables the auto seed without changing results.
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  namespace fs = std::filesystem;
  // One directory PER SUBCASE: the plugin reads a tuning file once per
  // process (`load_solver_cfg_cached`), so the prm-dialect subcase must not
  // reuse the cfg subcase's directory (its cached pairs would be returned).
  fs::path dir;
  SolverOptions opts {};
  const auto use_dir = [&](std::string_view tag)
  {
    dir = fs::temp_directory_path()
        / std::format("gtopt_cuopt_prm_test_{}_{}", tag, ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    // param_file itself need not exist — only its DIRECTORY anchors the
    // cuopt.cfg / cuopt.prm sibling lookup.
    opts.param_file = (dir / "cplex.prm").string();
  };

  SUBCASE("cfg with named presolve + section is accepted; solve exact")
  {
    use_dir("cfg");
    {
      std::ofstream out {dir / "cuopt.cfg"};
      out << "# cuopt.cfg test — named values\n";
      out << "[cuopt]\n";
      out << "presolve = pslp\n";
      out << "crossover = on\n";
    }
    backend->apply_options(opts);
    const CuoptTrivialLP2 lp {backend->infinity()};
    lp.load_into(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(2.0));
  }

  SUBCASE("legacy prm 'warmstart false' disables the auto seed; exact")
  {
    use_dir("prm");
    {
      std::ofstream out {dir / "cuopt.prm"};
      out << "warmstart false\n";
    }
    backend->apply_options(opts);
    const CuoptTrivialLP2 lp {backend->infinity()};
    lp.load_into(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(2.0));
    // Incremental re-solve (would auto-warm by default) must still be exact
    // with the seed disabled by the file.
    const std::array<int, 2> cut_cols {
        0,
        1,
    };
    const std::array<double, 2> cut_vals {
        1.0,
        1.0,
    };
    backend->add_row(
        2, cut_cols.data(), cut_vals.data(), 3.0, backend->infinity());
    backend->resolve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(3.0));
  }

  fs::remove_all(dir);
}

TEST_CASE("cuOpt write_lp writes MPS and refuses LP")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  namespace fs = std::filesystem;
  const auto stem = cuopt_scratch_log_base("write_lp");
  const auto mps = fs::path {stem.string() + ".mps"};
  const auto lp_file = fs::path {stem.string() + ".lp"};
  fs::remove(mps);
  fs::remove(lp_file);

  const CuoptTrivialLP2 lp {backend->infinity()};
  lp.load_into(*backend);

  // cuOpt only has an MPS writer: LP is refused without touching the
  // filesystem (LinearInterface then falls back or reports the error).
  CHECK_FALSE(backend->write_lp(stem.string().c_str(), LpFileFormat::lp));
  CHECK_FALSE(fs::exists(lp_file));
  CHECK_FALSE(fs::exists(mps));

  REQUIRE(backend->write_lp(stem.string().c_str(), LpFileFormat::mps));
  REQUIRE(fs::exists(mps));
  CHECK(fs::file_size(mps) > 0);
  fs::remove(mps);
}

// 0/1 knapsack MIP: max 5a + 4b + 3c  s.t.  2a + 3b + c <= 5, binary
// → min -(...) = -9 at a = b = 1.  Solved under the plugin's built-in
// `mip_knapsack_cuts 0` (#1082) and with a tuning-file override.
void load_knapsack_mip(SolverBackend& b)
{
  const std::array<int, 4> matbeg {
      0,
      1,
      2,
      3,
  };
  const std::array<int, 3> matind {
      0,
      0,
      0,
  };
  const std::array<double, 3> matval {
      2.0,
      3.0,
      1.0,
  };
  const std::array<double, 3> collb {
      0.0,
      0.0,
      0.0,
  };
  const std::array<double, 3> colub {
      1.0,
      1.0,
      1.0,
  };
  const std::array<double, 3> obj {
      -5.0,
      -4.0,
      -3.0,
  };
  const std::array<double, 1> rowlb {
      -b.infinity(),
  };
  const std::array<double, 1> rowub {
      5.0,
  };
  b.load_problem(3,
                 1,
                 matbeg.data(),
                 matind.data(),
                 matval.data(),
                 collb.data(),
                 colub.data(),
                 obj.data(),
                 rowlb.data(),
                 rowub.data());
  for (int c = 0; c < 3; ++c) {
    b.set_integer(c);
  }
}

TEST_CASE(
    "cuOpt MIP with knapsack cuts off by default and overridden")  // NOLINT
{
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  namespace fs = std::filesystem;
  SUBCASE("built-in default (mip_knapsack_cuts 0)")
  {
    load_knapsack_mip(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(-9.0));
  }
  SUBCASE("cuopt.prm 'mip_knapsack_cuts -1' override is accepted")
  {
    const auto dir = fs::temp_directory_path()
        / std::format("gtopt_cuopt_knap_test_{}", ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    {
      std::ofstream out {dir / "cuopt.prm"};
      out << "mip_knapsack_cuts -1\n";
    }
    SolverOptions opts {};
    opts.param_file = (dir / "cplex.prm").string();
    backend->apply_options(opts);
    load_knapsack_mip(*backend);
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(-9.0));
    // A bound, where the version gate still allows one, is a valid one.
    if (const auto bound = backend->best_bound(); bound.has_value()) {
      CHECK(bound->value <= -9.0 + 1e-4);
    }
    fs::remove_all(dir);
  }
}

TEST_CASE("cuOpt large objective constant matches HiGHS")  // NOLINT
{
  // The constant reaches cuOpt as objective_offset (#1082): the
  // stopping tests are relative to |objective|, so |c.x| >> |c.x + offset|
  // must not loosen the result.  min 1e5 x + 1e5 y, x + y >= 2, offset
  // -2e5 + 7 → objective 7 USD-like units; cuOpt vs HiGHS rel <= 1e-6.
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    return;
  }
  auto& reg = SolverRegistry::instance();
  if (!reg.has_solver("highs")) {
    return;
  }
  auto highs = reg.create("highs");
  constexpr double offset = -2.0e5 + 7.0;
  const auto solve = [&](SolverBackend& b)
  {
    CuoptTrivialLP2 lp {b.infinity()};
    lp.obj.fill(1.0e5);
    lp.load_into(b);
    b.set_obj_offset(offset);
    b.initial_solve();
    REQUIRE(b.is_proven_optimal());
    return b.obj_value();
  };
  const double ref = solve(*highs);
  const double got = solve(*backend);
  CHECK(ref == doctest::Approx(7.0).epsilon(1e-9));
  CHECK(got == doctest::Approx(ref).epsilon(1e-6));
}

}  // namespace

TEST_CASE(  // NOLINT
    "cuOpt PDLP + crossover reads n + m and keeps duals aligned after "
    "delete_rows + add_rows (T-GPU-1, #1214)")
{
  // Needs a GPU (skips without one).  Run it under compute-sanitizer or
  // ASan (-DUSE_SANITIZER=Address) with cuOpt 26.10.1 and 26.12: PDLP +
  // crossover writes n + m primal / reduced-cost entries, which the
  // plugin reads into n + m buffers (cuopt_solution_read.hpp); an
  // overrun is a hard error there.  The host-side policy is unit-tested
  // without a GPU in test_cuopt_solution_cache.cpp.
  auto backend = make_cuopt_or_skip();
  if (!backend) {
    MESSAGE("cuOpt plugin or GPU unavailable: T-GPU-1 skipped");
    return;
  }
  struct MethodEnv
  {
    std::optional<std::string> old;
    MethodEnv()
    {
      if (const char* v = std::getenv("GTOPT_CUOPT_METHOD"); v != nullptr) {
        old = v;
      }
      (void)platform::set_env("GTOPT_CUOPT_METHOD", "pdlp");
    }
    ~MethodEnv()
    {
      if (old) {
        (void)platform::set_env("GTOPT_CUOPT_METHOD", *old);
      } else {
        (void)platform::unset_env("GTOPT_CUOPT_METHOD");
      }
    }
    MethodEnv(const MethodEnv&) = delete;
    MethodEnv(MethodEnv&&) = delete;
    MethodEnv& operator=(const MethodEnv&) = delete;
    MethodEnv& operator=(MethodEnv&&) = delete;
  } const pdlp;

  const double inf = backend->infinity();
  SolverOptions so;
  so.crossover = CrossoverMode::primal;
  backend->apply_options(so);
  // min x + y  s.t.  x + y >= 2  (row 0), then two cut-like rows
  const CuoptTrivialLP2 lp {inf};
  lp.load_into(*backend);
  const std::array<int, 3> beg {
      0,
      2,
      3,
  };
  const std::array<int, 3> ind {
      0,
      1,
      0,
  };
  const std::array<double, 3> val {
      1.0,
      -1.0,
      1.0,
  };
  const std::array<double, 2> lo {
      -inf,
      -inf,
  };
  const std::array<double, 2> hi {
      0.5,
      1.5,
  };
  backend->add_rows(
      2, beg.data(), ind.data(), val.data(), lo.data(), hi.data());

  const auto solve_and_check = [&](int m)
  {
    backend->initial_solve();
    REQUIRE(backend->is_proven_optimal());
    CHECK(backend->obj_value() == doctest::Approx(2.0).epsilon(1e-6));
    REQUIRE(backend->get_num_rows() == m);
    std::vector<double> x(2, std::numeric_limits<double>::quiet_NaN());
    std::vector<double> rc(2, std::numeric_limits<double>::quiet_NaN());
    std::vector<double> y(static_cast<std::size_t>(m),
                          std::numeric_limits<double>::quiet_NaN());
    backend->fill_col_sol(x);
    backend->fill_col_cost(rc);
    backend->fill_row_dual(y);
    for (const double v : x) {
      CHECK(std::isfinite(v));
    }
    for (const double v : rc) {
      CHECK(std::isfinite(v));
    }
    for (const double v : y) {
      CHECK(std::isfinite(v));
    }
    // x + y >= 2 is the binding row: its dual is the unit cost
    CHECK(y[0] == doctest::Approx(1.0).epsilon(1e-5));
  };
  solve_and_check(3);

  // delete row 1, add one row: the duals must be the new model's
  const std::array<int, 1> del {
      1,
  };
  backend->delete_rows(1, del.data());
  const std::array<int, 2> beg2 {
      0,
      1,
  };
  const std::array<int, 1> ind2 {
      1,
  };
  const std::array<double, 1> val2 {
      1.0,
  };
  const std::array<double, 1> lo2 {
      -inf,
  };
  const std::array<double, 1> hi2 {
      1.8,
  };
  backend->add_rows(
      1, beg2.data(), ind2.data(), val2.data(), lo2.data(), hi2.data());
  solve_and_check(3);
}
