// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_plugin_matrix_fast.cpp
 * @brief     Fast plugin matrix: every available solver plugin driven
 *            through the SolverBackend API on tiny problems
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The unit and e2e suites run on ONE solver (the default, HiGHS in CI),
 * and the all-solver sweeps (`solver_matrix`) stay out of the fast gate,
 * so most of the CPLEX / MindOpt / OSI (CLP, CBC) / SCIP plugin code was
 * reached by no fast test.  This file drives EVERY solver plugin that
 * loads on the host through the `SolverBackend` API, on problems of 2 to
 * 4 columns (the interrupt check: a 20 x 20 transport LP), so each case
 * takes milliseconds — "no hace falta resolver un LP de una hora para
 * probar".
 *
 * One TEST_CASE per (area, solver), so `ctest -j` runs them in parallel
 * and a failure names the plugin.  A solver whose plugin is not
 * installed, or whose licence is missing (Gurobi, MindOpt), skips with a
 * MESSAGE; cuOpt (GPU, first-order) runs only the LP core area, with
 * loose tolerances — its own contract is in test_cuopt_backend.cpp.
 * `$GTOPT_TEST_SOLVERS` does not narrow this matrix: it is cheap enough
 * to run every loaded plugin in the fast gate.
 *
 * Areas:
 *  - lp_core:   load, dimensions, coefficient / bound / objective getters,
 *               solve, primal, duals, reduced costs, the fill_* span API,
 *               solve effort, raw status, kappa, scratch release, clone.
 *  - lp_edits:  row / column bounds (single and bulk), objective (single
 *               and bulk), objective offset, set_coeff, add_col(s),
 *               add_row(s), delete_rows, continuous marking; re-solves.
 *  - status:    infeasible and unbounded LPs (status mapping, raw status,
 *               conflict diagnosis).
 *  - options:   option bundles (algorithms, barrier + crossover modes,
 *               tolerances, scaling, dual pricing, threads, kappa mode,
 *               reset_native_params, MIP fields on an LP), the getters
 *               and native-parameter read-back, the param_file and its
 *               warm-start siblings (cplex / highs / mindopt / gurobi).
 *  - warm_start: basis get / set (and the size check), clear_basis,
 *               primal / dual hints, advanced_basis re-solve, the
 *               robust-solve mode.
 *  - mip:       integer marking, MIP solve, MIP starts (three efforts),
 *               relax / restore integers, the fixed-LP dual pass
 *               (fix_mip_and_resolve_duals, mip_fixed, edits on the
 *               frozen plan, unfix_mip), the MIP limits (solution limit,
 *               gaps, integrality tolerance #1167), has_mip_incumbent,
 *               clone of a MIP.
 *  - io:        problem name, names (clean and needing sanitising), LP /
 *               MPS write, log file and FILE* log.
 *  - interrupt: a solve under a raised stop (the host's interrupt word),
 *               then a clean re-solve after clear_basis; the MIP too.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basis.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_file_format.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_enums.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double pmf_tol = 1e-6;

/// A small LP / MIP in the CSC layout of `SolverBackend::load_problem`.
/// Rows first (`add_row`), then the columns with their (row, value)
/// entries in increasing row order.
struct PmfModel
{
  int ncols {0};
  int nrows {0};
  std::vector<int> matbeg = std::vector<int>(1, 0);
  std::vector<int> matind;
  std::vector<double> matval;
  std::vector<double> collb;
  std::vector<double> colub;
  std::vector<double> obj;
  std::vector<double> rowlb;
  std::vector<double> rowub;

  void add_row(double lb, double ub)
  {
    rowlb.push_back(lb);
    rowub.push_back(ub);
    ++nrows;
  }

  void add_col(double lb,
               double ub,
               double cost,
               std::initializer_list<std::pair<int, double>> entries)
  {
    for (const auto& [row, value] : entries) {
      matind.push_back(row);
      matval.push_back(value);
    }
    matbeg.push_back(static_cast<int>(matind.size()));
    collb.push_back(lb);
    colub.push_back(ub);
    obj.push_back(cost);
    ++ncols;
  }

  void load_into(SolverBackend& be) const
  {
    be.load_problem(ncols,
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

/// min -3 x1 - 5 x2  s.t.  x1 <= 4,  2 x2 <= 12,  3 x1 + 2 x2 <= 18.
/// Unique, non-degenerate optimum x = (2, 6), obj = -36, row duals
/// (0, -1.5, -1) (|y| = 0, 1.5, 1 whatever the sign convention),
/// reduced costs 0 (both columns basic).
[[nodiscard]] PmfModel pmf_wolsey(double inf)
{
  PmfModel m;
  m.add_row(-inf, 4.0);
  m.add_row(-inf, 12.0);
  m.add_row(-inf, 18.0);
  m.add_col(0.0, inf, -3.0, {{0, 1.0}, {2, 3.0}});
  m.add_col(0.0, inf, -5.0, {{1, 2.0}, {2, 2.0}});
  return m;
}

/// x1 + x2 >= 5 and x1 + x2 <= 3: primal infeasible.
[[nodiscard]] PmfModel pmf_infeasible(double inf)
{
  PmfModel m;
  m.add_row(5.0, inf);
  m.add_row(-inf, 3.0);
  m.add_col(0.0, inf, 1.0, {{0, 1.0}, {1, 1.0}});
  m.add_col(0.0, inf, 1.0, {{0, 1.0}, {1, 1.0}});
  return m;
}

/// min -x1 - x2  s.t.  x1 - x2 <= 1: unbounded (dual infeasible).
[[nodiscard]] PmfModel pmf_unbounded(double inf)
{
  PmfModel m;
  m.add_row(-inf, 1.0);
  m.add_col(0.0, inf, -1.0, {{0, 1.0}});
  m.add_col(0.0, inf, -1.0, {{0, -1.0}});
  return m;
}

/// x, y, z binary, w in [0, 10]:
///   min -5x - 4y - 3z - w  s.t.  2x + 3y + z <= 5,  w - 2x <= 1.
/// MIP optimum x = y = 1, z = 0, w = 3, obj = -12 (unique); LP
/// relaxation -41/3 (x = z = 1, y = 2/3, w = 3).  Columns 0..2 are made
/// integer by `pmf_load_mip`.
[[nodiscard]] PmfModel pmf_mip(double inf)
{
  PmfModel m;
  m.add_row(-inf, 5.0);
  m.add_row(-inf, 1.0);
  m.add_col(0.0, 1.0, -5.0, {{0, 2.0}, {1, -2.0}});
  m.add_col(0.0, 1.0, -4.0, {{0, 3.0}});
  m.add_col(0.0, 1.0, -3.0, {{0, 1.0}});
  m.add_col(0.0, 10.0, -1.0, {{1, 1.0}});
  return m;
}

constexpr double pmf_mip_opt = -12.0;
constexpr double pmf_mip_relaxed = -41.0 / 3.0;

void pmf_load_mip(SolverBackend& be)
{
  pmf_mip(be.infinity()).load_into(be);
  for (int c = 0; c < 3; ++c) {
    be.set_integer(c);
  }
}

/// 20 x 20 transport LP (400 columns): supplies <= 10, demands >= 9.  Big
/// enough that a simplex needs iterations, so a raised stop is seen.
[[nodiscard]] PmfModel pmf_transport(double inf)
{
  constexpr int n = 20;
  PmfModel m;
  for (int i = 0; i < n; ++i) {
    m.add_row(-inf, 10.0);
  }
  for (int j = 0; j < n; ++j) {
    m.add_row(9.0, inf);
  }
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      m.add_col(0.0,
                inf,
                1.0 + static_cast<double>(((i * 7) + (j * 13)) % 17),
                {{i, 1.0}, {n + j, 1.0}});
    }
  }
  return m;
}

/// Dual simplex, one thread, no presolve, silent.
[[nodiscard]] SolverOptions pmf_base_options()
{
  SolverOptions o;
  o.algorithm = LPAlgo::dual;
  o.threads = 1;
  o.presolve = false;
  o.log_level = 0;
  return o;
}

void pmf_solve(SolverBackend& be, const SolverOptions& opts)
{
  be.apply_options(opts);
  be.initial_solve();
}

/// A MIP solve: CBC runs its branch-and-bound in `resolve()` only
/// (`initial_solve()` is the LP relaxation), every other backend re-runs
/// the MIP, so initial + resolve is the portable sequence.
void pmf_solve_mip(SolverBackend& be, const SolverOptions& opts)
{
  be.apply_options(opts);
  be.initial_solve();
  be.resolve();
}

[[nodiscard]] bool pmf_first_order(std::string_view solver)
{
  return solver == "cuopt";
}

[[nodiscard]] bool pmf_is(std::string_view solver,
                          std::initializer_list<std::string_view> names)
{
  return std::ranges::contains(names, solver);
}

void pmf_check_wolsey_optimum(const SolverBackend& be, double tol = pmf_tol)
{
  REQUIRE(be.is_proven_optimal());
  CHECK(be.obj_value() == doctest::Approx(-36.0).epsilon(tol));
  const double* x = be.col_solution();
  REQUIRE(x != nullptr);
  CHECK(x[0] == doctest::Approx(2.0).epsilon(tol));
  CHECK(x[1] == doctest::Approx(6.0).epsilon(tol));
}

[[nodiscard]] std::unique_ptr<SolverBackend> pmf_backend_or_skip(
    std::string_view solver)
{
  try {
    auto be = SolverRegistry::instance().create(solver);
    if (be == nullptr) {
      MESSAGE("solver '" << solver << "': no backend, skipping");
    }
    return be;
  } catch (const std::exception& e) {
    MESSAGE("solver '" << solver << "' not available (" << e.what()
                       << "), skipping");
    return nullptr;
  }
}

using PmfArea = void (*)(std::string_view, SolverBackend&);

/// Run @p area on a fresh backend of @p solver; skip when the plugin is
/// missing or unlicensed.  First-order solvers run only the areas that
/// accept them (`first_order_ok`).
void pmf_run(std::string_view solver, PmfArea area, bool first_order_ok = false)
{
  CAPTURE(solver);
  if (!first_order_ok && pmf_first_order(solver)) {
    MESSAGE("solver '" << solver
                       << "' is first-order: covered by its own backend "
                          "test, skipping this area");
    return;
  }
  const bool ran = solver_test::run_or_skip_license(
      [&]
      {
        auto be = pmf_backend_or_skip(solver);
        if (be != nullptr) {
          area(solver, *be);
        }
      });
  if (!ran) {
    MESSAGE("solver '" << solver << "' licence unavailable, skipping");
  }
}

// ── lp_core ────────────────────────────────────────────────────────────────

void pmf_area_lp_core(std::string_view solver, SolverBackend& be)
{
  const bool exact = !pmf_first_order(solver);
  const double tol = exact ? pmf_tol : 1e-3;

  CHECK_FALSE(be.solver_name().empty());
  CHECK_FALSE(be.solver_version().empty());
  const double inf = be.infinity();
  if (exact) {
    CHECK(inf >= 1e19);
  }

  pmf_wolsey(inf).load_into(be);
  REQUIRE(be.get_num_cols() == 2);
  REQUIRE(be.get_num_rows() == 3);
  CHECK(be.get_coeff(2, 0) == doctest::Approx(3.0));
  CHECK(be.get_coeff(1, 1) == doctest::Approx(2.0));
  CHECK(be.get_coeff(0, 1) == doctest::Approx(0.0));

  std::vector<int> rcols;
  std::vector<double> rvals;
  be.get_row_coeffs(2, rcols, rvals);
  REQUIRE(rcols.size() == 2);
  REQUIRE(rvals.size() == 2);
  for (std::size_t k = 0; k < rcols.size(); ++k) {
    CHECK((rcols[k] == 0 || rcols[k] == 1));
    CHECK(rvals[k] == doctest::Approx(rcols[k] == 0 ? 3.0 : 2.0));
  }

  // Problem-data getters before the solve.
  REQUIRE(be.obj_coefficients() != nullptr);
  CHECK(be.obj_coefficients()[0] == doctest::Approx(-3.0));
  CHECK(be.obj_coefficients()[1] == doctest::Approx(-5.0));
  REQUIRE(be.col_lower() != nullptr);
  CHECK(be.col_lower()[1] == doctest::Approx(0.0));
  REQUIRE(be.row_upper() != nullptr);
  CHECK(be.row_upper()[2] == doctest::Approx(18.0));
  REQUIRE(be.row_lower() != nullptr);
  REQUIRE(be.col_upper() != nullptr);
  if (exact) {
    CHECK(be.col_upper()[0] >= 1e19);
    CHECK(be.row_lower()[0] <= -1e19);
  }
  std::vector<double> lo(2, -1.0);
  std::vector<double> up(2, -1.0);
  be.fill_col_lower(lo);
  be.fill_col_upper(up);
  CHECK(lo[0] == doctest::Approx(0.0));
  CHECK(up[1] >= 1e19);

  pmf_solve(be, pmf_base_options());
  if (!exact && !be.is_proven_optimal()) {
    // A GPU solver whose plugin loads on a host without a usable GPU.
    MESSAGE("solver '" << solver << "' cannot solve here, skipping");
    return;
  }
  pmf_check_wolsey_optimum(be, tol);
  CHECK_FALSE(be.is_abandoned());
  CHECK_FALSE(be.is_proven_primal_infeasible());
  CHECK_FALSE(be.is_proven_dual_infeasible());
  CHECK_FALSE(be.has_mip_incumbent());

  const auto [code, text] = be.raw_status();
  MESSAGE("raw status " << code << " '" << text << "'");
  const auto effort = be.last_solve_effort();
  CHECK(effort.seconds >= 0.0);
  CHECK(effort.iterations >= 0);

  if (!exact) {
    return;  // cuOpt: interior duals, no basis (test_cuopt_backend.cpp)
  }

  const double* y = be.row_price();
  const double* d = be.reduced_cost();
  REQUIRE(y != nullptr);
  REQUIRE(d != nullptr);
  CHECK(std::abs(y[0]) < tol);
  CHECK(std::abs(y[1]) == doctest::Approx(1.5).epsilon(tol));
  CHECK(std::abs(y[2]) == doctest::Approx(1.0).epsilon(tol));
  CHECK(std::abs(d[0]) < tol);
  CHECK(std::abs(d[1]) < tol);

  // Span-out fills agree with the pointer getters.
  std::vector<double> xs(2, -7.0);
  std::vector<double> ds(2, -7.0);
  std::vector<double> ys(3, -7.0);
  be.fill_col_sol(xs);
  be.fill_col_cost(ds);
  be.fill_row_dual(ys);
  CHECK(xs[0] == doctest::Approx(2.0).epsilon(tol));
  CHECK(xs[1] == doctest::Approx(6.0).epsilon(tol));
  CHECK(std::abs(ds[1]) < tol);
  CHECK(std::abs(ys[2]) == doctest::Approx(1.0).epsilon(tol));
  // Empty spans are a no-op.
  be.fill_col_sol(std::span<double> {});
  be.fill_col_cost(std::span<double> {});
  be.fill_row_dual(std::span<double> {});

  // Scratch buffers: release, then the span fills still read the solver.
  const auto bytes = be.scratch_bytes();
  be.release_scratch();
  CHECK(be.scratch_bytes() <= bytes);
  std::vector<double> xr(2, -7.0);
  be.fill_col_sol(xr);
  CHECK(xr[1] == doctest::Approx(6.0).epsilon(tol));

  // Kappa: exact / estimate give a finite positive value when available;
  // off gives none on CPLEX (the others may keep the last value).  CLP /
  // CBC never report one: their only figure, largestDualError(), is a
  // dual error, not a condition number (owner decision 2026-12-16).
  const bool no_kappa = pmf_is(solver, {"clp", "cbc"});
  for (const auto mode : {KappaMode::exact, KappaMode::estimate}) {
    auto o = pmf_base_options();
    o.kappa_mode = mode;
    pmf_solve(be, o);
    pmf_check_wolsey_optimum(be);
    const auto k = be.get_kappa();
    if (no_kappa) {
      CHECK_FALSE(k.has_value());
    } else if (k.has_value()) {
      CHECK(std::isfinite(*k));
      CHECK(*k > 0.0);
    }
  }
  {
    auto o = pmf_base_options();
    o.kappa_mode = KappaMode::off;
    pmf_solve(be, o);
    pmf_check_wolsey_optimum(be);
    const auto k = be.get_kappa();
    if (solver == "cplex" || no_kappa) {
      CHECK_FALSE(k.has_value());
    }
  }

  // Introspection that must not throw.
  std::ignore = be.get_algorithm();
  std::ignore = be.native_lp_algo(LPAlgo::barrier);
  const auto best = be.optimal_options();
  CHECK(best.max_fallbacks >= 0);

  // A clone is independent and solves the same LP.
  auto c = be.clone();
  REQUIRE(c != nullptr);
  CHECK(c->get_num_cols() == 2);
  CHECK(c->get_num_rows() == 3);
  pmf_solve(*c, pmf_base_options());
  pmf_check_wolsey_optimum(*c);
  c->set_row_upper(0, 1.0);
  c->resolve();
  CHECK(c->obj_value() == doctest::Approx(-33.0).epsilon(pmf_tol));
  be.resolve();
  pmf_check_wolsey_optimum(be);
}

// ── lp_edits ───────────────────────────────────────────────────────────────

void pmf_resolve_expect(SolverBackend& be, double expected)
{
  be.resolve();
  REQUIRE(be.is_proven_optimal());
  CHECK(be.obj_value() == doctest::Approx(expected).epsilon(pmf_tol));
}

void pmf_area_lp_edits(std::string_view /*solver*/, SolverBackend& be)
{
  const double inf = be.infinity();
  pmf_wolsey(inf).load_into(be);
  pmf_solve(be, pmf_base_options());
  pmf_check_wolsey_optimum(be);

  // Row bounds: x1 <= 1 gives x = (1, 6), obj -33.
  be.set_row_upper(0, 1.0);
  pmf_resolve_expect(be, -33.0);
  be.set_row_bounds(0, -inf, 4.0);
  pmf_resolve_expect(be, -36.0);
  // 2 x2 = 12 (equality) keeps the optimum.
  be.set_row_lower(1, 12.0);
  pmf_resolve_expect(be, -36.0);
  be.set_row_lower(1, -inf);

  // Column bounds: x1 >= 3 gives x = (3, 4.5), obj -31.5.
  be.set_col_lower(0, 3.0);
  pmf_resolve_expect(be, -31.5);
  be.set_col_lower(0, 0.0);
  // x2 <= 5 gives x = (8/3, 5), obj -33.
  be.set_col_upper(1, 5.0);
  pmf_resolve_expect(be, -33.0);
  be.set_col_upper(1, inf);
  pmf_resolve_expect(be, -36.0);

  // Bulk bounds (the plugin's batched override or the default loop).
  {
    const std::vector<int> idx {1};
    const std::vector<char> lu {'U'};
    const std::vector<double> val {5.0};
    be.set_col_bounds_bulk(1, idx.data(), lu.data(), val.data());
    pmf_resolve_expect(be, -33.0);
    be.set_col_upper(1, inf);
  }
  {
    const std::vector<int> idx {0};
    const std::vector<char> lu {'B'};
    const std::vector<double> rlo {-inf};
    const std::vector<double> rup {1.0};
    be.set_row_bounds_bulk(1, idx.data(), lu.data(), rlo.data(), rup.data());
    pmf_resolve_expect(be, -33.0);
    be.set_row_upper(0, 4.0);
    pmf_resolve_expect(be, -36.0);
  }

  // Objective: -6 x1 - 5 x2 moves nothing but the value (-42), then the
  // bulk setter restores it.
  be.set_obj_coeff(0, -6.0);
  pmf_resolve_expect(be, -42.0);
  {
    const std::vector<double> cost {-3.0, -5.0};
    be.set_obj_coeffs(cost.data(), 2);
  }
  pmf_resolve_expect(be, -36.0);
  // Objective offset: an absolute constant the reported value includes.
  be.set_obj_offset(10.0);
  pmf_resolve_expect(be, -26.0);
  be.set_obj_offset(0.0);
  pmf_resolve_expect(be, -36.0);

  // Matrix coefficient: x1 + 2 x2 <= 18 gives x = (4, 6), obj -42.
  if (be.supports_set_coeff()) {
    be.set_coeff(2, 0, 1.0);
    CHECK(be.get_coeff(2, 0) == doctest::Approx(1.0));
    pmf_resolve_expect(be, -42.0);
    be.set_coeff(2, 0, 3.0);
    pmf_resolve_expect(be, -36.0);
  }

  // Columns: a positive-cost free-standing column, then one in row 2,
  // both stay at 0.
  be.add_col(0.0, 10.0, 1.0);
  CHECK(be.get_num_cols() == 3);
  {
    const std::vector<int> colbeg {0, 1};
    const std::vector<int> colind {2};
    const std::vector<double> colval {1.0};
    const std::vector<double> clb {0.0};
    const std::vector<double> cub {inf};
    const std::vector<double> cobj {0.5};
    be.add_cols(1,
                colbeg.data(),
                colind.data(),
                colval.data(),
                clb.data(),
                cub.data(),
                cobj.data());
  }
  REQUIRE(be.get_num_cols() == 4);
  CHECK(be.get_coeff(2, 3) == doctest::Approx(1.0));
  pmf_resolve_expect(be, -36.0);

  // Rows: three non-binding rows, then deleted again.  Adding rows keeps
  // the column data readable and right, a bound changed between two row
  // additions included (the plugins cache these arrays).
  const auto check_columns = [&be](double upper_of_col2)
  {
    CHECK(be.col_lower()[0] == doctest::Approx(0.0));
    CHECK(be.col_upper()[2] == doctest::Approx(upper_of_col2));
    CHECK(be.obj_coefficients()[1] == doctest::Approx(-5.0));
    CHECK(be.obj_coefficients()[3] == doctest::Approx(0.5));
  };
  check_columns(10.0);
  {
    const std::vector<int> cols {0, 1};
    const std::vector<double> vals {1.0, 1.0};
    be.add_row(2, cols.data(), vals.data(), -inf, 100.0);
  }
  check_columns(10.0);
  CHECK(be.row_upper()[3] == doctest::Approx(100.0));
  be.set_col_upper(2, 20.0);
  check_columns(20.0);
  {
    const std::vector<int> rowbeg {0, 1, 3};
    const std::vector<int> rowind {0, 1, 2};
    const std::vector<double> rowval {1.0, 1.0, 1.0};
    const std::vector<double> rlb {-inf, -inf};
    const std::vector<double> rub {50.0, 60.0};
    be.add_rows(
        2, rowbeg.data(), rowind.data(), rowval.data(), rlb.data(), rub.data());
  }
  REQUIRE(be.get_num_rows() == 6);
  CHECK(be.get_coeff(5, 2) == doctest::Approx(1.0));
  check_columns(20.0);
  CHECK(be.row_upper()[4] == doctest::Approx(50.0));
  CHECK(be.row_upper()[5] == doctest::Approx(60.0));
  pmf_resolve_expect(be, -36.0);
  {
    const std::vector<int> drop {3, 4, 5};
    be.delete_rows(3, drop.data());
  }
  REQUIRE(be.get_num_rows() == 3);
  CHECK(be.row_upper()[2] == doctest::Approx(18.0));
  pmf_resolve_expect(be, -36.0);

  // Continuous marking on an LP column.
  be.set_continuous(0);
  CHECK(be.is_continuous(0));
  CHECK_FALSE(be.is_integer(0));
  be.initial_solve();
  pmf_check_wolsey_optimum(be);
}

// ── status ─────────────────────────────────────────────────────────────────

void pmf_area_status(std::string_view solver, SolverBackend& be)
{
  const double inf = be.infinity();

  // Infeasible, dual simplex, no presolve.
  pmf_infeasible(inf).load_into(be);
  pmf_solve(be, pmf_base_options());
  CHECK_FALSE(be.is_proven_optimal());
  CHECK_FALSE(be.has_mip_incumbent());
  {
    const auto [code, text] = be.raw_status();
    MESSAGE("infeasible LP: raw status " << code << " '" << text << "'");
  }
  const bool infeasible = be.is_proven_primal_infeasible();
  if (pmf_is(solver, {"highs", "cplex", "clp", "mindopt"})) {
    CHECK(infeasible);
  } else {
    MESSAGE("is_proven_primal_infeasible = " << infeasible);
  }
  std::ignore = be.is_abandoned();
  if (const auto conflict = be.diagnose_infeasibility(5); conflict.has_value())
  {
    CHECK_FALSE(conflict->empty());
  }

  // Unbounded, primal simplex, no presolve.
  pmf_unbounded(inf).load_into(be);
  auto o = pmf_base_options();
  o.algorithm = LPAlgo::primal;
  pmf_solve(be, o);
  CHECK_FALSE(be.is_proven_optimal());
  {
    const auto [code, text] = be.raw_status();
    MESSAGE("unbounded LP: raw status " << code << " '" << text << "'");
  }
  const bool unbounded = be.is_proven_dual_infeasible();
  if (pmf_is(solver, {"highs", "cplex", "clp", "mindopt"})) {
    CHECK(unbounded);
  } else {
    MESSAGE("is_proven_dual_infeasible = " << unbounded);
  }
  std::ignore = be.is_proven_primal_infeasible();
  std::ignore = be.is_abandoned();

  // The backend recovers on a feasible LP.
  pmf_wolsey(inf).load_into(be);
  pmf_solve(be, pmf_base_options());
  pmf_check_wolsey_optimum(be);
}

// ── options ────────────────────────────────────────────────────────────────

/// A case directory holding a `param_file` and every warm-start sibling.
struct PmfParamDir
{
  std::filesystem::path dir;

  PmfParamDir()
      : dir(gtopt::test::unique_test_dir("pmf_params"))
  {
    {
      std::ofstream f {dir / "cplex.prm"};
      f << "CPLEX Parameter File Version 22.1.1.0\n";
      f << "CPXPARAM_MIP_Cuts_Gomory 2\n";
    }
    {
      std::ofstream f {dir / "cplex_warmstart.prm"};
      f << "CPLEX Parameter File Version 22.1.1.0\n";
      f << "CPXPARAM_Advance 1\n";
      f << "CPXPARAM_Simplex_DGradient 5\n";
    }
    {
      std::ofstream f {dir / "highs_warmstart.opts"};
      f << "simplex_dual_edge_weight_strategy = 1\n";
    }
    {
      // An integer, a double, an unparsable value and an unknown name:
      // every branch of the MindOpt by-name setter.
      std::ofstream f {dir / "mindopt_warmstart.prm"};
      f << "NumThreads 1\n";
      f << "SPX/DualTolerance 1e-8\n";
      f << "Presolve not_an_int\n";
      f << "PmfNoSuchParameter 3\n";
    }
    {
      std::ofstream f {dir / "gurobi_warmstart.prm"};
      f << "Method 1\n";
    }
  }
  PmfParamDir(const PmfParamDir&) = delete;
  PmfParamDir& operator=(const PmfParamDir&) = delete;
  PmfParamDir(PmfParamDir&&) = delete;
  PmfParamDir& operator=(PmfParamDir&&) = delete;
  ~PmfParamDir() { gtopt::test::remove_test_path(dir); }

  [[nodiscard]] std::string param_file() const
  {
    return (dir / "cplex.prm").string();
  }
};

void pmf_area_options(std::string_view solver, SolverBackend& be)
{
  pmf_wolsey(be.infinity()).load_into(be);

  std::vector<SolverOptions> bundles;
  {
    auto o = pmf_base_options();
    o.algorithm = LPAlgo::primal;
    o.optimal_eps = 1e-7;
    o.feasible_eps = 1e-7;
    o.scaling = SolverScaling::none;
    o.time_limit = 30.0;
    o.dual_pricing = DualPricing::dantzig;
    o.reset_native_params = false;
    bundles.push_back(o);
  }
  {
    auto o = pmf_base_options();
    o.scaling = SolverScaling::aggressive;
    o.dual_pricing = DualPricing::devex;
    o.memory_emphasis = true;
    o.deterministic_parallel = true;
    o.accept_optimal_infeas = false;
    o.reset_native_params = true;
    bundles.push_back(o);
  }
  {
    auto o = pmf_base_options();
    o.algorithm = LPAlgo::default_algo;
    o.presolve = true;
    o.scaling = SolverScaling::automatic;
    o.dual_pricing = DualPricing::steepest;
    o.dse_carry_over = true;
    o.cold_solve_without_basis = false;
    // MIP fields on an LP: mapped (or ignored) without effect.
    o.mip_gap = 1e-4;
    o.mip_gap_abs = 1e-3;
    o.integrality_tolerance = 1e-9;
    o.mip_solution_limit = 5;
    o.mip_lp_algorithm = LPAlgo::dual;
    o.mip_heuristic_effort = 0.1;
    o.mip_polish = true;
    bundles.push_back(o);
  }
  for (const auto cross :
       {CrossoverMode::automatic, CrossoverMode::primal, CrossoverMode::dual})
  {
    auto o = pmf_base_options();
    o.algorithm = LPAlgo::barrier;
    o.crossover = cross;
    o.barrier_eps = 1e-8;
    o.barrier_solver = BarrierSolver::ipx;
    o.dual_pricing = DualPricing::automatic;
    o.force_barrier_crossover = cross == CrossoverMode::dual;
    bundles.push_back(o);
  }

  for (std::size_t k = 0; k < bundles.size(); ++k) {
    CAPTURE(k);
    pmf_solve(be, bundles[k]);
    pmf_check_wolsey_optimum(be, 1e-5);
  }

  // Barrier without crossover: an interior point, no basis.
  {
    auto o = pmf_base_options();
    o.algorithm = LPAlgo::barrier;
    o.crossover = CrossoverMode::none;
    o.barrier_solver = BarrierSolver::automatic;
    pmf_solve(be, o);
    if (be.is_proven_optimal()) {
      CHECK(be.obj_value() == doctest::Approx(-36.0).epsilon(1e-4));
    } else {
      const auto [code, text] = be.raw_status();
      MESSAGE("barrier without crossover: raw status " << code << " '" << text
                                                       << "'");
    }
  }

  // Getters reflect the applied bundle.
  {
    auto o = pmf_base_options();
    o.threads = 1;
    o.presolve = false;
    pmf_solve(be, o);
    pmf_check_wolsey_optimum(be);
    CHECK(be.get_threads() == 1);
    CHECK_FALSE(be.get_presolve());
    CHECK(be.get_log_level() == 0);
    o.presolve = true;
    pmf_solve(be, o);
    CHECK(be.get_presolve());
  }

  // Native parameters: an unknown name is never found.
  CHECK_FALSE(be.get_native_option("pmf_no_such_parameter").has_value());
  if (solver == "cplex") {
    CHECK(be.native_int_param("CPXPARAM_Threads").value_or(-1) == 1);
  } else if (solver == "mindopt") {
    const auto v = be.native_int_param("NumThreads");
    CHECK(v.value_or(1) == 1);
  } else if (pmf_is(solver, {"clp", "cbc"})) {
    CHECK(be.get_native_option("OsiDualTolerance").has_value());
    CHECK(be.get_native_option("log_level").has_value());
    std::ignore = be.get_native_option("OsiDoPresolveInInitial");
    std::ignore = be.get_native_option("OsiMaxNumIteration");
    std::ignore = be.get_native_option("OsiProbName");
    std::ignore = be.get_native_option("clp_scaling");
    std::ignore = be.get_native_option("clp_maximum_seconds");
    std::ignore = be.get_native_option("cbc_allowable_gap");
  } else if (solver == "highs") {
    CHECK(be.get_native_option("presolve").has_value());
  }

  // param_file + warm-start siblings: cold, then warm (advanced basis),
  // then cold again (the siblings' keys reset).
  const PmfParamDir params;
  auto cold = pmf_base_options();
  cold.param_file = params.param_file();
  pmf_solve(be, cold);
  pmf_check_wolsey_optimum(be);
  auto warm = cold;
  warm.advanced_basis = true;
  warm.dual_pricing = DualPricing::steepest;
  be.set_row_upper(0, 1.0);
  be.apply_options(warm);
  be.resolve();
  REQUIRE(be.is_proven_optimal());
  CHECK(be.obj_value() == doctest::Approx(-33.0).epsilon(pmf_tol));
  if (solver == "cplex") {
    CHECK(be.native_int_param("CPXPARAM_Simplex_DGradient").value_or(-1) == 5);
  } else if (solver == "highs") {
    CHECK(be.native_int_param("simplex_dual_edge_weight_strategy").value_or(-9)
          == 1);
  }
  be.set_row_upper(0, 4.0);
  pmf_solve(be, cold);
  pmf_check_wolsey_optimum(be);
}

// ── warm_start ─────────────────────────────────────────────────────────────

void pmf_area_warm_start(std::string_view /*solver*/, SolverBackend& be)
{
  pmf_wolsey(be.infinity()).load_into(be);
  const auto opts = pmf_base_options();
  pmf_solve(be, opts);
  pmf_check_wolsey_optimum(be);

  if (const auto basis = be.get_basis(); basis.has_value()) {
    CHECK(basis->num_cols() == 2);
    CHECK(basis->num_rows() == 3);
    // A basis of the wrong size is rejected, never guessed.
    auto bad = *basis;
    bad.row_status.pop_back();
    CHECK_FALSE(be.set_basis(bad));
    // The optimal basis warm-starts a clone.
    auto c = be.clone();
    REQUIRE(c != nullptr);
    c->apply_options(opts);
    CHECK(c->set_basis(*basis));
    c->resolve();
    pmf_check_wolsey_optimum(*c);
  } else {
    MESSAGE("backend exposes no basis");
  }

  // Primal / dual hints, then an advanced-basis re-solve after a bound
  // change (x1 <= 1: obj -33).
  std::vector<double> x(2, 0.0);
  std::vector<double> y(3, 0.0);
  be.fill_col_sol(x);
  be.fill_row_dual(y);
  be.set_col_solution(x.data());
  be.set_row_price(y.data());
  auto warm = opts;
  warm.advanced_basis = true;
  be.set_row_upper(0, 1.0);
  be.apply_options(warm);
  be.resolve();
  REQUIRE(be.is_proven_optimal());
  CHECK(be.obj_value() == doctest::Approx(-33.0).epsilon(pmf_tol));

  // A cold restart after clear_basis.
  be.set_row_upper(0, 4.0);
  be.clear_basis();
  pmf_solve(be, opts);
  pmf_check_wolsey_optimum(be);

  // Robust-solve mode: engaged, solved, released, solved.
  be.engage_robust_solve();
  be.resolve();
  pmf_check_wolsey_optimum(be);
  be.disengage_robust_solve();
  be.resolve();
  pmf_check_wolsey_optimum(be);
}

// ── mip ────────────────────────────────────────────────────────────────────

void pmf_check_mip_plan(const SolverBackend& be, double expected)
{
  REQUIRE(be.is_proven_optimal());
  CHECK(be.obj_value() == doctest::Approx(expected).epsilon(pmf_tol));
}

void pmf_area_mip(std::string_view solver, SolverBackend& be)
{
  if (!be.supports_mip()) {
    MESSAGE("solver '" << solver << "' is LP-only, skipping");
    return;
  }
  pmf_load_mip(be);
  CHECK(be.is_integer(0));
  CHECK(be.is_integer(2));
  CHECK(be.is_continuous(3));
  CHECK_FALSE(be.is_integer(3));

  auto opts = pmf_base_options();
  opts.mip_gap = 1e-9;
  opts.integrality_tolerance = 1e-9;
  pmf_solve_mip(be, opts);
  pmf_check_mip_plan(be, pmf_mip_opt);
  CHECK(be.has_mip_incumbent());
  {
    const double* x = be.col_solution();
    REQUIRE(x != nullptr);
    CHECK(x[0] == doctest::Approx(1.0).epsilon(pmf_tol));
    CHECK(x[1] == doctest::Approx(1.0).epsilon(pmf_tol));
    CHECK(std::abs(x[2]) < pmf_tol);
    CHECK(x[3] == doctest::Approx(3.0).epsilon(pmf_tol));
  }

  // MIP starts (the optimum), three efforts.
  const std::vector<double> start {1.0, 1.0, 0.0, 3.0};
  for (const auto effort : {MipStartEffort::check_feasibility,
                            MipStartEffort::repair,
                            MipStartEffort::no_check})
  {
    std::ignore = be.set_mip_start(start, effort);
    be.resolve();
    pmf_check_mip_plan(be, pmf_mip_opt);
  }

  // Relax every integer (LP relaxation -41/3), then restore them.
  const int relaxed = be.relax_all_integers();
  CHECK((relaxed == 3 || relaxed == -1));
  CHECK(be.is_continuous(0));
  be.resolve();
  pmf_check_mip_plan(be, pmf_mip_relaxed);
  const std::vector<int> ints {0, 1, 2};
  CHECK(be.restore_integers(ints) == 3);
  CHECK(be.is_integer(1));
  be.resolve();
  pmf_check_mip_plan(be, pmf_mip_opt);

  // Fixed-LP dual pass: integers pinned, the dual of w - 2x <= 1 is 1.
  const int pinned = be.fix_mip_and_resolve_duals(opts, {});
  CHECK(pinned > 0);
  pmf_check_mip_plan(be, pmf_mip_opt);
  {
    const double* y = be.row_price();
    REQUIRE(y != nullptr);
    CHECK(std::abs(y[1]) == doctest::Approx(1.0).epsilon(pmf_tol));
  }
  CHECK(be.mip_fixed());
  CHECK(be.fix_mip_and_resolve_duals(opts, {}) == 0);

  // An edit on the frozen plan re-optimises the continuous part only:
  // z (pinned to 0) at cost -20 changes nothing until the release.
  be.set_obj_coeff(2, -20.0);
  be.resolve();
  pmf_check_mip_plan(be, pmf_mip_opt);
  CHECK(be.mip_fixed());
  CHECK(be.unfix_mip() > 0);
  CHECK_FALSE(be.mip_fixed());
  CHECK(be.is_integer(2));
  CHECK(be.unfix_mip() == 0);
  // Released: x = z = 1, w = 3, obj -5 - 20 - 3 = -28.
  be.resolve();
  pmf_check_mip_plan(be, -28.0);

  // Limits on a fresh MIP: stop at the first incumbent.
  pmf_load_mip(be);
  auto lim = pmf_base_options();
  lim.algorithm = LPAlgo::default_algo;
  lim.presolve = true;
  lim.mip_solution_limit = 1;
  lim.mip_gap = 1e-4;
  lim.mip_gap_abs = 0.5;
  lim.integrality_tolerance = 1e-9;
  lim.mip_lp_algorithm = LPAlgo::dual;
  lim.mip_heuristic_effort = 0.1;
  lim.mip_polish = true;
  lim.time_limit = 30.0;
  pmf_solve_mip(be, lim);
  CHECK(be.has_mip_incumbent());
  {
    const auto [code, text] = be.raw_status();
    MESSAGE("MIP with a solution limit of 1: raw status " << code << " '"
                                                          << text << "'");
  }
  if (const auto gap = be.get_mip_gap_abs(); gap.has_value()) {
    if (solver == "cbc") {
      MESSAGE("cbc absolute MIP gap " << *gap);
    } else {
      CHECK(*gap == doctest::Approx(0.5));
    }
  }

  // A clone of the MIP solves it to the optimum.
  auto c = be.clone();
  REQUIRE(c != nullptr);
  pmf_solve_mip(*c, opts);
  pmf_check_mip_plan(*c, pmf_mip_opt);
}

// ── io ─────────────────────────────────────────────────────────────────────

void pmf_area_io(std::string_view solver, SolverBackend& be)
{
  const auto dir = gtopt::test::unique_test_dir("pmf_io");
  pmf_wolsey(be.infinity()).load_into(be);
  be.set_prob_name("pmf_case");
  CHECK(be.get_prob_name() == "pmf_case");

  be.push_names({"x1", "x2"}, {"r1", "r2", "r3"});
  const bool must_write =
      pmf_is(solver, {"highs", "cplex", "clp", "cbc", "scip"});
  for (const auto format : {LpFileFormat::lp, LpFileFormat::mps}) {
    const auto stem = (dir / "pmf_clean").string();
    const bool written = be.write_lp(stem.c_str(), format);
    const auto path = lp_file_path(stem, format);
    if (must_write) {
      CHECK(written);
    }
    if (written) {
      CHECK(std::filesystem::exists(path));
      CHECK(std::filesystem::file_size(path) > 0);
    } else {
      MESSAGE("write_lp(" << lp_file_format_name(format) << ") not supported");
    }
  }

  // Names the OSI and SCIP writers sanitise (a '-', a leading digit, a
  // blank, an empty name), on a MIP column so the integrality markers are
  // written too: written or refused, never a crash.
  if (pmf_is(solver, {"clp", "cbc", "scip"})) {
    if (be.supports_mip()) {
      be.set_integer(0);
    }
    be.push_names({"x-1", "2nd"}, {"", "r 2", "r3"});
    for (const auto format : {LpFileFormat::lp, LpFileFormat::mps}) {
      const auto stem = (dir / "pmf_odd").string();
      std::ignore = be.write_lp(stem.c_str(), format);
    }
    if (be.supports_mip()) {
      be.set_continuous(0);
    }
  }

  // Log file by name, then a FILE* log; back to silent.
  const auto log_stem = (dir / "pmf_solver").string();
  be.set_log_filename(log_stem, 1);
  pmf_solve(be, pmf_base_options());
  pmf_check_wolsey_optimum(be);
  be.clear_log_filename();
  const auto log_path = (dir / "pmf_file.log").string();
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  if (std::FILE* f = std::fopen(log_path.c_str(), "w"); f != nullptr) {
    be.open_log(f, 1);
    be.resolve();
    pmf_check_wolsey_optimum(be);
    be.close_log();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::ignore = std::fclose(f);
  }
  pmf_solve(be, pmf_base_options());
  pmf_check_wolsey_optimum(be);
  gtopt::test::remove_test_path(dir);
}

// ── interrupt ──────────────────────────────────────────────────────────────

/// Run @p solve under a raised stop.  HiGHS (simplex callback), SCIP (the
/// solve is skipped), CLP (event handler) and Gurobi (checked before the
/// solve) must return without an exception; the others report what they
/// did.
template<typename Solve>
void pmf_solve_under_stop(std::string_view solver, Solve&& solve)
{
  const bool strict = pmf_is(solver, {"highs", "scip", "clp", "gurobi"});
  try {
    std::forward<Solve>(solve)();
  } catch (const std::exception& e) {
    if (strict) {
      FAIL_CHECK("solve under a raised stop threw: " << e.what());
    } else {
      MESSAGE("solve under a raised stop threw: " << e.what());
    }
  }
}

void pmf_area_interrupt(std::string_view solver, SolverBackend& be)
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  const auto opts = pmf_base_options();
  pmf_transport(be.infinity()).load_into(be);
  be.apply_options(opts);
  {
    const ProcessControl::InterruptScope scope;
    std::ignore = pc.request_stop(StopLevel::fast, "test");
    REQUIRE(solver_interrupt_requested());
    pmf_solve_under_stop(solver, [&] { be.initial_solve(); });
    if (pmf_is(solver, {"highs", "scip", "clp", "gurobi"})) {
      CHECK_FALSE(be.is_proven_optimal());
    } else {
      MESSAGE("LP under a raised stop: optimal = " << be.is_proven_optimal());
    }
    std::ignore = be.is_abandoned();
    std::ignore = be.raw_status();
  }
  CHECK_FALSE(solver_interrupt_requested());
  pc.reset_for_testing();

  // The next solve is not affected.
  be.clear_basis();
  pmf_solve(be, opts);
  CHECK(be.is_proven_optimal());

  if (!be.supports_mip()) {
    return;
  }
  pmf_load_mip(be);
  {
    const ProcessControl::InterruptScope scope;
    std::ignore = pc.request_stop(StopLevel::fast, "test");
    pmf_solve_under_stop(solver, [&] { pmf_solve_mip(be, opts); });
    std::ignore = be.has_mip_incumbent();
    std::ignore = be.raw_status();
  }
  pc.reset_for_testing();
  be.clear_basis();
  pmf_solve_mip(be, opts);
  pmf_check_mip_plan(be, pmf_mip_opt);
}

// ── bound ──────────────────────────────────────────────────────────────────

/// @p be 's bound, when it reports one, is a lower bound of @p optimum.
void pmf_check_bound_below(const SolverBackend& be, double optimum, double tol)
{
  if (const auto bound = be.best_bound(); bound.has_value()) {
    CHECK(std::isfinite(bound->value));
    CHECK(bound->value <= optimum + (tol * std::abs(optimum)));
  }
}

/// The bound through `LinearInterface`, in physical units:
///   min 100 u + 50 g + 200 h + 5000  s.t.  g + h = 60,  g <= 100 u,
/// u binary: optimum 100 + 3000 + 5000 = 8100; its relaxation (u = 0.6)
/// is 8060.  `scale_objective` 1000 and the constant must cancel out.
void pmf_check_scaled_bound(std::string_view solver, double tol)
{
  LinearProblem lp("pmf_bound");
  const auto g = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 50.0,
  });
  const auto h = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 200.0,
  });
  const auto u = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 100.0,
      .is_integer = true,
  });
  SparseRow balance;
  balance[g] = 1.0;
  balance[h] = 1.0;
  balance.equal(60.0);
  std::ignore = lp.add_row(std::move(balance));
  SparseRow gate;
  gate[g] = 1.0;
  gate[u] = -100.0;
  gate.less_equal(0.0);
  std::ignore = lp.add_row(std::move(gate));
  lp.add_obj_constant(5000.0);

  LinearInterface li(solver,
                     lp.flatten({
                         .scale_objective = 1000.0,
                     }));
  CHECK_FALSE(li.best_bound().has_value());
  const auto opts = pmf_base_options();
  REQUIRE(li.initial_solve(opts).has_value());
  REQUIRE(li.resolve(opts).has_value());
  REQUIRE(li.is_optimal());
  const auto bound = li.best_bound();
  const auto solved = li.solution_bound();
  CHECK(solved.objective.value_or(-1.0)
        == doctest::Approx(8100.0).epsilon(tol));
  if (!bound.has_value()) {
    CHECK(pmf_first_order(solver));
    return;
  }
  CHECK(bound->from_mip);
  CHECK(bound->value <= 8100.0 * (1.0 + tol));
  CHECK(bound->value >= 8060.0 * (1.0 - tol));
  REQUIRE(solved.gap.has_value());
  CHECK(solved.gap.value_or(BoundGap {.abs = -1.0}).abs >= 0.0);

  // The fixed-integer LP after the MIP is a restriction: the bound stays
  // the MIP's.
  const auto fixed = li.fix_integers_and_resolve(opts);
  if (fixed.has_value()) {
    CHECK(li.best_bound() == bound);
  }
}

