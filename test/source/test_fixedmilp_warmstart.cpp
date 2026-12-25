// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_fixedmilp_warmstart.cpp
 * @brief     CPLEX-only: the MIP->dual fixed pass method
 *            (`mip_polish_algorithm`): warm primal simplex off the
 *            incumbent basis, or cold barrier + crossover.
 * @date      2026-06-07
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <unistd.h>

using namespace gtopt;

namespace test_fixedmilp_warmstart_ns
{
// Anonymous namespace for internal linkage; the uniquely-named parent keeps
// these helpers from colliding with other test files under unity builds.
namespace
{

std::filesystem::path make_tmp_dir()
{
  const char* tmp = std::getenv("TMPDIR");
  std::filesystem::path base = (tmp != nullptr && *tmp != '\0')
      ? std::filesystem::path {tmp}
      : std::filesystem::path {std::getenv("HOME")} / "tmp";  // NOLINT
  const auto dir = base
      / std::format("gtopt-fixedmilp-warm-{}",
                    static_cast<std::uintptr_t>(::getpid()));
  std::filesystem::create_directories(dir / "solvers");
  return dir;
}

std::string slurp(const std::filesystem::path& p)
{
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// RAII redirect of fd 1 (stdout) and fd 2 (stderr) into a file.
///
/// The destructor flushes and restores both descriptors, so an exception
/// (or a failing REQUIRE) between redirect and restore can never leave the
/// test binary writing its doctest summary into the capture file.
class StdFdRedirect
{
public:
  explicit StdFdRedirect(const std::string& path)
  {
    (void)std::fflush(stdout);
    (void)std::fflush(stderr);
    // NOLINTNEXTLINE(android-cloexec-fopen,cppcoreguidelines-owning-memory)
    FILE* redir = std::fopen(path.c_str(), "w");
    if (redir == nullptr) {
      return;  // active() stays false; nothing redirected
    }
    m_saved_out_ = ::dup(1);  // NOLINT(android-cloexec-dup)
    m_saved_err_ = ::dup(2);  // NOLINT(android-cloexec-dup)
    (void)::dup2(::fileno(redir), 1);
    (void)::dup2(::fileno(redir), 2);
    (void)std::fclose(redir);  // NOLINT(cppcoreguidelines-owning-memory)
  }

  ~StdFdRedirect() { restore(); }

  StdFdRedirect(const StdFdRedirect&) = delete;
  StdFdRedirect& operator=(const StdFdRedirect&) = delete;
  StdFdRedirect(StdFdRedirect&&) = delete;
  StdFdRedirect& operator=(StdFdRedirect&&) = delete;

  [[nodiscard]] bool active() const noexcept { return m_saved_out_ >= 0; }

  /// Flush and restore the original descriptors (idempotent).
  void restore() noexcept
  {
    (void)std::fflush(stdout);
    (void)std::fflush(stderr);
    if (m_saved_out_ >= 0) {
      (void)::dup2(m_saved_out_, 1);
      (void)::close(m_saved_out_);
      m_saved_out_ = -1;
    }
    if (m_saved_err_ >= 0) {
      (void)::dup2(m_saved_err_, 2);
      (void)::close(m_saved_err_);
      m_saved_err_ = -1;
    }
  }

private:
  int m_saved_out_ {-1};
  int m_saved_err_ {-1};
};

/// A transport-style MILP large enough that a COLD solve of the fixed LP
/// logs a Barrier / Crossover / second presolve, but a warm primal pass off
/// the incumbent basis does not.  S supply nodes -> D demand nodes; each
/// arc is a continuous flow x_sd >= 0, gated by a binary y_sd in {0,1}
/// (open/closed) and a per-source open-count constraint.
struct TransportMilp
{
  static constexpr int S = 12;
  static constexpr int D = 20;
  static constexpr std::size_t at(int s, int d)
  {
    return (static_cast<std::size_t>(s) * D) + static_cast<std::size_t>(d);
  }
  std::vector<ColIndex> x;
  std::vector<ColIndex> y;
  std::vector<RowIndex> demand_row;
};

TransportMilp build_transport_milp(LinearInterface& lp)
{
  constexpr int S = TransportMilp::S;
  constexpr int D = TransportMilp::D;
  const auto at = TransportMilp::at;
  TransportMilp tm;
  auto& x = tm.x;
  auto& y = tm.y;
  auto& demand_row = tm.demand_row;
  // Flow vars x_sd (continuous) and gate vars y_sd (binary).
  x.resize(static_cast<std::size_t>(S) * static_cast<std::size_t>(D));
  y.resize(static_cast<std::size_t>(S) * static_cast<std::size_t>(D));
  for (int s = 0; s < S; ++s) {
    for (int d = 0; d < D; ++d) {
      const double cost = 1.0 + static_cast<double>(((s * 7) + (d * 3)) % 11);
      x[at(s, d)] =
          lp.add_col(SparseCol {.lowb = 0.0, .uppb = 100.0, .cost = cost});
      y[at(s, d)] =
          lp.add_col(SparseCol {.lowb = 0.0, .uppb = 1.0, .cost = 0.5});
      lp.set_integer(y[at(s, d)]);
    }
  }

  // Demand: sum_s x_sd >= demand_d   (must serve each demand)
  demand_row.resize(static_cast<std::size_t>(D));
  for (int d = 0; d < D; ++d) {
    SparseRow row;
    for (int s = 0; s < S; ++s) {
      row[x[at(s, d)]] = 1.0;
    }
    const double demand = 5.0 + static_cast<double>(d % 4);
    row.greater_equal(demand);
    demand_row[static_cast<std::size_t>(d)] = lp.add_row(row);
  }

  // Supply cap: sum_d x_sd <= cap_s
  for (int s = 0; s < S; ++s) {
    SparseRow row;
    for (int d = 0; d < D; ++d) {
      row[x[at(s, d)]] = 1.0;
    }
    row.less_equal(40.0);
    (void)lp.add_row(row);
  }

  // Gating: x_sd <= 100 * y_sd  ->  x_sd - 100 y_sd <= 0
  for (int s = 0; s < S; ++s) {
    for (int d = 0; d < D; ++d) {
      SparseRow row;
      row[x[at(s, d)]] = 1.0;
      row[y[at(s, d)]] = -100.0;
      row.less_equal(0.0);
      (void)lp.add_row(row);
    }
  }

  // Per-source fan-out cap: sum_d y_sd <= 8 (forces the MIP to branch).
  for (int s = 0; s < S; ++s) {
    SparseRow row;
    for (int d = 0; d < D; ++d) {
      row[y[at(s, d)]] = 1.0;
    }
    row.less_equal(8.0);
    (void)lp.add_row(row);
  }
  return tm;
}

}  // namespace

}  // namespace test_fixedmilp_warmstart_ns

TEST_CASE("fix_mip_and_resolve_duals warm-starts on CPLEX")  // NOLINT
{
  using namespace test_fixedmilp_warmstart_ns;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.supports_mip("cplex")) {
    MESSAGE("CPLEX MIP backend not available — skipping warm-start test");
    return;
  }

