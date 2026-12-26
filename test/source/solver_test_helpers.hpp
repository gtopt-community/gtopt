// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file solver_test_helpers.hpp
 * @brief Test-only helpers for adapting assertions to the active solver.
 *
 * gtopt's unit tests run against whatever backend `GTOPT_SOLVER` selects.
 * Most backends are exact simplex/barrier solvers, but cuOpt is a GPU
 * first-order (PDLP/concurrent) solver: it returns interior points rather
 * than exact vertex duals and exposes no basis, and its branch-and-bound is
 * not bit-exact.  These helpers let tests (a) skip precise dual/basis
 * assertions under a first-order default solver and (b) pin an available
 * exact MIP solver for unit-commitment fixtures instead of hard-coding one.
 */
#pragma once

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <format>
#include <initializer_list>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/planning.hpp>
#include <gtopt/solver_registry.hpp>

namespace gtopt::solver_test
{

/// True when a solver failure message indicates a license / licensed-
/// environment problem (e.g. MindOpt `MDOstartenv rc=-10: License is not
/// valid`, Gurobi `no license file found`).  Licensed backends can vanish
/// transiently even after plugin validation succeeded (license-daemon
/// hiccups under parallel test load), so all-solver sweeps treat this as
/// "skip that solver", never "fail the test".  Anything else must still
/// fail loudly.
[[nodiscard]] inline bool is_license_failure(std::string_view message)
{
  return message.contains("icense");
}

[[nodiscard]] inline bool is_license_failure(const std::exception& ex)
{
  return is_license_failure(std::string_view {ex.what()});
}

/// True when the process-default solver (honouring `GTOPT_SOLVER`) is a GPU
/// first-order solver — currently only cuOpt.  Such solvers do not return
/// exact simplex vertex duals or a basis, so tests that assert on precise
/// dual/basis values must skip under them.
[[nodiscard]] inline bool default_is_first_order()
{
  return SolverRegistry::instance().default_solver() == "cuopt";
}

/// First available EXACT MIP solver by priority, or "" if none is loaded.
/// cuOpt is excluded on purpose — its GPU branch-and-bound is not bit-exact,
/// so unit-commitment fixtures that need deterministic integer results pin
/// one of these regardless of the ambient `GTOPT_SOLVER`.
[[nodiscard]] inline std::string first_mip_solver()
{
  auto& reg = SolverRegistry::instance();
  for (const auto* name :
       {"cplex", "highs", "scip", "mindopt", "cbc", "gurobi"})
  {
    if (reg.supports_mip(name)) {
      return name;
    }
  }
  return {};
}

/// One loaded solver per value of its infinity: 1e20 (CPLEX, MindOpt), 1e30
/// (CBC, CLP) and IEEE inf (HiGHS).  A `LinearProblem` stores an open bound
/// as that number, so code that reads a bound back and compares it with
/// `DblMax` is right under HiGHS and wrong under the others.
[[nodiscard]] inline std::vector<std::string> infinity_solvers()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  std::vector<std::string> out;
  for (const auto& same : {std::vector {"cplex", "mindopt"},
                           std::vector {"cbc", "clp"},
                           std::vector {"highs"}})
  {
    const auto it = std::ranges::find_if(
        same, [&](const char* name) { return reg.has_solver(name); });
    if (it != same.end()) {
      out.emplace_back(*it);
    }
  }
  return out;
}

/// `planning` pinned to `first_mip_solver()` when the ambient default
/// solver (`GTOPT_SOLVER`, e.g. clp in CI) cannot handle integer columns;
/// unchanged otherwise, so LP-only fixtures keep the ambient solver.
[[nodiscard]] inline Planning with_mip_solver(Planning planning)
{
  auto& reg = SolverRegistry::instance();
  if (planning.options.lp_matrix_options.solver_name.empty()
      && !reg.supports_mip(reg.default_solver()))
  {
    planning.options.lp_matrix_options.solver_name = first_mip_solver();
  }
  return planning;
}

/// Run `body` for solver `name`; returns true when it ran to completion,
/// false when it was skipped because the backend failed to START with a
/// license error (see is_license_failure).  Any other exception — including
/// doctest assertion failures — propagates.
template<typename Body>
[[nodiscard]] inline bool run_or_skip_license(Body&& body)
{
  try {
    std::forward<Body>(body)();
    return true;
  } catch (const std::exception& e) {
    if (!is_license_failure(e)) {
      throw;
    }
    return false;
  }
}

/// Loaded MIP-capable solvers whose branch-and-bound is bit-exact.  cuOpt
/// is excluded: its GPU branch-and-bound is not deterministic (same reason
/// it is excluded from `first_mip_solver()`).  The SIGSEGV once blamed on
/// its logger was std::format symbol interposition, fixed by the
/// executable export whitelist (internal #1086).  The all-solver MIP sweep
/// `sweep_mip_solvers()` does include cuOpt (internal #1095).
[[nodiscard]] inline std::vector<std::string> exact_mip_solvers()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  std::vector<std::string> result;
  for (const auto& name : reg.available_solvers()) {
    if (name != "cuopt" && reg.supports_mip(name)) {
      result.push_back(name);
    }
  }
  return result;
}