/// HiGHS barrier without crossover: no basis, so the bound comes from the
/// interior duals.  It may only lie below the optimum of the simplex.
/// A MIP with a column of cost 0 in no row and without an upper bound,
/// solved with a start and without presolve: a solver that leaves the
/// column at its infinity must not be believed.
void pmf_check_free_rowless_column(std::string_view solver, double tol)
{
  LinearProblem lp("pmf_rowless");
  const auto b = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 5.0,
      .cost = 3.0,
      .is_integer = true,
  });
  std::ignore = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
      .cost = 0.0,
  });
  auto need = SparseRow {
      .lowb = 1.5,
      .uppb = LinearProblem::DblMax,
  };
  need[b] = 1.0;
  std::ignore = lp.add_row(std::move(need));

  LinearInterface li {
      solver,
      lp.flatten({}),
  };
  const std::vector<double> start {
      2.0,
      0.0,
  };
  std::ignore = li.set_mip_start(start, MipStartEffort::check_feasibility);
  auto opts = pmf_base_options();
  opts.presolve = false;
  const auto status = li.resolve(opts);
  CHECK(status.has_value() == li.is_optimal());
  if (!li.is_optimal()) {
    CHECK_FALSE(li.best_bound().has_value());
    return;
  }
  CHECK(li.get_obj_value() == doctest::Approx(6.0).epsilon(tol));
  for (const double x : li.get_col_sol_raw()) {
    CHECK(std::abs(x) < 1e20);
  }
}

