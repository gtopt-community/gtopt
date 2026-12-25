// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cold_fixed_lp_start.cpp
 * @brief     The cold fixed-integer LP of the MIP-start path is really cold
 *            (CPLEX ADVIND 0, HiGHS without its resident basis), a
 *            `clear_basis` cold start is one-shot, and `verify_crossover`
 *            leaves a basis that warm-starts the final LP.
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace test_cold_fixed_lp_start_ns
{
namespace
{

/// Transport MILP: S supplies -> D demands, flows x_sd gated by binaries
/// y_sd (x_sd <= 100 y_sd) with a per-source fan-out cap.  Its fixed LP
/// (y pinned) is a small transport LP that needs simplex pivots from
/// scratch, but none from its own optimal basis.
struct ColdFixture
{
  static constexpr int S = 8;
  static constexpr int D = 12;
  std::vector<int> int_cols;
};

ColdFixture build_milp(LinearInterface& lp)
{
  constexpr int S = ColdFixture::S;
  constexpr int D = ColdFixture::D;
  ColdFixture f;
  std::vector<ColIndex> x(static_cast<std::size_t>(S * D));
  std::vector<ColIndex> y(static_cast<std::size_t>(S * D));
  const auto at = [](int s, int d)
  { return (static_cast<std::size_t>(s) * D) + static_cast<std::size_t>(d); };
  for (int s = 0; s < S; ++s) {
    for (int d = 0; d < D; ++d) {
      const double cost = 1.0 + static_cast<double>(((s * 7) + (d * 3)) % 11);
      x[at(s, d)] =
          lp.add_col(SparseCol {.lowb = 0.0, .uppb = 100.0, .cost = cost});
      y[at(s, d)] =
          lp.add_col(SparseCol {.lowb = 0.0, .uppb = 1.0, .cost = 0.5});
      lp.set_integer(y[at(s, d)]);
      f.int_cols.push_back(static_cast<int>(value_of(y[at(s, d)])));
    }
  }
  for (int d = 0; d < D; ++d) {
    SparseRow row;
    for (int s = 0; s < S; ++s) {
      row[x[at(s, d)]] = 1.0;
    }
    row.greater_equal(5.0 + static_cast<double>(d % 4));
    (void)lp.add_row(row);
  }
  for (int s = 0; s < S; ++s) {
    SparseRow row;
    for (int d = 0; d < D; ++d) {
      row[x[at(s, d)]] = 1.0;
    }
    row.less_equal(40.0);
    (void)lp.add_row(row);
  }
  for (int s = 0; s < S; ++s) {
    for (int d = 0; d < D; ++d) {
      SparseRow row;
      row[x[at(s, d)]] = 1.0;
      row[y[at(s, d)]] = -100.0;
      row.less_equal(0.0);
      (void)lp.add_row(row);
    }
  }
  for (int s = 0; s < S; ++s) {
    SparseRow row;
    for (int d = 0; d < D; ++d) {
      row[y[at(s, d)]] = 1.0;
    }
    row.less_equal(8.0);
    (void)lp.add_row(row);
  }
  return f;
}

std::string slurp(const std::filesystem::path& p)
{
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// The part of a growing log file written since @p from bytes.
std::string log_since(const std::filesystem::path& p, std::size_t from)
{
  const auto full = slurp(p);
  return full.substr(std::min(from, full.size()));
}

std::size_t log_size(const std::filesystem::path& p)
{
  std::error_code ec;
  const auto n = std::filesystem::file_size(p, ec);
  return ec ? 0 : static_cast<std::size_t>(n);
}

/// A CPLEX log line `CPXPARAM_<name>  <value>` (the non-default parameters
/// printed at the start of every solve).
bool has_param(const std::string& log,
               std::string_view name,
               std::string_view value)
{
  std::istringstream in(log);
  for (std::string line; std::getline(in, line);) {
    if (!line.starts_with(name)) {
      continue;
    }
    const auto last = line.find_last_not_of(" \t\r");
    const auto sep = line.find_last_of(" \t", last);
    if (last != std::string::npos && sep != std::string::npos
        && line.substr(sep + 1, last - sep) == value)
    {
      return true;
    }
  }
  return false;
}

/// Simplex / barrier iterations of the solves run since @p since (the
/// process-wide `SolveEffortTotals`, fed by every LinearInterface solve and
/// fix pass).
long iterations_since(const SolveEffortTotals::Snapshot& since)
{
  return (SolveEffortTotals::instance().snapshot() - since).iterations;
}

std::vector<std::string> mip_solvers()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  std::vector<std::string> out;
  for (const auto* name : {"cplex", "highs"}) {
    if (reg.supports_mip(name)) {
      out.emplace_back(name);
    }
  }
  return out;
}

}  // namespace
}  // namespace test_cold_fixed_lp_start_ns

