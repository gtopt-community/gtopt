// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_option_survival.cpp
 * @brief     Native solver options survive load_problem and clone, read
 *            back from the solver itself (SolverBackend::get_native_option)
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every plugin recreates its native instance in `load_problem` (CPLEX: a
 * fresh env + lp; HiGHS: `Highs::clear()`; Gurobi / MindOpt: a new model,
 * which takes a COPY of the env; CBC / CLP: a new OSI solver) and in
 * `clone()`.  The caller's `SolverOptions`, the plugin's fixed settings, an
 * engaged robust solve and an open log must all still be in force on the
 * instance the next solve uses.  The values are read back from the native
 * solver, never from gtopt's cache.
 *
 * Solvers: the all-solver sweep (`GTOPT_TEST_SOLVERS=all` for every loaded
 * plugin).  SCIP builds a fresh SCIP instance from `SolverOptions` inside
 * every solve (nothing to lose, nothing native to read between solves) and
 * cuOpt has no parameter object: both are excluded.
 */

#include <array>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "native_option_test_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

using solver_test::native_equals;
using solver_test::native_text;
using NativeValue = SolverBackend::NativeOptionValue;

struct FileCloser
{
  void operator()(FILE* f) const noexcept
  {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    (void)std::fclose(f);
  }
};

/// One native parameter and the value the test options must leave on it.
struct Expect
{
  std::string_view name;
  NativeValue value;
};

/// Per-solver native names of the options the test sets.
struct NativeNames
{
  /// threads 3, presolve off, time limit 123, optimal_eps 2e-8,
  /// feasible_eps 3e-8, mip_gap 0.0125 (MIP solvers), algorithm dual,
  /// output off, plus fixed plugin settings.
  std::vector<Expect> options;
  /// The feasibility tolerance once a robust solve is engaged (× 10).
  Expect robust;
  /// The output switch once `open_log(level 1)` is in force.
  Expect open_log;
};

/// Expect of @p name / @p value (named, for the tables below).
[[nodiscard]] Expect ex(std::string_view name, NativeValue value)
{
  return Expect {
      .name = name,
      .value = std::move(value),
  };
}