/// x fixed at 1 by its bounds and a row x >= 2, next to a satisfiable row,
/// all integer: infeasible.  A solver may not say so, but it must not
/// return a point.
void pmf_check_violated_fixed_row(SolverBackend& be)
{
  const double inf = be.infinity();
  PmfModel m;
  m.add_row(2.0, inf);
  m.add_row(1.0, inf);
  m.add_col(1.0, 1.0, 1.0, {{0, 1.0}});
  m.add_col(0.0, 5.0, 1.0, {{1, 1.0}});
  auto opts = pmf_base_options();
  opts.presolve = false;
  be.clear_basis();
  m.load_into(be);
  be.set_integer(0);
  be.set_integer(1);
  pmf_solve_mip(be, opts);
  CHECK_FALSE(be.is_proven_optimal());
  CHECK_FALSE(be.has_mip_incumbent());
}

/// NVIDIA/cuopt #2382: x binary, -1e6 x <= -7.  cuOpt with presolve ended
/// optimal at x = 0, which breaks the row by 7: refused or x = 1.  Only for
/// cuOpt: x = 7e-6 satisfies the row and is integer within the tolerance of
/// some solvers, so their answer near 0 is no error of gtopt.
void pmf_check_tiny_integer_bound(SolverBackend& be)
{
  PmfModel m;
  m.add_row(-be.infinity(), -7.0);
  m.add_col(0.0, 1.0, 1.0, {{0, -1e6}});
  auto opts = pmf_base_options();
  opts.presolve = true;
  be.clear_basis();
  m.load_into(be);
  be.set_integer(0);
  pmf_solve_mip(be, opts);
  if (be.is_proven_optimal() || be.has_mip_incumbent()) {
    CHECK(be.col_solution()[0] == doctest::Approx(1.0).epsilon(1e-5));
  }
}