  const auto dir = make_tmp_dir();
  const auto prm = dir / "solvers" / "cplex.prm";
  const auto prm_fixed = dir / "solvers" / "cplex_warmstart.prm";
  const auto logbase = dir / "cplex";  // backend appends ".log"

  {
    std::ofstream f(prm);
    f << "CPLEX Parameter File Version 22.1.1\n";
    f << "CPXPARAM_LPMethod 4\n";  // barrier for the cold MIP-root path
  }
  {
    std::ofstream f(prm_fixed);
    f << "CPLEX Parameter File Version 22.1.1\n";
    f << "CPXPARAM_LPMethod 1\n";  // primal simplex
    f << "CPXPARAM_Advance 1\n";  // use the incumbent's advanced basis
    f << "CPXPARAM_ScreenOutput 1\n";  // emit the fixed-pass algorithm
  }

  // Transport MILP fixture (see `TransportMilp`).
  LinearInterface lp("cplex");
  const auto tm = build_transport_milp(lp);
  const auto& x = tm.x;
  const auto& demand_row = tm.demand_row;
  constexpr int S = TransportMilp::S;
  constexpr int D = TransportMilp::D;
  const auto at = TransportMilp::at;

  lp.set_log_file(logbase.string());

  SolverOptions opts;
  opts.param_file = prm.string();
  opts.log_mode = SolverLogMode::detailed;
  opts.log_level = 1;
  // Explicit warm path (`mip_polish_algorithm`; unset picks it too on a
  // model this small, see the test below).
  opts.mip_polish_algorithm = LPAlgo::primal;

  auto solved = lp.initial_solve(opts);
  REQUIRE(solved.has_value());
  REQUIRE(lp.is_optimal());
  REQUIRE(lp.has_integer_cols());

  const double mip_obj = lp.get_obj_value();
  const auto mip_sol = lp.get_col_sol();

  // Capture the fixed-pass CPLEX screen output (the fixed prm sets
  // CPXPARAM_ScreenOutput 1) by redirecting BOTH stdout (fd 1, where CPLEX
  // routes its screen channel) and stderr (fd 2) into one file.
  const auto fixed_capture = (dir / "fixed_screen.txt").string();
  // RAII: restored on every path, including an exception thrown by the
  // fixed pass (otherwise the doctest summary would land in the file).
  auto fix = [&]
  {
    StdFdRedirect redirect {fixed_capture};
    REQUIRE(redirect.active());
    return lp.fix_integers_and_resolve(opts);
  }();