[[nodiscard]] std::optional<NativeNames> native_names(std::string_view solver)
{
  using I = std::int64_t;
  if (solver == "cplex") {
    return NativeNames {
        .options =
            {
                ex("CPXPARAM_Threads", I {3}),
                ex("CPXPARAM_Preprocessing_Presolve", I {0}),
                ex("CPXPARAM_TimeLimit", 123.0),
                ex("CPXPARAM_Simplex_Tolerances_Optimality", 2e-8),
                ex("CPXPARAM_Simplex_Tolerances_Feasibility", 3e-8),
                ex("CPXPARAM_MIP_Tolerances_MIPGap", 0.0125),
                ex("CPXPARAM_LPMethod", I {2}),  // CPX_ALG_DUAL
                ex("CPXPARAM_ScreenOutput", I {0}),
                ex("CPXPARAM_Output_CloneLog", I {-1}),
            },
        .robust = ex("CPXPARAM_Simplex_Tolerances_Feasibility", 3e-7),
        .open_log = ex("CPXPARAM_ScreenOutput", I {1}),
    };
  }
  if (solver == "highs") {
    return NativeNames {
        .options =
            {
                ex("threads", I {3}),
                ex("presolve", std::string {"off"}),
                ex("time_limit", 123.0),
                ex("dual_feasibility_tolerance", 2e-8),
                ex("primal_feasibility_tolerance", 3e-8),
                ex("mip_rel_gap", 0.0125),
                ex("solver", std::string {"simplex"}),
                ex("simplex_strategy", I {1}),
                ex("output_flag", false),
                ex("log_to_console", false),
                ex("small_matrix_value", 1e-12),
            },
        .robust = ex("primal_feasibility_tolerance", 3e-7),
        .open_log = ex("output_flag", true),
    };
  }
  if (solver == "gurobi") {
    return NativeNames {
        .options =
            {
                ex("Threads", I {3}),
                ex("Presolve", I {0}),
                ex("TimeLimit", 123.0),
                ex("OptimalityTol", 2e-8),
                ex("FeasibilityTol", 3e-8),
                ex("MIPGap", 0.0125),
                ex("Method", I {1}),
                ex("OutputFlag", I {0}),
            },
        .robust = ex("FeasibilityTol", 3e-7),
        .open_log = ex("OutputFlag", I {1}),
    };
  }
  if (solver == "mindopt") {
    return NativeNames {
        .options =
            {
                ex("NumThreads", I {3}),
                ex("Presolve", I {0}),
                ex("MaxTime", 123.0),
                ex("SPX/DualTolerance", 2e-8),
                ex("SPX/PrimalTolerance", 3e-8),
                ex("MIP/GapRel", 0.0125),
                ex("Method", I {1}),
                ex("OutputFlag", I {0}),
            },
        .robust = ex("SPX/PrimalTolerance", 3e-7),
        .open_log = ex("OutputFlag", I {1}),
    };
  }
  if (solver == "clp" || solver == "cbc") {
    NativeNames names {
        .options =
            {
                ex("OsiDoPresolveInInitial", false),
                ex("OsiDualTolerance", 2e-8),
                ex("OsiPrimalTolerance", 3e-8),
                ex("OsiDoDualInInitial", true),
                ex("OsiDoDualInResolve", true),
                ex("OsiNameDiscipline", I {0}),
                ex("log_level", I {0}),
            },
        .robust = ex("OsiPrimalTolerance", 3e-7),
        .open_log = ex("log_level", I {1}),
    };
    if (solver == "cbc") {
      names.options.push_back(ex("cbc_allowable_fraction_gap", 0.0125));
    }
    return names;
  }
  return std::nullopt;
}

[[nodiscard]] SolverOptions test_options()
{
  SolverOptions so;
  so.algorithm = LPAlgo::dual;
  so.threads = 3;
  so.presolve = false;
  so.time_limit = 123.0;
  so.optimal_eps = 2e-8;
  so.feasible_eps = 3e-8;
  so.mip_gap = 0.0125;
  return so;
}

/// min x + y  s.t.  x + y >= 2,  x, y >= 0   (optimum 2).
void load_lp2(SolverBackend& backend)
{
  const double inf = backend.infinity();
  const std::array<int, 3> matbeg {
      0,
      1,
      2,
  };
  const std::array<int, 2> matind {
      0,
      0,
  };
  const std::array<double, 2> matval {
      1.0,
      1.0,
  };
  const std::array<double, 2> collb {
      0.0,
      0.0,
  };
  const std::array<double, 2> colub {
      inf,
      inf,
  };
  const std::array<double, 2> obj {
      1.0,
      1.0,
  };
  const std::array<double, 1> rowlb {2.0};
  const std::array<double, 1> rowub {inf};
  backend.load_problem(2,
                       1,
                       matbeg.data(),
                       matind.data(),
                       matval.data(),
                       collb.data(),
                       colub.data(),
                       obj.data(),
                       rowlb.data(),
                       rowub.data());
}

void check_expect(const SolverBackend& backend,
                  const Expect& e,
                  std::string_view solver,
                  std::string_view stage)
{
  const auto got = backend.get_native_option(e.name);
  INFO(solver << " " << stage << ": " << e.name << " = " << native_text(got)
              << ", want " << native_text(e.value));
  CHECK(native_equals(got, e.value));
}