void pmf_check_highs_interior_bound(SolverBackend& be)
{
  pmf_transport(be.infinity()).load_into(be);
  pmf_solve(be, pmf_base_options());
  REQUIRE(be.is_proven_optimal());
  const double optimum = be.obj_value();

  be.clear_basis();
  auto opts = pmf_base_options();
  opts.algorithm = LPAlgo::barrier;
  opts.crossover = CrossoverMode::none;
  pmf_solve(be, opts);
  REQUIRE(be.is_proven_optimal());
  CHECK_FALSE(be.get_basis().has_value());
  const auto bound = be.best_bound();
  REQUIRE(bound.has_value());
  const auto b = bound.value_or(SolverBound {});
  CHECK(b.approximate);
  CHECK_FALSE(b.from_mip);
  CHECK(b.value <= optimum + (1e-9 * std::abs(optimum)));
  CHECK(b.value == doctest::Approx(optimum).epsilon(1e-4));
}

void pmf_area_bound(std::string_view solver, SolverBackend& be)
{
  const bool exact = !pmf_first_order(solver);
  const double tol = exact ? pmf_tol : 1e-3;
  const auto opts = pmf_base_options();

  // Nothing solved: nothing proven.
  pmf_wolsey(be.infinity()).load_into(be);
  CHECK_FALSE(be.best_bound().has_value());

  // Pure LP: the dual objective, equal to the optimum.
  pmf_solve(be, opts);
  REQUIRE(be.is_proven_optimal());
  if (const auto lp = be.best_bound(); lp.has_value()) {
    CHECK_FALSE(lp->from_mip);
    CHECK(lp->value == doctest::Approx(-36.0).epsilon(tol));
  } else {
    CHECK_FALSE(exact);
  }

  if (pmf_is(solver, {"highs"})) {
    pmf_check_highs_interior_bound(be);
  }

  // An infeasible LP has no optimum to bound.
  pmf_infeasible(be.infinity()).load_into(be);
  pmf_solve(be, opts);
  CHECK_FALSE(be.is_proven_optimal());
  CHECK_FALSE(be.best_bound().has_value());

  if (!be.supports_mip()) {
    return;
  }

  // Solved MIP: between the relaxation and the optimum.
  pmf_load_mip(be);
  pmf_solve_mip(be, opts);
  REQUIRE(be.is_proven_optimal());
  const auto mip = be.best_bound();
  if (exact) {
    REQUIRE(mip.has_value());
  }
  if (mip.has_value()) {
    CHECK(mip->from_mip);
    CHECK(mip->value >= pmf_mip_relaxed - (tol * -pmf_mip_relaxed));
  }
  pmf_check_bound_below(be, pmf_mip_opt, tol);

  // MIP stopped before its root ends: no bound, or a valid one.
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  pmf_load_mip(be);
  {
    const ProcessControl::InterruptScope scope;
    std::ignore = pc.request_stop(StopLevel::fast, "test");
    pmf_solve_under_stop(solver, [&] { pmf_solve_mip(be, opts); });
    pmf_check_bound_below(be, pmf_mip_opt, tol);
  }
  pc.reset_for_testing();

  // Infeasible MIP.  A backend may still hold a number; LinearInterface
  // drops it for a proven-infeasible model.
  be.clear_basis();
  pmf_infeasible(be.infinity()).load_into(be);
  be.set_integer(0);
  be.set_integer(1);
  pmf_solve_mip(be, opts);
  CHECK_FALSE(be.is_proven_optimal());
  if (exact) {
    CHECK_FALSE(be.best_bound().has_value());
  }

  pmf_check_scaled_bound(solver, tol);
  pmf_check_free_rowless_column(solver, tol);
  pmf_check_violated_fixed_row(be);
  if (solver == "cuopt") {
    pmf_check_tiny_integer_bound(be);
  }
}

}  // namespace