  REQUIRE(fix.has_value());
  CHECK(fix->fixed_columns == S * D);
  REQUIRE(fix->status.has_value());
  CHECK(fix->status.value_or(-1) == 0);
  REQUIRE(lp.is_optimal());

  // Primal unchanged; duals now well-defined.
  CHECK(lp.get_obj_value() == doctest::Approx(mip_obj).epsilon(1e-6));
  {
    const auto sol = lp.get_col_sol();
    for (int s = 0; s < S; ++s) {
      for (int d = 0; d < D; ++d) {
        CHECK(sol[x[at(s, d)]]
              == doctest::Approx(mip_sol[x[at(s, d)]]).epsilon(1e-5));
      }
    }
  }
  const auto duals = lp.get_row_dual();
  REQUIRE(duals.size() >= static_cast<std::size_t>(D));
  for (int d = 0; d < D; ++d) {
    CHECK(std::isfinite(duals[demand_row[static_cast<std::size_t>(d)]]));
  }

  // ── Log fingerprint check.  The CPLEX 22.1.1 log strings asserted below
  //    were verified against the REAL captured output, not guessed:
  //
  //  MIP log (cplex.log) — the COLD MIP-root fingerprint, present because
  //  the case is a non-trivial MIP:
  //      "MIP Presolve"
  //      "Reduced MIP has 284 rows, 480 columns, ..."
  //      "240 binaries"
  //      "Root relaxation solution time = ..."
  //
  //  Fixed-pass screen capture — the WARM fingerprint:
  //      "CPXPARAM_LPMethod                                1"   (primal)
  //      "Using devex."                                          (primal
  //                                                               simplex
  //                                                               pricing)
  //    and crucially NONE of the cold barrier / crossover / re-presolve
  //    strings:  "Barrier", "Crossover", "MIP Presolve", "binaries".
  const auto contains = [](const std::string& hay, std::string_view needle)
  { return hay.contains(needle); };

  const auto logpath = logbase.string() + ".log";
  const auto mip_log = slurp(logpath);
  const auto fixed_log = slurp(fixed_capture);

  INFO("MIP log:\n" << mip_log);
  INFO("Fixed-pass capture:\n" << fixed_log);

  // The MIP solve really exercised the cold MIP machinery (sanity: the
  // fixture is big enough that a cold fixed-LP solve would be visibly
  // different from the warm one).
  CHECK(contains(mip_log, "MIP Presolve"));
  CHECK(contains(mip_log, "binaries"));
  CHECK(contains(mip_log, "Root relaxation"));

  // The fixed pass warm-started off the incumbent basis: primal simplex,
  // not a cold barrier.  CPLEX 22.1.1 logs primal simplex as
  // "CPXPARAM_LPMethod ... 1" + "Using devex." and never emits a
  // Barrier/Crossover block nor a second MIP presolve.
  REQUIRE_FALSE(fixed_log.empty());
  CHECK(contains(fixed_log, "CPXPARAM_LPMethod"));
  CHECK(contains(fixed_log, "Using devex."));