void check_options(const SolverBackend& backend,
                   const NativeNames& names,
                   std::string_view solver,
                   std::string_view stage)
{
  for (const auto& e : names.options) {
    check_expect(backend, e, solver, stage);
  }
  if (solver == "clp" || solver == "cbc") {
    // CLP keeps the time limit as a CPU-time deadline (123 s + the process
    // CPU time when it was set), so check the window, not the value.
    const double deadline = solver_test::native_num(
        backend.get_native_option("clp_maximum_seconds"));
    const double cpu_now =
        static_cast<double>(std::clock()) / static_cast<double>(CLOCKS_PER_SEC);
    INFO(solver << " " << stage << ": clp_maximum_seconds = " << deadline
                << ", process CPU " << cpu_now << " s");
    CHECK(deadline >= 123.0);
    CHECK(deadline <= 123.0 + cpu_now + 1.0);
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "Solver options survive load_problem and clone (native read-back)"
    * doctest::test_suite("solver_matrix"))
{
  for (const auto& solver : solver_test::sweep_solvers({"cuopt", "scip"})) {
    const auto names = native_names(solver);
    if (!names.has_value()) {
      continue;  // a plugin this test has no native names for
    }
    CAPTURE(solver);
    const bool ran = solver_test::run_or_skip_license(
        [&]
        {
          auto backend = SolverRegistry::instance().create(solver);
          REQUIRE(backend != nullptr);
          backend->apply_options(test_options());
          check_options(*backend, *names, solver, "after apply_options");

          load_lp2(*backend);
          check_options(*backend, *names, solver, "after load_problem");
          // Options applied once the model exists (the usual order).
          backend->apply_options(test_options());
          load_lp2(*backend);
          check_options(*backend, *names, solver, "after a second load");
          backend->initial_solve();
          CHECK(backend->is_proven_optimal());
          CHECK(backend->obj_value() == doctest::Approx(2.0));
          check_options(*backend, *names, solver, "after a solve");

          SUBCASE("a clone carries the caller's options")
          {
            const auto copy = backend->clone();
            REQUIRE(copy != nullptr);
            check_options(*copy, *names, solver, "clone");
            copy->initial_solve();
            CHECK(copy->is_proven_optimal());
            check_options(*copy, *names, solver, "clone after a solve");
          }

          SUBCASE("an engaged robust solve survives a reload")
          {
            backend->engage_robust_solve();
            check_expect(*backend, names->robust, solver, "engaged");
            load_lp2(*backend);
            check_expect(*backend, names->robust, solver, "engaged + load");
            backend->initial_solve();
            CHECK(backend->is_proven_optimal());
            backend->disengage_robust_solve();
            check_options(*backend, *names, solver, "disengaged");
          }

          SUBCASE("an open log survives a reload; a closed one stays closed")
          {
            // OSI writes to the caller's FILE*; the others ignore it.
            const std::unique_ptr<FILE, FileCloser> log {std::tmpfile()};
            REQUIRE(log != nullptr);
            backend->open_log(log.get(), 1);
            check_expect(*backend, names->open_log, solver, "open");
            load_lp2(*backend);
            check_expect(*backend, names->open_log, solver, "open + load");
            backend->close_log();
            load_lp2(*backend);
            check_options(*backend, *names, solver, "closed + load");
          }

          SUBCASE("unknown name: nullopt; native_int_param wraps it")
          {
            CHECK_FALSE(
                backend->get_native_option("no_such_option_xyz").has_value());
            CHECK_FALSE(
                backend->native_int_param("no_such_option_xyz").has_value());
            for (const auto& e : names->options) {
              const auto* i = std::get_if<std::int64_t>(&e.value);
              if (i != nullptr) {
                INFO(solver << ": " << e.name);
                CHECK(backend->native_int_param(e.name).value_or(-999)
                      == static_cast<int>(*i));
              } else {
                INFO(solver << ": " << e.name << " is not an integer");
                CHECK_FALSE(backend->native_int_param(e.name).has_value());
              }
            }
          }
        });
    if (!ran) {
      MESSAGE(solver << ": skipped (license)");
    }
  }
}