// One TEST_CASE per (area, solver): `ctest -j` runs them in parallel, a
// failure names the plugin, and each takes milliseconds (a MindOpt or
// Gurobi environment start costs a few hundred).  Suite `solver_plugins`
// is NOT excluded by the fast gate (`ctest -LE
// "slow|diag|heavy|perf|solver_matrix"`).

TEST_CASE("Plugin matrix - lp_core [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_lp_core, /*first_order_ok=*/true);
}
TEST_CASE("Plugin matrix - lp_core [solver=cuopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cuopt", pmf_area_lp_core, /*first_order_ok=*/true);
}

TEST_CASE("Plugin matrix - lp_edits [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_lp_edits);
}
TEST_CASE("Plugin matrix - lp_edits [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_lp_edits);
}
TEST_CASE("Plugin matrix - lp_edits [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_lp_edits);
}
TEST_CASE("Plugin matrix - lp_edits [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_lp_edits);
}
TEST_CASE("Plugin matrix - lp_edits [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_lp_edits);
}
TEST_CASE("Plugin matrix - lp_edits [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_lp_edits);
}
TEST_CASE("Plugin matrix - lp_edits [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_lp_edits);
}

TEST_CASE("Plugin matrix - status [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_status);
}
TEST_CASE("Plugin matrix - status [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_status);
}
TEST_CASE("Plugin matrix - status [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_status);
}
TEST_CASE("Plugin matrix - status [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_status);
}
TEST_CASE("Plugin matrix - status [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_status);
}
TEST_CASE("Plugin matrix - status [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_status);
}
TEST_CASE("Plugin matrix - status [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_status);
}