  // Cold-barrier / cold-MIP fingerprints MUST be absent from the warm pass.
  CHECK_FALSE(contains(fixed_log, "Barrier"));
  CHECK_FALSE(contains(fixed_log, "Crossover"));
  CHECK_FALSE(contains(fixed_log, "MIP Presolve"));
  CHECK_FALSE(contains(fixed_log, "binaries"));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "fix_mip_and_resolve_duals mip_polish_algorithm barrier vs warm on CPLEX")
{
  using namespace test_fixedmilp_warmstart_ns;

  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.supports_mip("cplex")) {
    MESSAGE("CPLEX MIP backend not available — skipping polish test");
    return;
  }

  const auto dir = make_tmp_dir() / "barrier";
  std::filesystem::create_directories(dir / "solvers");
  const auto prm = dir / "solvers" / "cplex.prm";
  {
    std::ofstream f(prm);
    f << "CPLEX Parameter File Version 22.1.1\n";
    f << "CPXPARAM_LPMethod 4\n";
  }
  {
    // A warm-start sibling that would force primal simplex: it must NOT
    // be applied on the (cold) barrier polish.
    std::ofstream f(dir / "solvers" / "cplex_warmstart.prm");
    f << "CPLEX Parameter File Version 22.1.1\n";
    f << "CPXPARAM_LPMethod 1\n";
    f << "CPXPARAM_Advance 1\n";
  }

  // Same MILP solved three times: explicit cold barrier polish, unset
  // (automatic: warm on a model far below `mip_polish_barrier_min_rows`)
  // and the explicit warm primal pass.  All publish the committed solution.
  struct Result
  {
    double mip_obj {};
    double fixed_obj {};
    std::vector<double> demand_dual;
    std::string fixed_log;  ///< solver log of the fixed pass only
  };
  const auto run = [&](std::optional<LPAlgo> algo, const std::string& tag)
  {
    LinearInterface lp("cplex");
    const auto tm = build_transport_milp(lp);
    const auto log = dir / std::format("cplex_{}", tag);
    lp.set_log_file(log.string());

    SolverOptions opts;
    opts.param_file = prm.string();
    opts.log_mode = SolverLogMode::detailed;
    opts.log_level = 1;
    opts.crossover = CrossoverMode::automatic;  // as the polish asks
    opts.mip_polish_algorithm = algo;

    Result r;
    auto solved = lp.initial_solve(opts);
    REQUIRE(solved.has_value());
    REQUIRE(lp.is_optimal());
    r.mip_obj = lp.get_obj_value();
    const auto mip_log_size = std::filesystem::file_size(log.string() + ".log");

    auto fix = lp.fix_integers_and_resolve(opts);
    REQUIRE(fix.has_value());
    CHECK_FALSE(fix->bailed);
    CHECK(fix->fixed_columns == TransportMilp::S * TransportMilp::D);
    REQUIRE(lp.is_optimal());
    r.fixed_obj = lp.get_obj_value();
    const auto duals = lp.get_row_dual();
    for (const auto& row : tm.demand_row) {
      r.demand_dual.push_back(duals[row]);
    }
    // The fixed pass now logs into the cell's solver log, after the MIP.
    const auto full = slurp(log.string() + ".log");
    r.fixed_log = full.substr(std::min<std::size_t>(mip_log_size, full.size()));
    return r;
  };

  static_assert(TransportMilp::S + (TransportMilp::S * TransportMilp::D)
                    + TransportMilp::D + TransportMilp::S
                < mip_polish_barrier_min_rows);
  const auto cold = run(LPAlgo::barrier, "barrier");
  const auto autom = run(std::nullopt, "unset");
  const auto warm = run(LPAlgo::primal, "primal");

  INFO("barrier fixed-pass log:\n" << cold.fixed_log);
  INFO("unset fixed-pass log:\n" << autom.fixed_log);
  INFO("primal fixed-pass log:\n" << warm.fixed_log);

  // barrier: LPMethod 4 without the advanced basis (Advance 0); the warm
  // sibling prm (LPMethod 1) is not applied.
  const auto has_param =
      [](const std::string& log, std::string_view name, std::string_view value)
  {
    std::istringstream in(log);
    for (std::string line; std::getline(in, line);) {
      if (line.starts_with(name)) {
        const auto pos = line.find_last_not_of(" \t\r");
        const auto first = line.find_last_of(" \t", pos);
        if (pos != std::string::npos && first != std::string::npos
            && line.substr(first + 1, pos - first) == value)
        {
          return true;
        }
      }
    }
    return false;
  };
  REQUIRE_FALSE(cold.fixed_log.empty());
  CHECK(has_param(cold.fixed_log, "CPXPARAM_LPMethod", "4"));
  CHECK(has_param(cold.fixed_log, "CPXPARAM_Advance", "0"));
  CHECK_FALSE(has_param(cold.fixed_log, "CPXPARAM_LPMethod", "1"));

  // Warm path (explicit primal, and unset on a small model): primal
  // simplex on the advanced basis.
  for (const auto* r : {&warm, &autom}) {
    REQUIRE_FALSE(r->fixed_log.empty());
    CHECK(has_param(r->fixed_log, "CPXPARAM_LPMethod", "1"));
    CHECK_FALSE(has_param(r->fixed_log, "CPXPARAM_Advance", "0"));
  }

  // Same committed solution either way: the fixed LP's optimum equals the
  // MIP objective (the continuous part may sit on another optimal vertex of
  // a degenerate transport LP, so flows are not compared), and the demand
  // duals are finite and non-negative (>= rows of a minimisation).
  CHECK(cold.fixed_obj == doctest::Approx(cold.mip_obj).epsilon(1e-6));
  CHECK(warm.fixed_obj == doctest::Approx(warm.mip_obj).epsilon(1e-6));
  CHECK(cold.fixed_obj == doctest::Approx(warm.fixed_obj).epsilon(1e-6));
  CHECK(autom.fixed_obj == doctest::Approx(warm.fixed_obj).epsilon(1e-6));
  for (const double d : cold.demand_dual) {
    CHECK(std::isfinite(d));
    CHECK(d >= -1e-9);
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
