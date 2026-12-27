// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_mip_start_skip_proven.cpp
 * @brief     MIP start: skip a proven MIP, reuse the verify LP's basis
 * @date      2026-12-20
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `mip_start.skip_proven`: when the LP-relaxation bound proves the verified
 * start within the MIP gap, `SystemLP::resolve` skips the MIP and solves the
 * start's fixed-integer LP as the final LP.  `mip_start.reuse_verify_basis`:
 * that final fixed-integer LP (also the post-MIP polish when the incumbent
 * has the start's integers) is re-solved warm from the verify LP's basis.
 * `mip_start.reuse_verify_solution`: that LP is not solved at all when the
 * verify LP's solution is optimal for it.
 *
 * Covered: the pure gap test (`detail::check_start_proves_mip`), the basis
 * carry-over (`detail::adapt_basis_to_values`), the options' JSON / merge,
 * and end to end on a three-block unit commitment: skip when proven, no
 * skip when disabled or without an explicit gap, and the warm fixed LP
 * giving the same objective and duals as the cold one.
 */

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basis.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/json/json_monolithic_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>

#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace mip_start_skip_proven_test  // NOLINT(misc-use-anonymous-namespace)
{

namespace
{

/// First loaded solver that can solve a MIP and has basis I/O, or "".
[[nodiscard]] std::string pick_mip_solver()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  for (const auto* name : {"cplex", "highs", "cbc", "scip", "gurobi"}) {
    if (reg.has_solver(name) && reg.supports_mip(name)) {
      return name;
    }
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
const Array<Bus> skip_bus = {
    {
        .uid = Uid {1},
        .name = "b1",
    },
};

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
const Simulation skip_simulation = {
    .block_array =
        {
            {
                .uid = Uid {0},
                .duration = 1.0,
            },
            {
                .uid = Uid {1},
                .duration = 1.0,
            },
            {
                .uid = Uid {2},
                .duration = 1.0,
            },
        },
    .stage_array =
        {
            {
                .uid = Uid {0},
                .first_block = 0,
                .count_block = 3,
                .chronological = true,
            },
        },
    .scenario_array =
        {
            {
                .uid = Uid {0},
            },
        },
};

/// One committed unit, on at the start, demand (40, 60, 60): the optimum
/// keeps it on (no startup, no shutdown) and dispatches it strictly
/// between pmin and pmax in every block.  The relaxation is integral, so
/// the start is proven at any explicit gap.  The fixed-integer LP is
/// non-degenerate in the bus-balance rows (dual = the unit's 50 $/MWh), so
/// warm and cold re-solves must agree on those duals; rows holding only
/// pinned columns (commitment logic) have arbitrary duals and are not
/// compared.
[[nodiscard]] System make_skip_system()
{
  System system;
  system.name = "MipStartSkipProven";
  system.bus_array = skip_bus;
  system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .lmax = TBRealFieldSched {std::vector<std::vector<Real>> {
              {
                  40.0,
                  60.0,
                  60.0,
              },
          }},
          .capacity = 100.0,
      },
  };
  system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 100.0,
          .gcost = 50.0,
          .capacity = 100.0,
      },
  };
  system.commitment_array = {
      {
          .uid = Uid {1},
          .name = "cmt1",
          .generator = Uid {1},
          .startup_cost = 100.0,
          .shutdown_cost = 50.0,
          .pmin = 30.0,
          .initial_status = 1.0,
      },
  };
  return system;
}

/// Solution of one end-to-end solve.
struct SkipRun
{
  bool ok {false};
  double obj {0.0};
  std::vector<double> col_sol {};
  /// Duals of the bus-balance rows (row-name order).
  std::vector<double> row_dual {};
  bool has_report {false};
  MipStartReport report {};
  /// Published bound and gap.
  LinearInterface::SolutionBound bound {};
  /// The final fixed-integer LP ran barrier without crossover.
  bool no_crossover {false};
};