TEST_CASE(  // NOLINT
    "cold fixed-integer LP after the verify does not reuse the resident "
    "start, verify_crossover warm-starts it")
{
  using namespace test_cold_fixed_lp_start_ns;
  const auto solvers = mip_solvers();
  if (solvers.empty()) {
    MESSAGE("no CPLEX / HiGHS MIP backend — skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("cold-fixed-lp");

  for (const auto& solver : solvers) {
    CAPTURE(solver);
    LinearInterface lp(solver);
    const auto fx_cols = build_milp(lp);
    const auto logbase = dir / std::format("{}_solver", solver);
    const auto logpath = std::filesystem::path {logbase.string() + ".log"};
    lp.set_log_file(logbase.string());

    SolverOptions opts;
    opts.log_mode = SolverLogMode::detailed;
    opts.log_level = 1;
    opts.threads = 1;

    REQUIRE(lp.initial_solve(opts).has_value());
    REQUIRE(lp.is_optimal());
    const double mip_obj = lp.get_obj_value();
    const auto raw = lp.get_col_sol_raw();
    const std::vector<double> sol(raw.begin(), raw.end());

    // The verify of the MIP-start path: integrality relaxed, the integers
    // pinned, the case's relaxation options (`crossover = none`, written by
    // gtopt-daily) with `dive.verify_crossover = true`.
    SolverOptions relax = opts;
    relax.crossover = CrossoverMode::none;
    const auto vopts =
        make_verify_lp_options(relax, MipStartDive {.verify_crossover = true});
    (void)lp.relax_integers();
    const auto vx = solve_fixed_integer_lp(lp, fx_cols.int_cols, sol, vopts);
    (void)lp.restore_integers(fx_cols.int_cols);
    REQUIRE(vx.feasible);
    CHECK(vx.obj.value_or(0.0) == doctest::Approx(mip_obj).epsilon(1e-6));
    // The forced crossover ran: a vertex basis for `reuse_verify_basis`
    // (CPLEX skipped it before, SolutionType NONBASIC from `none`).
    REQUIRE(vx.basis.has_value());

    SUBCASE("cold: the resident verify basis is dropped")
    {
      const auto from = log_size(logpath);
      const auto eff0 = SolveEffortTotals::instance().snapshot();
      // Presolve off: the fixed transport LP presolves away entirely, so
      // only without presolve does a cold start show its pivots.
      SolverOptions cold = opts;
      cold.presolve = false;
      const auto fix = lp.fix_integers_at_and_resolve(sol, cold);
      REQUIRE(fix.has_value());
      CHECK_FALSE(fix->bailed);
      REQUIRE(lp.is_optimal());
      CHECK(lp.get_obj_value() == doctest::Approx(mip_obj).epsilon(1e-6));
      const auto iters = iterations_since(eff0);
      const auto fixed_log = log_since(logpath, from);
      INFO("cold fixed LP iterations: " << iters);
      INFO("fixed-LP log:\n" << fixed_log);
      if (solver == "cplex") {
        // ADVIND 0: no crossover from the resident verify point / basis.
        // (CPLEX's reduced presolve removes the fixed LP even with presolve
        // off, so its pivot count says nothing here.)
        CHECK(has_param(fixed_log, "CPXPARAM_Advance", "0"));
      } else {
        // From the resident optimal verify basis this LP needs no pivot
        // (HiGHS reused it and skipped presolve); from a cold start it does.
        CHECK(iters > 0);
      }
    }
    SUBCASE("warm: reuse_verify_basis installs the verify basis")
    {
      const auto from = log_size(logpath);
      const auto eff0 = SolveEffortTotals::instance().snapshot();
      const Basis verify_basis = vx.basis.value_or(Basis {});
      const auto fix = lp.fix_integers_at_and_resolve(sol, opts, &verify_basis);
      REQUIRE(fix.has_value());
      CHECK_FALSE(fix->bailed);
      REQUIRE(lp.is_optimal());
      CHECK(lp.get_obj_value() == doctest::Approx(mip_obj).epsilon(1e-6));
      // The optimal basis of the same fixed LP: no pivot at all.
      CHECK(iterations_since(eff0) == 0);
      if (solver == "cplex") {
        const auto fixed_log = log_since(logpath, from);
        INFO("fixed-LP log:\n" << fixed_log);
        CHECK_FALSE(has_param(fixed_log, "CPXPARAM_Advance", "0"));
      }
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "clear_basis cold start is one-shot: warm re-solves stay warm (CPLEX)")
{
  using namespace test_cold_fixed_lp_start_ns;
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.supports_mip("cplex")) {
    MESSAGE("CPLEX backend not available — skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("cold-start-oneshot");
  LinearInterface lp("cplex");
  const auto fx_cols = build_milp(lp);
  (void)lp.relax_integers();  // a pure LP, as in an SDDP cell
  const auto logbase = dir / "cplex";
  const auto logpath = std::filesystem::path {logbase.string() + ".log"};
  lp.set_log_file(logbase.string());

  SolverOptions opts;
  opts.log_mode = SolverLogMode::detailed;
  opts.log_level = 1;
  opts.threads = 1;
  opts.algorithm = LPAlgo::dual;
  REQUIRE(lp.initial_solve(opts).has_value());
  REQUIRE(lp.is_optimal());
  const double obj = lp.get_obj_value();

  SolverOptions warm = opts;
  warm.advanced_basis = true;

  // Warm re-solve (the SDDP pattern): the resident basis, no pivot.
  {
    const auto from = log_size(logpath);
    const auto eff0 = SolveEffortTotals::instance().snapshot();
    REQUIRE(lp.resolve(warm).has_value());
    REQUIRE(lp.is_optimal());
    CHECK(iterations_since(eff0) == 0);
    CHECK_FALSE(has_param(log_since(logpath, from), "CPXPARAM_Advance", "0"));
  }
  // clear_basis: the next solve is cold (ADVIND 0) ...
  {
    lp.clear_basis();
    const auto from = log_size(logpath);
    const auto eff0 = SolveEffortTotals::instance().snapshot();
    REQUIRE(lp.resolve(warm).has_value());
    REQUIRE(lp.is_optimal());
    CHECK(lp.get_obj_value() == doctest::Approx(obj).epsilon(1e-9));
    const auto log = log_since(logpath, from);
    INFO("cold log:\n" << log);
    CHECK(has_param(log, "CPXPARAM_Advance", "0"));
    CHECK(iterations_since(eff0) > 0);
  }
  // ... and only that one: ADVIND is restored, the next solve is warm.
  {
    const auto from = log_size(logpath);
    const auto eff0 = SolveEffortTotals::instance().snapshot();
    REQUIRE(lp.resolve(warm).has_value());
    REQUIRE(lp.is_optimal());
    CHECK(iterations_since(eff0) == 0);
    CHECK_FALSE(has_param(log_since(logpath, from), "CPXPARAM_Advance", "0"));
  }
  // A basis installed after clear_basis cancels the cold start.
  {
    const auto basis = lp.get_basis().value_or(Basis {});
    REQUIRE_FALSE(basis.empty());
    lp.clear_basis();
    REQUIRE(lp.set_basis(basis));
    const auto from = log_size(logpath);
    const auto eff0 = SolveEffortTotals::instance().snapshot();
    REQUIRE(lp.resolve(warm).has_value());
    REQUIRE(lp.is_optimal());
    CHECK(iterations_since(eff0) == 0);
    CHECK_FALSE(has_param(log_since(logpath, from), "CPXPARAM_Advance", "0"));
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "MIP-start barrier LPs after an interior point start cold")
{
  // `dive.polish_algorithm = barrier` after the no-crossover verify: CPLEX
  // skipped presolve and barrier and crossed over from the verify's interior
  // point on the unpresolved model.
  using namespace test_cold_fixed_lp_start_ns;
  const auto solvers = mip_solvers();
  if (solvers.empty()) {
    MESSAGE("no CPLEX / HiGHS MIP backend — skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("cold-polish-lp");
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    LinearInterface lp(solver);
    const auto fx_cols = build_milp(lp);
    const auto logbase = dir / std::format("{}_solver", solver);
    const auto logpath = std::filesystem::path {logbase.string() + ".log"};
    lp.set_log_file(logbase.string());

    SolverOptions opts;
    opts.log_mode = SolverLogMode::detailed;
    opts.log_level = 1;
    opts.threads = 1;
    REQUIRE(lp.initial_solve(opts).has_value());
    REQUIRE(lp.is_optimal());
    const double mip_obj = lp.get_obj_value();
    const auto raw = lp.get_col_sol_raw();
    const std::vector<double> sol(raw.begin(), raw.end());
    (void)lp.relax_integers();

    const auto vx = solve_fixed_integer_lp(
        lp, fx_cols.int_cols, sol, make_verify_lp_options(opts, {}));
    REQUIRE(vx.feasible);

    // Cold barrier + crossover: same optimum, a vertex basis.
    {
      const auto from = log_size(logpath);
      const auto px =
          solve_fixed_integer_lp(lp,
                                 fx_cols.int_cols,
                                 sol,
                                 make_polish_lp_options(opts, LPAlgo::barrier));
      REQUIRE(px.feasible);
      CHECK(px.obj.value_or(0.0) == doctest::Approx(mip_obj).epsilon(1e-6));
      CHECK(px.basis.has_value());
      if (solver == "cplex") {
        const auto log = log_since(logpath, from);
        INFO("cold polish log:\n" << log);
        CHECK(has_param(log, "CPXPARAM_Advance", "0"));
      }
    }
    // Warm dual: the resident basis is kept, no pivot.
    {
      const auto from = log_size(logpath);
      const auto eff0 = SolveEffortTotals::instance().snapshot();
      const auto px =
          solve_fixed_integer_lp(lp,
                                 fx_cols.int_cols,
                                 sol,
                                 make_polish_lp_options(opts, LPAlgo::dual));
      REQUIRE(px.feasible);
      CHECK(px.obj.value_or(0.0) == doctest::Approx(mip_obj).epsilon(1e-6));
      if (solver == "cplex") {
        CHECK(iterations_since(eff0) == 0);
        CHECK_FALSE(
            has_param(log_since(logpath, from), "CPXPARAM_Advance", "0"));
      }
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