TEST_CASE("Plugin matrix - options [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_options);
}
TEST_CASE("Plugin matrix - options [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_options);
}
TEST_CASE("Plugin matrix - options [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_options);
}
TEST_CASE("Plugin matrix - options [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_options);
}
TEST_CASE("Plugin matrix - options [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_options);
}
TEST_CASE("Plugin matrix - options [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_options);
}
TEST_CASE("Plugin matrix - options [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_options);
}

TEST_CASE("Plugin matrix - warm_start [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_warm_start);
}
TEST_CASE("Plugin matrix - warm_start [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_warm_start);
}
TEST_CASE("Plugin matrix - warm_start [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_warm_start);
}
TEST_CASE("Plugin matrix - warm_start [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_warm_start);
}
TEST_CASE("Plugin matrix - warm_start [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_warm_start);
}
TEST_CASE("Plugin matrix - warm_start [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_warm_start);
}
TEST_CASE("Plugin matrix - warm_start [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_warm_start);
}

TEST_CASE("Plugin matrix - mip [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_mip);
}
TEST_CASE("Plugin matrix - mip [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_mip);
}
TEST_CASE("Plugin matrix - mip [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_mip);
}
TEST_CASE("Plugin matrix - mip [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_mip);
}
TEST_CASE("Plugin matrix - mip [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_mip);
}
TEST_CASE("Plugin matrix - mip [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_mip);
}