/// Build and solve the fixture through `SystemLP::resolve` with the MIP
/// start on; @p tweak edits the `mip_start` options, @p mip_gap is the
/// MIP's relative gap (unset = left to the solver), @p base the solver
/// options the solve starts from.
template<typename Tweak>
[[nodiscard]] SkipRun solve_fixture(const std::string& solver,
                                    std::optional<double> mip_gap,
                                    Tweak&& tweak,
                                    const SolverOptions& base = {})
{
  PlanningOptions poptions;
  poptions.model_options.demand_fail_cost = 1000.0;
  poptions.model_options.use_single_bus = true;
  poptions.lp_matrix_options.solver_name = solver;
  poptions.lp_matrix_options.row_with_names = true;
  poptions.lp_matrix_options.row_with_name_map = true;
  poptions.monolithic_options.mip_start.emplace();
  poptions.monolithic_options.mip_start->enabled = true;
  std::forward<Tweak>(tweak)(*poptions.monolithic_options.mip_start);

  PlanningOptionsLP options(std::move(poptions));
  SimulationLP simulation_lp(skip_simulation, options);
  const System system = make_skip_system();
  LpMatrixOptions flat_opts;
  flat_opts.row_with_names = true;
  flat_opts.row_with_name_map = true;
  SystemLP system_lp(system, simulation_lp, flat_opts);

  SolverOptions so = base;
  so.log_level = 0;
  so.mip_gap = mip_gap;
  const auto result = system_lp.resolve(so);

  SkipRun run;
  auto&& lp = system_lp.linear_interface();
  run.ok = result.has_value() && lp.is_optimal();
  if (const auto& rep = system_lp.last_mip_start_report(); rep.has_value()) {
    run.has_report = true;
    run.report = *rep;
  }
  run.no_crossover = lp.last_mip_polish().no_crossover;
  if (!run.ok) {
    return run;
  }
  run.obj = lp.get_obj_value();
  run.bound = lp.solution_bound();
  const auto sol = lp.get_col_sol_raw();
  run.col_sol.assign(sol.begin(), sol.end());
  const auto dual = lp.get_row_dual_raw();
  std::vector<std::pair<std::string, double>> balance;
  for (const auto& [name, idx] : lp.row_name_map()) {
    const auto i = static_cast<std::size_t>(value_of(idx));
    if (name.starts_with("bus_balance_") && i < dual.size()) {
      balance.emplace_back(std::string {name}, dual[i]);
    }
  }
  std::ranges::sort(balance);
  for (const auto& [name, value] : balance) {
    run.row_dual.push_back(value);
  }
  return run;
}

void check_same_vector(const std::vector<double>& a,
                       const std::vector<double>& b,
                       std::string_view what)
{
  REQUIRE(a.size() == b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    INFO(what << "[" << i << "]");
    CHECK(a[i] == doctest::Approx(b[i]).epsilon(1e-6).scale(1.0));
  }
}

}  // namespace