/// Environment variable selecting the solvers of an all-solver sweep
/// (`sweep_solvers()` / `sweep_mip_solvers()`):
///  - `all`: every loaded candidate (the full matrix; the nightly sets it);
///  - `a,b,...`: the loaded candidates named in the list; a named solver
///    whose plugin is not loaded throws (the sweep fails, never passes
///    with nothing run);
///  - unset / empty: ONE solver — `$GTOPT_SOLVER` when set, non-empty and
///    a candidate, else the first candidate by the registry priority
///    (cplex > highs > mindopt > cbc > clp > others).  Dev hosts get
///    CPLEX, the GitHub CI (`GTOPT_SOLVER=highs`) gets HiGHS.
inline constexpr const char* test_solvers_env = "GTOPT_TEST_SOLVERS";

/// `select_sweep_solvers` mode, parsed from `$GTOPT_TEST_SOLVERS`.
struct SweepSelection
{
  bool all {false};
  std::vector<std::string> names;  ///< explicit list (empty: default pick)
};

[[nodiscard]] inline SweepSelection sweep_selection_from_env()
{
  const char* env = std::getenv(test_solvers_env);
  if (env == nullptr || *env == '\0') {
    return {};
  }
  const std::string_view value {env};
  if (value == "all") {
    return {
        .all = true,
        .names = {},
    };
  }
  SweepSelection sel;
  for (const auto part : value | std::views::split(',')) {
    auto name = std::string(std::string_view(part));
    std::erase(name, ' ');
    if (!name.empty()) {
      sel.names.push_back(std::move(name));
    }
  }
  return sel;
}

/// Solvers an all-solver sweep runs: the loaded solvers accepted by
/// `keep`, narrowed by `$GTOPT_TEST_SOLVERS` (see `test_solvers_env`).
/// The default single pick avoids `load_all_plugins()` when the default
/// solver is accepted (probing every plugin costs ~2 s per process).
template<typename Keep>
[[nodiscard]] std::vector<std::string> select_sweep_solvers(const Keep& keep)
{
  auto& reg = SolverRegistry::instance();
  const auto sel = sweep_selection_from_env();

  if (!sel.all && sel.names.empty()) {
    // Default: one solver.  default_solver() honours a non-empty
    // $GTOPT_SOLVER and otherwise the plugin priority.
    std::string preferred;
    try {
      preferred = std::string {reg.default_solver()};
    } catch (const std::exception&) {
      preferred.clear();  // no default solver: full scan below
    }
    if (!preferred.empty() && keep(preferred)) {
      return {preferred};
    }
  }

  reg.load_all_plugins();
  std::vector<std::string> loaded;
  for (const auto& name : reg.available_solvers()) {
    if (std::ranges::find(loaded, name) == loaded.end() && keep(name)) {
      loaded.push_back(name);
    }
  }

  if (sel.all) {
    return loaded;
  }
  if (!sel.names.empty()) {
    // An explicit list is a request to test THOSE solvers: one that is not
    // loaded (missing, failed validation, build-tag mismatch) fails the
    // sweep instead of silently running nothing.  A solver
    // that is loaded but not a candidate of this sweep (`keep`) is skipped.
    const auto available = reg.available_solvers();
    for (const auto& name : sel.names) {
      if (std::ranges::find(available, name) == available.end()) {
        throw std::runtime_error(std::format(
            "{}={} names solver '{}', but its plugin is not loaded (not "
            "installed, failed validation, or a build-tag mismatch with this "
            "test binary)",
            test_solvers_env,
            std::getenv(test_solvers_env),
            name));
      }
    }
    std::vector<std::string> out;
    for (const auto& name : sel.names) {
      if (std::ranges::find(loaded, name) != loaded.end()
          && std::ranges::find(out, name) == out.end())
      {
        out.push_back(name);
      }
    }
    return out;
  }
  // Default pick, when the default solver is not a candidate (e.g. clp for
  // a MIP sweep): the first candidate by priority, then any other.
  for (const auto* name :
       {"cplex", "highs", "mindopt", "cbc", "clp", "scip", "gurobi"})
  {
    if (std::ranges::find(loaded, name) != loaded.end()) {
      return {name};
    }
  }
  if (!loaded.empty()) {
    return {loaded.front()};
  }
  return {};
}

/// All-solver sweep over every loaded solver (LP or MIP), narrowed by
/// `$GTOPT_TEST_SOLVERS`; `exclude` drops named backends.
[[nodiscard]] inline std::vector<std::string> sweep_solvers(
    std::initializer_list<std::string_view> exclude = {})
{
  return select_sweep_solvers(
      [&](const std::string& name)
      { return std::ranges::find(exclude, name) == exclude.end(); });
}

/// MIP sweep: every loaded MIP-capable solver, cuOpt included
/// (internal #1095), minus `exclude`, narrowed by `$GTOPT_TEST_SOLVERS`.
/// cuOpt is never the ambient default (opt-in plugin), so it only runs
/// under `GTOPT_TEST_SOLVERS=all|cuopt` or `GTOPT_SOLVER=cuopt` on a GPU
/// host.  Fixtures it cannot run pass `{"cuopt"}` in `exclude` with the
/// reason next to the call.
[[nodiscard]] inline std::vector<std::string> sweep_mip_solvers(
    std::initializer_list<std::string_view> exclude = {})
{
  auto& reg = SolverRegistry::instance();
  return select_sweep_solvers(
      [&](const std::string& name)
      {
        return std::ranges::find(exclude, name) == exclude.end()
            && reg.supports_mip(name);
      });
}

}  // namespace gtopt::solver_test