TEST_CASE("Plugin matrix - io [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_io);
}
TEST_CASE("Plugin matrix - io [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_io);
}
TEST_CASE("Plugin matrix - io [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_io);
}
TEST_CASE("Plugin matrix - io [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_io);
}
TEST_CASE("Plugin matrix - io [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_io);
}
TEST_CASE("Plugin matrix - io [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_io);
}
TEST_CASE("Plugin matrix - io [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_io);
}

TEST_CASE("Plugin matrix - interrupt [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_interrupt);
}
TEST_CASE("Plugin matrix - interrupt [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_interrupt);
}
TEST_CASE("Plugin matrix - interrupt [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_interrupt);
}
TEST_CASE("Plugin matrix - interrupt [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_interrupt);
}
TEST_CASE("Plugin matrix - interrupt [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_interrupt);
}
TEST_CASE("Plugin matrix - interrupt [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_interrupt);
}
TEST_CASE("Plugin matrix - interrupt [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_interrupt);
}

TEST_CASE("Plugin matrix - bound [solver=highs]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("highs", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=cplex]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cplex", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=mindopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("mindopt", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=clp]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("clp", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=cbc]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cbc", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=scip]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("scip", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=gurobi]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("gurobi", pmf_area_bound);
}

TEST_CASE("Plugin matrix - bound [solver=cuopt]"  // NOLINT
          * doctest::test_suite("solver_plugins"))
{
  pmf_run("cuopt", pmf_area_bound, /*first_order_ok=*/true);
}