TEST_CASE("check_start_proves_mip: gap test")  // NOLINT
{
  using detail::check_start_proves_mip;

  SUBCASE("proven inside the relative gap")
  {
    // gap 1000 / 1e6 = 0.1 % <= 0.5 * 0.5 % = 0.25 %
    const auto c =
        check_start_proves_mip(999'000.0, 1'000'000.0, 0.005, {}, 0.5);
    CHECK(c.proven);
    CHECK(c.gap_abs == doctest::Approx(1000.0));
    CHECK(c.gap_rel == doctest::Approx(1e-3));
    CHECK(c.tolerance == doctest::Approx(2500.0));
    CHECK(c.reason.empty());
  }

  SUBCASE("not proven: gap above the tolerance")
  {
    // gap 0.3 % > 0.5 * 0.5 % = 0.25 %
    const auto c =
        check_start_proves_mip(997'000.0, 1'000'000.0, 0.005, {}, 0.5);
    CHECK_FALSE(c.proven);
    CHECK_FALSE(c.reason.empty());
    // ... but within the full gap: gap_factor 1 accepts it
    CHECK(
        check_start_proves_mip(997'000.0, 1'000'000.0, 0.005, {}, 1.0).proven);
  }

  SUBCASE("absolute gap")
  {
    CHECK(check_start_proves_mip(100.0, 110.0, {}, 30.0, 0.5).proven);
    CHECK_FALSE(check_start_proves_mip(100.0, 120.0, {}, 30.0, 0.5).proven);
    // the larger of the two tolerances applies
    CHECK(check_start_proves_mip(100.0, 110.0, 1e-9, 30.0, 0.5).proven);
  }

  SUBCASE("no explicit gap: never proven")
  {
    const auto c = check_start_proves_mip(1.0, 1.0, {}, {}, 0.5);
    CHECK_FALSE(c.proven);
    CHECK_FALSE(c.reason.empty());
  }

  SUBCASE("no relaxation bound / no start objective")
  {
    CHECK_FALSE(check_start_proves_mip({}, 1.0, 0.01, {}, 0.5).proven);
    CHECK_FALSE(check_start_proves_mip(1.0, {}, 0.01, {}, 0.5).proven);
    CHECK_FALSE(
        check_start_proves_mip(std::nan(""), 1.0, 0.01, {}, 0.5).proven);
  }

  SUBCASE("the error of an approximate bound is added to the gap")
  {
    // gap 1000, accepted 2500
    const auto close =
        check_start_proves_mip(999'000.0, 1'000'000.0, 0.005, {}, 0.5, 1'400.0);
    CHECK(close.proven);
    CHECK(close.margin == doctest::Approx(1'400.0));
    // The gap itself is reported without it.
    CHECK(close.gap_abs == doctest::Approx(1'000.0));
    const auto far =
        check_start_proves_mip(999'000.0, 1'000'000.0, 0.005, {}, 0.5, 1'600.0);
    CHECK_FALSE(far.proven);
    CHECK(far.reason.contains("error of the approximate bound"));
    // Not known: not proven.
    for (const double bad : {-1.0, std::nan("")}) {
      CHECK_FALSE(
          check_start_proves_mip(999'000.0, 1'000'000.0, 0.005, {}, 0.5, bad)
              .proven);
    }
  }

  SUBCASE("relaxation primal above its dual: only the dual counts")
  {
    // A relaxation ended at a loose tolerance: primal 998 000, proven
    // bound (dual) 990 000, start 1 000 000, accepted gap 2500.
    constexpr double relax_primal = 998'000.0;
    constexpr double relax_dual = 990'000.0;
    constexpr double start = 1'000'000.0;
    // Inside the tolerance against the primal only ...
    REQUIRE(check_start_proves_mip(relax_primal, start, 0.005, {}, 0.5).proven);
    // ... so it is not proven: the true gap is 1 %.
    const auto c = check_start_proves_mip(relax_dual, start, 0.005, {}, 0.5);
    CHECK_FALSE(c.proven);
    CHECK(c.gap_rel == doctest::Approx(0.01));
    CHECK_FALSE(c.reason.empty());
  }

  SUBCASE("no proven bound: never proven, whatever the tolerance")
  {
    const auto c = check_start_proves_mip({}, 1.0, 1e9, 1e9, 1.0);
    CHECK_FALSE(c.proven);
    CHECK(c.reason.contains("bound"));
  }

  SUBCASE("relaxation above the start: inconsistent, never proven")
  {
    CHECK_FALSE(check_start_proves_mip(1'001.0, 1'000.0, 0.5, {}, 1.0).proven);
    // round-off below 1e-9 relative is tolerated
    CHECK(
        check_start_proves_mip(1'000.0 + 1e-10, 1'000.0, 0.01, {}, 0.5).proven);
  }

  SUBCASE("gap_factor outside (0, 1]")
  {
    CHECK_FALSE(check_start_proves_mip(999.0, 1000.0, 0.5, {}, 0.0).proven);
    CHECK_FALSE(check_start_proves_mip(999.0, 1000.0, 0.5, {}, 1.5).proven);
  }

  SUBCASE("zero gap is proven at any explicit tolerance")
  {
    CHECK(check_start_proves_mip(42.0, 42.0, 1e-12, {}, 0.5).proven);
  }
}

TEST_CASE("adapt_basis_to_values moves nonbasic columns to the value's bound")
// NOLINT
{
  Basis basis;
  basis.col_status = {
      BasisStatus::at_lower,  // floored at ub: value at ub → at_upper
      BasisStatus::at_lower,  // value at lb → unchanged
      BasisStatus::basic,  // basic → unchanged
      BasisStatus::at_upper,  // value at lb → at_lower
      BasisStatus::at_lower,  // value strictly inside → unchanged
      BasisStatus::at_upper,  // fixed column → at_lower
  };
  basis.row_status = {
      BasisStatus::basic,
  };
  const std::vector<double> x {
      5.0,
      0.0,
      3.0,
      0.0,
      2.0,
      7.0,
  };
  const std::vector<double> lb {
      0.0,
      0.0,
      0.0,
      0.0,
      0.0,
      7.0,
  };
  const std::vector<double> ub {
      5.0,
      5.0,
      5.0,
      5.0,
      5.0,
      7.0,
  };

  const auto changed = detail::adapt_basis_to_values(basis, x, lb, ub);
  CHECK(changed == 3);
  CHECK(basis.col_status[0] == BasisStatus::at_upper);
  CHECK(basis.col_status[1] == BasisStatus::at_lower);
  CHECK(basis.col_status[2] == BasisStatus::basic);
  CHECK(basis.col_status[3] == BasisStatus::at_lower);
  CHECK(basis.col_status[4] == BasisStatus::at_lower);
  CHECK(basis.col_status[5] == BasisStatus::at_lower);
  CHECK(basis.row_status[0] == BasisStatus::basic);
}

TEST_CASE("skip_proven / reuse_verify_basis options: JSON, merge, defaults")
// NOLINT
{
  SUBCASE("defaults are unset; on at the consume site")
  {
    const MipStartOptions opts;
    CHECK_FALSE(opts.skip_proven.enabled.has_value());
    CHECK_FALSE(opts.skip_proven.gap_factor.has_value());
    CHECK_FALSE(opts.reuse_verify_basis.has_value());
    CHECK(opts.reuse_verify_basis_enabled());
    CHECK_FALSE(opts.reuse_verify_solution.has_value());
    CHECK(opts.reuse_verify_solution_enabled());
    CHECK(MipStartSkipProven::default_enabled);
    CHECK(MipStartSkipProven::default_gap_factor == doctest::Approx(0.5));
  }

  SUBCASE("JSON round-trip")
  {
    MipStartOptions opts;
    opts.skip_proven.enabled = false;
    opts.skip_proven.gap_factor = 0.25;
    opts.reuse_verify_basis = false;
    opts.reuse_verify_solution = false;
    const auto back =
        daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
    CHECK(back.skip_proven.enabled.value_or(true) == false);
    CHECK(back.skip_proven.gap_factor.value_or(-1.0) == doctest::Approx(0.25));
    CHECK(back.reuse_verify_basis.value_or(true) == false);
    CHECK_FALSE(back.reuse_verify_basis_enabled());
    CHECK(back.reuse_verify_solution.value_or(true) == false);
    CHECK_FALSE(back.reuse_verify_solution_enabled());
  }

  SUBCASE("parsed from a monolithic_options block")
  {
    constexpr std::string_view json = R"({
      "mip_start": {
        "enabled": true,
        "skip_proven": { "gap_factor": 0.75 },
        "reuse_verify_basis": false
      }
    })";
    const auto mono = daw::json::from_json<MonolithicOptions>(json);
    const auto ms = mono.mip_start.value_or(MipStartOptions {});
    CHECK_FALSE(ms.skip_proven.enabled.has_value());
    CHECK(ms.skip_proven.gap_factor.value_or(-1.0) == doctest::Approx(0.75));
    CHECK_FALSE(ms.reuse_verify_basis_enabled());
  }

  SUBCASE("merge: set fields override, unset fields keep")
  {
    MipStartOptions base;
    base.skip_proven.enabled = true;
    base.skip_proven.gap_factor = 0.3;
    MipStartOptions over;
    over.skip_proven.enabled = false;
    over.reuse_verify_basis = false;
    over.reuse_verify_solution = false;
    base.merge(std::move(over));
    CHECK(base.reuse_verify_solution.value_or(true) == false);
    base.merge(MipStartOptions {});  // unset keeps the value
    CHECK(base.reuse_verify_solution.value_or(true) == false);
    CHECK(base.skip_proven.enabled.value_or(true) == false);
    CHECK(base.skip_proven.gap_factor.value_or(-1.0) == doctest::Approx(0.3));
    CHECK(base.reuse_verify_basis.value_or(true) == false);
  }
}

TEST_CASE(  // NOLINT
    "skip_proven: a MIP proven by the relaxation bound is skipped end to end")
{
  const auto solver = pick_mip_solver();
  if (solver.empty()) {
    MESSAGE("Skipping: no MIP solver available");
    return;
  }

  // Reference: the MIP is solved (skip off, cold polish).
  const auto ref = solve_fixture(solver,
                                 0.5,
                                 [](MipStartOptions& o)
                                 {
                                   o.skip_proven.enabled = false;
                                   o.reuse_verify_basis = false;
                                 });
  REQUIRE(ref.ok);
  REQUIRE(ref.has_report);
  CHECK(ref.row_dual.size() == 3);  // one bus-balance row per block
  CHECK_FALSE(ref.report.mip_proven);
  CHECK_FALSE(ref.report.mip_skipped);

  SUBCASE("proven at a 50 % gap: skipped, optimal, same commitment")
  {
    const auto run = solve_fixture(solver, 0.5, [](MipStartOptions&) {});
    REQUIRE(run.ok);
    REQUIRE(run.has_report);
    const auto& rep = run.report;
    REQUIRE(rep.start_verified);
    CHECK(rep.mip_proven);
    CHECK(rep.mip_skipped);
    CHECK(rep.proven_gap_rel.value_or(1.0) <= 0.25);
    // Proven by a bound, not by the relaxation's primal objective.
    REQUIRE(rep.relax_bound.has_value());
    const auto bound = rep.relax_bound.value_or(SolverBound {});
    CHECK_FALSE(bound.from_mip);
    const double slack = 1e-6 * std::max(1.0, std::abs(ref.obj));
    CHECK(bound.value <= ref.obj + slack);
    // The skipped MIP is published with the bound that proved its start.
    REQUIRE(run.bound.best_bound.has_value());
    CHECK(run.bound.best_bound.value_or(SolverBound {}).value
          == doctest::Approx(bound.value));
    CHECK(run.bound.gap.has_value());
    // The kept start / basis copies are released after the solve.
    CHECK(rep.start_solution.empty());
    CHECK_FALSE(rep.start_basis.has_value());
    // The skipped run's objective is the start's fixed-LP objective: within
    // the accepted gap of the MIP optimum, never below it.
    CHECK(run.obj >= ref.obj - (1e-6 * std::max(1.0, std::abs(ref.obj))));
    CHECK(run.obj - ref.obj <= (0.25 * std::abs(run.obj)) + 1e-6);
    // Same commitment as the MIP ⇒ same fixed LP ⇒ same primal and duals.
    bool same_integers = true;
    for (std::size_t j = 0; j < run.col_sol.size(); ++j) {
      if (std::abs(run.col_sol[j] - ref.col_sol[j]) > 1e-6) {
        same_integers = false;
      }
    }
    if (same_integers) {
      CHECK(run.obj == doctest::Approx(ref.obj));
      check_same_vector(run.row_dual, ref.row_dual, "row_dual");
    } else {
      MESSAGE("start differs from the MIP optimum: duals not compared");
    }
  }

  SUBCASE("skip_proven.enabled = false: the MIP is solved")
  {
    const auto run = solve_fixture(
        solver, 0.5, [](MipStartOptions& o) { o.skip_proven.enabled = false; });
    REQUIRE(run.ok);
    CHECK_FALSE(run.report.mip_proven);
    CHECK_FALSE(run.report.mip_skipped);
    CHECK(run.obj == doctest::Approx(ref.obj));
  }

  SUBCASE("no explicit mip_gap: the MIP is solved")
  {
    const auto run =
        solve_fixture(solver, std::nullopt, [](MipStartOptions&) {});
    REQUIRE(run.ok);
    CHECK_FALSE(run.report.mip_proven);
    CHECK_FALSE(run.report.mip_skipped);
  }

  SUBCASE("start not verified (dive.verify = false): the MIP is solved")
  {
    const auto run = solve_fixture(solver,
                                   0.5,
                                   [](MipStartOptions& o)
                                   {
                                     o.dive.verify = false;
                                     o.unserved_guard.enabled = false;
                                   });
    REQUIRE(run.ok);
    CHECK_FALSE(run.report.start_verified);
    CHECK_FALSE(run.report.mip_proven);
    CHECK_FALSE(run.report.mip_skipped);
  }

  SUBCASE("dump_file needs the MIP: proven but not skipped")
  {
    const auto dump =
        gtopt::test::unique_test_path("mip_skip_dump.txt").string();
    const auto run = solve_fixture(
        solver, 0.5, [&](MipStartOptions& o) { o.dump_file = dump; });
    REQUIRE(run.ok);
    CHECK(run.report.mip_proven);
    CHECK_FALSE(run.report.mip_skipped);
    CHECK(run.obj == doctest::Approx(ref.obj));
  }
}

TEST_CASE(  // NOLINT
    "reuse_verify_basis: warm fixed-integer LP gives the cold LP's objective "
    "and duals")
{
  const auto solver = pick_mip_solver();
  if (solver.empty()) {
    MESSAGE("Skipping: no MIP solver available");
    return;
  }

  // The final LP is solved in every run (`reuse_verify_solution` off).
  // MIP solved in both runs (skip off): the post-MIP polish is cold in one,
  // warm from the verify basis in the other (when the incumbent carries the
  // start's integers; otherwise both are cold and trivially equal).
  const auto cold = solve_fixture(solver,
                                  1e-9,
                                  [](MipStartOptions& o)
                                  {
                                    o.skip_proven.enabled = false;
                                    o.reuse_verify_basis = false;
                                    o.reuse_verify_solution = false;
                                  });
  const auto warm = solve_fixture(solver,
                                  1e-9,
                                  [](MipStartOptions& o)
                                  {
                                    o.skip_proven.enabled = false;
                                    o.reuse_verify_solution = false;
                                  });
  REQUIRE(cold.ok);
  REQUIRE(warm.ok);
  CHECK(warm.obj == doctest::Approx(cold.obj));
  check_same_vector(warm.col_sol, cold.col_sol, "col_sol");
  check_same_vector(warm.row_dual, cold.row_dual, "row_dual");

  // Skipped MIP: the final fixed LP is warm (default) vs cold.
  const auto skip_cold = solve_fixture(solver,
                                       0.5,
                                       [](MipStartOptions& o)
                                       {
                                         o.reuse_verify_basis = false;
                                         o.reuse_verify_solution = false;
                                       });
  const auto skip_warm = solve_fixture(
      solver, 0.5, [](MipStartOptions& o) { o.reuse_verify_solution = false; });
  REQUIRE(skip_cold.ok);
  REQUIRE(skip_warm.ok);
  CHECK(skip_cold.report.mip_skipped);
  CHECK(skip_warm.report.mip_skipped);
  CHECK(skip_warm.obj == doctest::Approx(skip_cold.obj));
  check_same_vector(skip_warm.col_sol, skip_cold.col_sol, "col_sol (skip)");
  check_same_vector(skip_warm.row_dual, skip_cold.row_dual, "row_dual (skip)");
}

TEST_CASE(  // NOLINT
    "mip_polish_crossover = none: the final fixed LP of a UC without "
    "crossover, same objective and balance prices")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const auto solvers = solver_test::select_sweep_solvers(
      [&](const std::string& name)
      {
        return (name == "highs" || name == "cplex") && reg.supports_mip(name);
      });
  if (solvers.empty()) {
    MESSAGE("Skipping: no HiGHS or CPLEX MIP backend");
    return;
  }
  // The gtopt-daily UC step: algorithm = barrier.  Presolve off, else the
  // tiny fixed LP is solved by presolve alone and leaves a basis.  The
  // verify basis is not reused, so the final fixed LP runs cold.
  SolverOptions with_xo {
      .algorithm = LPAlgo::barrier,
      .presolve = false,
  };
  SolverOptions without_xo = with_xo;
  without_xo.mip_polish_crossover = CrossoverMode::none;

  for (const auto& solver : solvers) {
    CAPTURE(solver);
    // skip_proven on (the MIP is skipped) and off (post-MIP polish; on
    // CPLEX the FIXEDMILP pass, its barrier asked for explicitly).
    for (const bool skip : {true, false}) {
      CAPTURE(skip);
      const auto tweak = [skip](MipStartOptions& o)
      {
        o.skip_proven.enabled = skip;
        o.reuse_verify_basis = false;
        o.reuse_verify_solution = false;
      };
      auto ref_opts = with_xo;
      auto run_opts = without_xo;
      if (!skip) {
        ref_opts.mip_polish_algorithm = LPAlgo::barrier;
        run_opts.mip_polish_algorithm = LPAlgo::barrier;
      }
      const auto ref = solve_fixture(solver, 0.5, tweak, ref_opts);
      const auto run = solve_fixture(solver, 0.5, tweak, run_opts);
      REQUIRE(ref.ok);
      REQUIRE(run.ok);
      CHECK(ref.report.mip_skipped == skip);
      CHECK(run.report.mip_skipped == skip);
      CHECK_FALSE(ref.no_crossover);
      CHECK(run.no_crossover);
      CHECK(run.obj
            == doctest::Approx(ref.obj).epsilon(1e-7).scale(
                std::max(1.0, std::abs(ref.obj))));
      // One bus-balance row per block, the unit dispatched strictly
      // between pmin and pmax: the price is its 50 $/MWh in every block
      // (raw LP dual: divided by the default scale_objective 1000).
      REQUIRE(run.row_dual.size() == 3);
      check_same_vector(run.row_dual, ref.row_dual, "row_dual");
      for (const double d : run.row_dual) {
        CHECK(d == doctest::Approx(50.0 / 1000.0).epsilon(1e-6));
      }
      check_same_vector(run.col_sol, ref.col_sol, "col_sol");
    }
  }
}

TEST_CASE("check_floor_multipliers: verify solution without the floors")
// NOLINT
{
  using detail::check_floor_multipliers;
  constexpr double tol = 1e-6;
  const std::vector<int> cols {0, 2, 3};
  const std::vector<double> old_low {0.0, 0.0, 5.0};
  const std::vector<double> floor {10.0, 20.0, 5.0};

  SUBCASE("no active floor: negative or zero reduced costs")
  {
    // column 1 is not floored: its reduced cost does not count
    const std::vector<double> rc {-3.0, 8.0, 0.0, -1.0};
    const auto chk =
        check_floor_multipliers(cols, old_low, floor, rc, 100.0, 1.0, tol);
    CHECK(chk.negligible);
    CHECK(chk.priced == 0);
    CHECK(chk.max_multiplier == doctest::Approx(0.0));
    CHECK(chk.obj_bound == doctest::Approx(0.0));
  }

  SUBCASE("a priced floor: bound = multiplier x lift")
  {
    const std::vector<double> rc {0.5, 0.0, -2.0, 0.0};
    const auto chk =
        check_floor_multipliers(cols, old_low, floor, rc, 100.0, 1.0, tol);
    CHECK_FALSE(chk.negligible);
    CHECK(chk.priced == 1);
    CHECK(chk.max_multiplier == doctest::Approx(0.5));
    CHECK(chk.obj_bound == doctest::Approx(5.0));
  }

  SUBCASE("small load, large price: rejected although the bound is tiny")
  {
    const std::vector<double> tiny {1e-6, 20.0, 5.0};
    const std::vector<double> rc {0.5, 0.0, 0.0, 0.0};
    const auto chk =
        check_floor_multipliers(cols, old_low, tiny, rc, 1e6, 1.0, tol);
    CHECK(chk.obj_bound < tol * 1e6);
    CHECK_FALSE(chk.negligible);
  }

  SUBCASE("many small multipliers: rejected by the objective bound")
  {
    const std::vector<double> rc {1e-6, 0.0, 1e-6, 0.0};
    const auto far =
        check_floor_multipliers(cols, old_low, floor, rc, 1.0, 1.0, tol);
    CHECK(far.priced == 0);
    CHECK_FALSE(far.negligible);  // 3e-5 > 1e-6 x 1
    CHECK(check_floor_multipliers(cols, old_low, floor, rc, 1e3, 1.0, tol)
              .negligible);
  }

  SUBCASE("a floor at the original bound changes nothing")
  {
    const std::vector<double> rc {0.0, 0.0, 0.0, 9.0};
    CHECK(check_floor_multipliers(cols, old_low, floor, rc, 1.0, 1.0, tol)
              .negligible);
  }

  SUBCASE("not finite: rejected")
  {
    const std::vector<double> rc {std::nan(""), 0.0, 0.0, 0.0};
    CHECK_FALSE(check_floor_multipliers(cols, old_low, floor, rc, 1.0, 1.0, tol)
                    .negligible);
    const std::vector<double> free_low {
        -std::numeric_limits<double>::infinity(),
        0.0,
        5.0,
    };
    const std::vector<double> rc2 {1e-9, 0.0, 0.0, 0.0};
    CHECK_FALSE(
        check_floor_multipliers(cols, free_low, floor, rc2, 1.0, 1.0, tol)
            .negligible);
  }

  SUBCASE("no floor at all")
  {
    CHECK(check_floor_multipliers({}, {}, {}, {}, 1.0, 1.0, tol).negligible);
  }
}

TEST_CASE("MIP start: the LPs of the start keep the solve's tolerances")
// NOLINT
{
  const SolverOptions base {
      .optimal_eps = 1e-6,
      .feasible_eps = 1e-7,
      .barrier_eps = 1e-8,
  };
  SolverOptions relax = base;
  relax.algorithm = LPAlgo::barrier;
  relax.threads = 6;
  relax.optimal_eps = 1e-3;
  relax.feasible_eps = 1e-3;
  relax.barrier_eps = 1e-5;

  const auto o = detail::with_solve_tolerances(relax, base);
  CHECK(o.optimal_eps.value_or(-1.0) == doctest::Approx(1e-6));
  CHECK(o.feasible_eps.value_or(-1.0) == doctest::Approx(1e-7));
  CHECK(o.barrier_eps.value_or(-1.0) == doctest::Approx(1e-8));
  // the rest of the relaxation's options stays
  CHECK(o.algorithm == LPAlgo::barrier);
  CHECK(o.threads == 6);

  // unset in the solve: the backend's default, not the relaxation's value
  const auto unset = detail::with_solve_tolerances(relax, SolverOptions {});
  CHECK_FALSE(unset.barrier_eps.has_value());
}

TEST_CASE("start_matches_incumbent: verify LP against the MIP incumbent")
// NOLINT
{
  using detail::start_matches_incumbent;
  // interior solution of a converged verify LP
  CHECK(start_matches_incumbent(15194650.19, 15194897.8));
  // verify LP stopped early: 0.84 % above the incumbent
  CHECK_FALSE(start_matches_incumbent(15336802.12, 15209250.7));
  CHECK_FALSE(start_matches_incumbent(15209250.7, 15336802.12));
  // small and negative objectives
  CHECK(start_matches_incumbent(0.0, 5e-5));
  CHECK_FALSE(start_matches_incumbent(0.0, 1.0));
  CHECK(start_matches_incumbent(-1000.0, -1000.05));
  // not finite: never reused
  CHECK_FALSE(start_matches_incumbent(std::nan(""), 1.0));
}

TEST_CASE("publish_fixed_solution: getters, polish record, rejects")
// NOLINT
{
  const auto solver = pick_mip_solver();
  if (solver.empty()) {
    MESSAGE("Skipping: no MIP solver available");
    return;
  }
  // min x + 2 y,  x + y >= 3,  x integer in [0, 2],  y in [0, 10]
  const auto build = [&](bool integer)
  {
    LinearProblem lp("publish");
    const auto x = lp.add_col({
        .uppb = 2.0,
        .cost = 1.0,
        .is_integer = integer,
    });
    const auto y = lp.add_col({
        .uppb = 10.0,
        .cost = 2.0,
    });
    const auto r = lp.add_row({
        .lowb = 3.0,
        .uppb = LinearProblem::DblMax,
    });
    lp.set_coeff(r, x, 1.0);
    lp.set_coeff(r, y, 1.0);
    return LinearInterface(solver, lp.flatten({}));
  };
  const std::vector<double> sol {2.0, 1.0};
  const std::vector<double> cost {-1.0, 0.0};
  const std::vector<double> dual {2.0};

  SUBCASE("published, then dropped by the next solve")
  {
    auto li = build(/*integer=*/true);
    const auto out = li.publish_fixed_solution(
        sol, cost, dual, 4.0, 4.5, /*mip_optimal=*/true, /*interior=*/true);
    REQUIRE(out.has_value());
    CHECK((out && out->polished && out->attempted && out->mip_optimal));
    CHECK((out && out->no_crossover));
    CHECK((out && out->fixed_columns == Index {1}));
    CHECK(li.is_optimal());
    CHECK(li.get_status() == 0);
    CHECK(li.get_obj_value_raw() == doctest::Approx(4.0));
    CHECK(li.last_mip_polish().polished);
    CHECK(li.last_mip_polish().incumbent_obj == doctest::Approx(4.5));
    REQUIRE(li.get_col_sol_raw().size() == 2);
    CHECK(li.get_col_sol_raw()[0] == doctest::Approx(2.0));
    CHECK(li.get_col_cost_raw()[0] == doctest::Approx(-1.0));
    CHECK(li.get_row_dual_raw()[0] == doctest::Approx(2.0));
    CHECK(li.has_integer_cols());  // the problem itself is untouched

    REQUIRE(li.resolve().has_value());
    CHECK_FALSE(li.last_mip_polish().polished);
    CHECK(li.get_obj_value_raw() == doctest::Approx(4.0));
  }

  SUBCASE("a wrong size or a value not finite changes nothing")
  {
    auto li = build(/*integer=*/true);
    const std::vector<double> bad {std::nan("")};
    CHECK_FALSE(li.publish_fixed_solution(
        sol, cost, {}, 4.0, 4.0, /*mip_optimal=*/true, /*interior=*/false));
    CHECK_FALSE(li.publish_fixed_solution(
        sol, cost, bad, 4.0, 4.0, /*mip_optimal=*/true, /*interior=*/false));
    CHECK_FALSE(li.last_mip_polish().polished);
  }

  SUBCASE("a pure LP has nothing to fix")
  {
    auto li = build(/*integer=*/false);
    CHECK_FALSE(li.publish_fixed_solution(
        sol, cost, dual, 4.0, 4.0, /*mip_optimal=*/true, /*interior=*/false));
  }
}

TEST_CASE(  // NOLINT
    "reuse_verify_solution: the final fixed LP is not solved, same "
    "objective, primal and balance prices")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  const auto solvers = solver_test::select_sweep_solvers(
      [&](const std::string& name)
      {
        return (name == "highs" || name == "cplex") && reg.supports_mip(name);
      });
  if (solvers.empty()) {
    MESSAGE("Skipping: no HiGHS or CPLEX MIP backend");
    return;
  }
  const SolverOptions interior {
      .algorithm = LPAlgo::barrier,
      .presolve = false,
      .mip_polish_crossover = CrossoverMode::none,
  };

  for (const auto& solver : solvers) {
    CAPTURE(solver);
    // The MIP skipped (final LP) and solved (post-MIP polish).
    for (const bool skip : {true, false}) {
      CAPTURE(skip);
      const auto tweak = [skip](bool reuse)
      {
        return [skip, reuse](MipStartOptions& o)
        {
          o.skip_proven.enabled = skip;
          o.reuse_verify_basis = false;
          o.reuse_verify_solution = reuse;
        };
      };
      const auto ref = solve_fixture(solver, 0.5, tweak(false), interior);
      const auto run = solve_fixture(solver, 0.5, tweak(true), interior);
      REQUIRE(ref.ok);
      REQUIRE(run.ok);
      REQUIRE(run.report.start_verified);
      CHECK_FALSE(ref.report.solution_reused);
      CHECK(run.report.solution_reused);
      CHECK(run.report.mip_skipped == skip);
      // The kept duals are released after the solve.
      CHECK_FALSE(run.report.start_duals.has_value());
      CHECK(run.obj
            == doctest::Approx(ref.obj).epsilon(1e-6).scale(
                std::max(1.0, std::abs(ref.obj))));
      REQUIRE(run.row_dual.size() == 3);
      for (const double d : run.row_dual) {
        CHECK(d == doctest::Approx(50.0 / 1000.0).epsilon(1e-6));
      }
      check_same_vector(run.col_sol, ref.col_sol, "col_sol");
    }

    // Default options: reused.
    {
      const auto run =
          solve_fixture(solver, 0.5, [](MipStartOptions&) {}, interior);
      REQUIRE(run.ok);
      CHECK(run.report.solution_reused);
    }

    // Vertex duals asked for: same prices whether reused or solved.
    {
      auto vertex = interior;
      vertex.mip_polish_crossover.reset();
      const auto run = solve_fixture(
          solver,
          0.5,
          [](MipStartOptions& o) { o.reuse_verify_solution = true; },
          vertex);
      REQUIRE(run.ok);
      REQUIRE(run.row_dual.size() == 3);
      for (const double d : run.row_dual) {
        CHECK(d == doctest::Approx(50.0 / 1000.0).epsilon(1e-6));
      }
      CHECK_FALSE(run.no_crossover);
    }

    // A verify vertex is reused for vertex duals.
    {
      auto vertex = interior;
      vertex.mip_polish_crossover.reset();
      const auto run = solve_fixture(
          solver,
          0.5,
          [](MipStartOptions& o)
          {
            o.dive.verify_crossover = true;
            o.reuse_verify_solution = true;
          },
          vertex);
      REQUIRE(run.ok);
      CHECK(run.report.solution_reused);
      CHECK_FALSE(run.no_crossover);
      REQUIRE(run.row_dual.size() == 3);
      for (const double d : run.row_dual) {
        CHECK(d == doctest::Approx(50.0 / 1000.0).epsilon(1e-6));
      }
    }
  }
}

}  // namespace mip_start_skip_proven_test
