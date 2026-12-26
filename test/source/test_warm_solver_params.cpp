// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_warm_solver_params.cpp
 * @brief     Warm / cold solver parameter profiles and dual pricing
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `SolverOptions::overlay` dropped `advanced_basis`, and
 * every `LinearInterface` solve builds its options as
 * `optimal_options().overlay(user)`, so the SDDP warm aperture re-solves
 * never reached the backend's warm path — the `cplex_warmstart.prm` /
 * `highs_warmstart.opts` sibling (e.g. `CPXPARAM_Simplex_DGradient 5`)
 * was never applied.  These tests pin that the warm sibling reaches
 * every warm re-solve (live LP, aperture clone, low_memory reload) and
 * never a cold one, the typed `dual_pricing` option on both, the
 * once-per-profile-switch parameter application on CPLEX, the seeded
 * forward profile (`forward_param_profile`), and the option plumbing.
 *
 * Runs on HiGHS and on CPLEX when its plugin is available; the parameter
 * is read back from the solver (`native_int_param`).
 */

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/low_memory_snapshot.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace warm_params_test
{
namespace
{

/// The solver sweep (`$GTOPT_SOLVER` / `GTOPT_TEST_SOLVERS`), narrowed to
/// the backends whose dual-pricing parameter these tests read back.
[[nodiscard]] std::vector<std::string> solvers_under_test()
{
  auto out = gtopt::solver_test::sweep_solvers();
  std::erase_if(out,
                [](const std::string& name)
                { return name != "highs" && name != "cplex"; });
  return out;
}

/// The solver's own name and values of the dual pricing parameter.
struct PricingParam
{
  std::string_view name;
  int automatic;
  int devex;
  int steepest;
};

[[nodiscard]] PricingParam pricing_param(std::string_view solver)
{
  if (solver == "cplex") {
    return {
        .name = "CPXPARAM_Simplex_DGradient",
        .automatic = 0,
        .devex = 5,
        .steepest = 2,
    };
  }
  return {
      .name = "simplex_dual_edge_weight_strategy",
      .automatic = -1,
      .devex = 1,
      .steepest = 2,
  };
}

/// A case directory holding `cplex.prm` (the `param_file`) and the warm
/// siblings, each setting the dual pricing to devex — the issue's file.
struct ParamDir
{
  std::filesystem::path dir;

  explicit ParamDir(std::string_view tag,
                    std::string_view main_extra = {},
                    bool with_warm = true)
      : dir(gtopt::test::unique_test_dir(tag))
  {
    {
      std::ofstream f {dir / "cplex.prm"};
      f << "CPLEX Parameter File Version 22.1.1.0\n";
      f << "CPXPARAM_MIP_Cuts_Gomory 2\n";
      f << main_extra;
    }
    if (with_warm) {
      std::ofstream f {dir / "cplex_warmstart.prm"};
      f << "CPLEX Parameter File Version 22.1.1.0\n";
      f << "CPXPARAM_Advance 1\n";
      f << "CPXPARAM_Simplex_DGradient 5\n";
      std::ofstream h {dir / "highs_warmstart.opts"};
      h << "simplex_dual_edge_weight_strategy = 1\n";
    }
  }
  ParamDir(const ParamDir&) = delete;
  ParamDir& operator=(const ParamDir&) = delete;
  ParamDir(ParamDir&&) = delete;
  ParamDir& operator=(ParamDir&&) = delete;
  ~ParamDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  [[nodiscard]] std::string param_file() const
  {
    return (dir / "cplex.prm").string();
  }
};

/// min x + 2y  s.t.  x + y >= 1,  x - y <= 0.5,  x, y in [0, 10].
/// Optimum 1.25 at (0.75, 0.25).
struct WarmLp
{
  ColIndex x {};
  ColIndex y {};

  void add_to(LinearInterface& li)
  {
    x = li.add_col(SparseCol {
        .uppb = 10.0,
        .cost = 1.0,
    });
    y = li.add_col(SparseCol {
        .uppb = 10.0,
        .cost = 2.0,
    });
    SparseRow r1;
    r1[x] = 1.0;
    r1[y] = 1.0;
    r1.lowb = 1.0;
    r1.uppb = LinearProblem::DblMax;
    (void)li.add_row(r1);
    SparseRow r2;
    r2[x] = 1.0;
    r2[y] = -1.0;
    r2.lowb = -LinearProblem::DblMax;
    r2.uppb = 0.5;
    (void)li.add_row(r2);
  }
};

[[nodiscard]] SolverOptions cold_options(const std::string& param_file)
{
  SolverOptions o;
  o.algorithm = LPAlgo::dual;
  o.threads = 1;
  o.param_file = param_file;
  return o;
}

/// The SDDP aperture warm re-solve options (`sddp_aperture.cpp`).
[[nodiscard]] SolverOptions warm_options(const std::string& param_file)
{
  auto o = cold_options(param_file);
  o.advanced_basis = true;
  o.presolve = false;
  return o;
}

[[nodiscard]] int read_param(const LinearInterface& li, std::string_view name)
{
  return li.solver_int_param(name).value_or(-999);
}

}  // namespace
}  // namespace warm_params_test

using namespace warm_params_test;

// ── Regression: the original bug ──────────────────────────────────────────

TEST_CASE("SolverOptions overlay keeps advanced_basis (#973)")  // NOLINT
{
  SolverOptions backend;
  backend.algorithm = LPAlgo::barrier;
  SolverOptions user;
  user.advanced_basis = true;
  user.algorithm = LPAlgo::dual;
  backend.overlay(user);
  CHECK(backend.advanced_basis);
  CHECK(backend.algorithm == LPAlgo::dual);

  // An unset (false) request never clears the base.
  SolverOptions base;
  base.advanced_basis = true;
  base.overlay(SolverOptions {});
  CHECK(base.advanced_basis);
}

TEST_CASE(  // NOLINT
    "Warm param file reaches LinearInterface warm re-solves, not cold ones"
    * doctest::test_suite("solver_matrix"))
{
  for (const auto& solver : solvers_under_test()) {
    CAPTURE(solver);
    const ParamDir pd {"warm_param_file_" + solver};
    const auto pp = pricing_param(solver);
    LinearInterface li(solver);
    WarmLp lp;
    lp.add_to(li);

    REQUIRE(li.initial_solve(cold_options(pd.param_file())).has_value());
    REQUIRE(li.is_optimal());
    CHECK(read_param(li, pp.name) == pp.automatic);

    // Aperture-style bound delta + warm re-solve: the effective options
    // carry advanced_basis to the backend, which loads the sibling.
    li.set_col_low(lp.x, 0.9);
    REQUIRE(li.resolve(warm_options(pd.param_file())).has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.last_solver_options().advanced_basis);
    CHECK(read_param(li, pp.name) == pp.devex);
    CHECK(li.get_obj_value() == doctest::Approx(0.9 + (2.0 * 0.4)));

    // Back to a cold solve: the warm-only key is undone.
    li.set_col_low(lp.x, 0.0);
    REQUIRE(li.resolve(cold_options(pd.param_file())).has_value());
    CHECK(li.is_optimal());
    CHECK_FALSE(li.last_solver_options().advanced_basis);
    CHECK(read_param(li, pp.name) == pp.automatic);
  }
}

TEST_CASE("Warm param file reaches an aperture clone"  // NOLINT
          * doctest::test_suite("solver_matrix"))  // NOLINT
{
  for (const auto& solver : solvers_under_test()) {
    CAPTURE(solver);
    const ParamDir pd {"warm_param_clone_" + solver};
    const auto pp = pricing_param(solver);
    LinearInterface li(solver);
    WarmLp lp;
    lp.add_to(li);
    REQUIRE(li.initial_solve(cold_options(pd.param_file())).has_value());

    // The aperture chain: clone, cold first solve, warm re-solves.
    auto clone = li.clone();
    REQUIRE(clone.resolve(cold_options(pd.param_file())).has_value());
    CHECK(read_param(clone, pp.name) == pp.automatic);
    for (const double low : {0.8, 0.9, 1.0}) {
      clone.set_col_low(lp.x, low);
      REQUIRE(clone.resolve(warm_options(pd.param_file())).has_value());
      CHECK(clone.is_optimal());
      CHECK(read_param(clone, pp.name) == pp.devex);
    }
    // The source LP keeps its cold profile.
    CHECK(read_param(li, pp.name) == pp.automatic);
  }
}

TEST_CASE(
    "Warm param file reaches a warm solve after a low_memory reload"  // NOLINT
    * doctest::test_suite("solver_matrix"))
{
  for (const auto& solver : solvers_under_test()) {
    CAPTURE(solver);
    const ParamDir pd {"warm_param_lowmem_" + solver};
    const auto pp = pricing_param(solver);

    LinearProblem lp {"warm_lowmem"};
    const auto x = lp.add_col(SparseCol {
        .uppb = 10.0,
        .cost = 1.0,
    });
    const auto y = lp.add_col(SparseCol {
        .uppb = 10.0,
        .cost = 2.0,
    });
    auto r1 = SparseRow {};
    r1[x] = 1.0;
    r1[y] = 1.0;
    r1.lowb = 1.0;
    r1.uppb = LinearProblem::DblMax;
    (void)lp.add_row(std::move(r1));
    auto flat = lp.flatten({});

    LinearInterface li(solver);
    li.set_low_memory(LowMemoryMode::compress);
    li.load_flat(flat);
    li.save_snapshot(flat);
    li.save_base_numrows();
    REQUIRE(li.initial_solve(cold_options(pd.param_file())).has_value());
    REQUIRE(li.is_optimal());

    // Drop the backend: the next solve reconstructs a fresh one (a new
    // CPLEX env), which must still get the cold / warm profiles.
    li.release_backend();
    REQUIRE(li.resolve(cold_options(pd.param_file())).has_value());
    CHECK(li.is_optimal());
    CHECK(read_param(li, pp.name) == pp.automatic);
    li.set_col_low(x, 0.5);
    REQUIRE(li.resolve(warm_options(pd.param_file())).has_value());
    CHECK(li.is_optimal());
    CHECK(read_param(li, pp.name) == pp.devex);
  }
}

// ── Typed dual pricing ────────────────────────────────────────────────────

TEST_CASE("dual_pricing reaches cold and warm solves"  // NOLINT
          * doctest::test_suite("solver_matrix"))  // NOLINT
{
  for (const auto& solver : solvers_under_test()) {
    CAPTURE(solver);
    const auto pp = pricing_param(solver);
    // No warm sibling: the typed value is all there is.
    const ParamDir pd {"dual_pricing_" + solver, {}, /*with_warm=*/false};
    LinearInterface li(solver);
    WarmLp lp;
    lp.add_to(li);

    auto cold = cold_options(pd.param_file());
    cold.dual_pricing = DualPricing::steepest;
    REQUIRE(li.initial_solve(cold).has_value());
    CHECK(li.is_optimal());
    CHECK(read_param(li, pp.name) == pp.steepest);

    auto warm = warm_options(pd.param_file());
    warm.dual_pricing = DualPricing::devex;
    li.set_col_low(lp.x, 0.9);
    REQUIRE(li.resolve(warm).has_value());
    CHECK(li.is_optimal());
    CHECK(read_param(li, pp.name) == pp.devex);

    // Unset: back to the solver default (no residue from the bundle above).
    li.set_col_low(lp.x, 0.0);
    REQUIRE(li.resolve(cold_options(pd.param_file())).has_value());
    CHECK(read_param(li, pp.name) == pp.automatic);

    // Without any param file too.
    LinearInterface plain(solver);
    WarmLp lp2;
    lp2.add_to(plain);
    SolverOptions dev;
    dev.algorithm = LPAlgo::dual;
    dev.dual_pricing = DualPricing::devex;
    REQUIRE(plain.initial_solve(dev).has_value());
    CHECK(read_param(plain, pp.name) == pp.devex);
    dev.dual_pricing.reset();
    REQUIRE(plain.resolve(dev).has_value());
    CHECK(read_param(plain, pp.name) == pp.automatic);
  }
}

TEST_CASE("Warm sibling wins over the typed dual_pricing"  // NOLINT
          * doctest::test_suite("solver_matrix"))  // NOLINT
{
  for (const auto& solver : solvers_under_test()) {
    CAPTURE(solver);
    const auto pp = pricing_param(solver);
    const ParamDir pd {"dual_pricing_sibling_" + solver};
    LinearInterface li(solver);
    WarmLp lp;
    lp.add_to(li);
    REQUIRE(li.initial_solve(cold_options(pd.param_file())).has_value());
    auto warm = warm_options(pd.param_file());
    warm.dual_pricing = DualPricing::steepest;
    li.set_col_low(lp.x, 0.9);
    REQUIRE(li.resolve(warm).has_value());
    CHECK(read_param(li, pp.name) == pp.devex);  // the file's value
  }
}

// ── HiGHS: initial dual pricing weights of a warm solve ───────────────────

namespace warm_params_test
{
namespace
{

constexpr std::string_view k_highs_initial_weights =
    "dual_steepest_edge_initial_weights";
constexpr std::string_view k_highs_edge_weights =
    "simplex_dual_edge_weight_strategy";

/// The pricing a HiGHS warm solve from a set basis was given: the fork
/// option `dual_steepest_edge_initial_weights` when the loaded libhighs
/// has it (2 = Devex when no weights are known, pricing strategy left
/// at the HiGHS choice), else the Devex pricing strategy itself.
void check_highs_warm_devex(const LinearInterface& li)
{
  if (li.solver_int_param(k_highs_initial_weights).has_value()) {
    CHECK(read_param(li, k_highs_initial_weights) == 2);
    CHECK(read_param(li, k_highs_edge_weights) == -1);
  } else {
    CHECK(read_param(li, k_highs_edge_weights) == 1);
  }
}

/// No warm Devex default: exact initial weights, the HiGHS choice.
void check_highs_exact(const LinearInterface& li)
{
  if (li.solver_int_param(k_highs_initial_weights).has_value()) {
    CHECK(read_param(li, k_highs_initial_weights) == 0);
  }
  CHECK(read_param(li, k_highs_edge_weights) == -1);
}

}  // namespace
}  // namespace warm_params_test

TEST_CASE(  // NOLINT
    "HiGHS warm solve from a set basis skips the exact initial DSE weights")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    return;
  }
  // No param file: no warm sibling, only the in-code warm defaults.
  SolverOptions cold;
  cold.algorithm = LPAlgo::dual;
  cold.threads = 1;
  auto warm = cold;
  warm.advanced_basis = true;
  warm.presolve = false;

  LinearInterface li("highs");
  WarmLp lp;
  lp.add_to(li);
  REQUIRE(li.initial_solve(cold).has_value());
  REQUIRE(li.is_optimal());
  check_highs_exact(li);
  const auto basis = li.get_basis().value_or(Basis {});
  REQUIRE_FALSE(basis.empty());

  SUBCASE("live LP: warm re-solve, then back to cold")
  {
    li.set_col_low(lp.x, 0.9);
    REQUIRE(li.resolve(warm).has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.get_obj_value() == doctest::Approx(0.9 + (2.0 * 0.4)));
    check_highs_warm_devex(li);

    li.set_col_low(lp.x, 0.0);
    REQUIRE(li.resolve(cold).has_value());
    CHECK(li.get_obj_value() == doctest::Approx(1.25));
    check_highs_exact(li);
  }

  SUBCASE("fresh clone seeded with set_basis (aperture chain start)")
  {
    auto clone = li.clone();
    clone.set_col_low(lp.x, 0.9);
    REQUIRE(clone.set_basis(basis));
    REQUIRE(clone.resolve(warm).has_value());
    REQUIRE(clone.is_optimal());
    CHECK(clone.get_obj_value() == doctest::Approx(0.9 + (2.0 * 0.4)));
    check_highs_warm_devex(clone);
    // The source LP keeps its cold profile.
    check_highs_exact(li);
  }

  SUBCASE("an explicit dual_pricing wins (auto = exact weights)")
  {
    auto warm_auto = warm;
    warm_auto.dual_pricing = DualPricing::automatic;
    li.set_col_low(lp.x, 0.9);
    REQUIRE(li.set_basis(basis));
    REQUIRE(li.resolve(warm_auto).has_value());
    REQUIRE(li.is_optimal());
    check_highs_exact(li);

    auto warm_steep = warm;
    warm_steep.dual_pricing = DualPricing::steepest;
    li.set_col_low(lp.x, 0.95);
    REQUIRE(li.resolve(warm_steep).has_value());
    CHECK(read_param(li, k_highs_edge_weights) == 2);
    if (li.solver_int_param(k_highs_initial_weights).has_value()) {
      CHECK(read_param(li, k_highs_initial_weights) == 0);
    }
  }
}

// ── Parameter application count (owner: no per-solve reset) ──────────────

TEST_CASE("A warm aperture chain switches the parameter profile once")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("cplex")) {
    return;  // only CPLEX skips identical bundles (HiGHS setters are cheap)
  }
  const ParamDir pd {"param_count_cplex"};
  LinearInterface li("cplex");
  WarmLp lp;
  lp.add_to(li);
  REQUIRE(li.initial_solve(cold_options(pd.param_file())).has_value());
  const auto before = li.solver_param_stats();
  CHECK(before.applies >= 1);

  constexpr int n_warm = 6;
  for (int k = 0; k < n_warm; ++k) {
    li.set_col_low(lp.x, 0.5 + (0.05 * k));
    REQUIRE(li.resolve(warm_options(pd.param_file())).has_value());
    CHECK(li.is_optimal());
  }
  const auto after = li.solver_param_stats();
  // cold -> warm: one profile switch (one reset + apply); the other
  // n_warm - 1 identical warm bundles write nothing.
  CHECK(after.applies - before.applies == 1);
  CHECK(after.resets - before.resets == 1);
  CHECK(after.skips - before.skips == n_warm - 1);
  MESSAGE("CPLEX param applies in a cold + ",
          n_warm,
          "-warm chain: ",
          after.applies,
          " (",
          after.resets,
          " resets, ",
          after.apply_seconds * 1e3,
          " ms total)");
}

// ── Seeded forward solve profile ──────────────────────────────────────────

TEST_CASE("seeded_forward_options: main keeps the pass options")  // NOLINT
{
  SolverOptions fwd;
  fwd.algorithm = LPAlgo::barrier;
  fwd.crossover = CrossoverMode::none;
  fwd.param_file = "solvers/cplex.prm";

  const auto main = seeded_forward_options(fwd, ForwardParamProfile::main);
  CHECK(main == fwd);
  CHECK_FALSE(main.advanced_basis);

  const auto warm = seeded_forward_options(fwd, ForwardParamProfile::warm);
  CHECK(warm.advanced_basis);
  CHECK(warm.algorithm == LPAlgo::dual);
  CHECK_FALSE(warm.presolve);
}

TEST_CASE(  // NOLINT
    "Seeded forward under the main profile reads cplex.prm, not the sibling"
    * doctest::test_suite("solver_matrix"))
{
  for (const auto& solver : solvers_under_test()) {
    CAPTURE(solver);
    const auto pp = pricing_param(solver);
    // The main file pins steepest-edge pricing; the warm sibling devex.
    // The typed forward method (barrier: the backend's optimal default,
    // which the forward pass also uses) wins over a `.prm` LPMethod.
    const ParamDir pd {"fwd_profile_" + solver,
                       "CPXPARAM_Simplex_DGradient 2\n"};
    LinearInterface li(solver);
    WarmLp lp;
    lp.add_to(li);
    SolverOptions fwd;
    fwd.threads = 1;
    fwd.param_file = pd.param_file();
    REQUIRE(li.initial_solve(fwd).has_value());
    const auto cold_method = read_param(li, "CPXPARAM_LPMethod");
    const auto basis = li.get_basis();
    REQUIRE(basis.has_value());

    li.set_col_low(lp.x, 0.9);
    REQUIRE(li.set_basis(*basis));
    REQUIRE(li.resolve(seeded_forward_options(fwd, ForwardParamProfile::main))
                .has_value());
    CHECK(li.is_optimal());
    CHECK_FALSE(li.last_solver_options().advanced_basis);
    if (solver == "cplex") {
      CHECK(read_param(li, pp.name) == pp.steepest);  // cplex.prm, no sibling
      CHECK(read_param(li, "CPXPARAM_LPMethod") == cold_method);
      CHECK(read_param(li, "CPXPARAM_Advance") == 1);  // basis used
    } else {
      CHECK(read_param(li, pp.name) == pp.automatic);  // sibling not read
    }

    li.set_col_low(lp.x, 0.95);
    REQUIRE(li.set_basis(*basis));
    REQUIRE(li.resolve(seeded_forward_options(fwd, ForwardParamProfile::warm))
                .has_value());
    CHECK(li.is_optimal());
    CHECK(read_param(li, pp.name) == pp.devex);  // warm profile: sibling
    if (solver == "cplex") {
      CHECK(read_param(li, "CPXPARAM_LPMethod") == 2);  // dual
    }
  }
}

// ── Option plumbing ───────────────────────────────────────────────────────

TEST_CASE("dual_pricing: defaults, merge, overlay, JSON, --set")  // NOLINT
{
  const SolverOptions so {};
  CHECK_FALSE(so.dual_pricing.has_value());

  SolverOptions dev;
  dev.dual_pricing = DualPricing::devex;
  CHECK_FALSE(so == dev);

  SolverOptions base;
  base.merge(dev);
  CHECK(base.dual_pricing == DualPricing::devex);
  SolverOptions over;
  over.overlay(dev);
  CHECK(over.dual_pricing == DualPricing::devex);
  over.overlay(SolverOptions {});
  CHECK(over.dual_pricing == DualPricing::devex);

  for (const auto* name : {"auto", "dantzig", "devex", "steepest"}) {
    CAPTURE(name);
    const auto json = std::format(R"({{"dual_pricing":"{}"}})", name);
    const auto parsed =
        daw::json::from_json<SolverOptions>(std::string_view {json});
    REQUIRE(parsed.dual_pricing.has_value());
    CHECK(enum_name(parsed.dual_pricing.value_or(DualPricing::automatic))
          == name);
    const auto back =
        daw::json::from_json<SolverOptions>(daw::json::to_json(parsed));
    CHECK(back.dual_pricing == parsed.dual_pricing);
  }
  const auto unset =
      daw::json::from_json<SolverOptions>(std::string_view {"{}"});
  CHECK_FALSE(unset.dual_pricing.has_value());
  CHECK_FALSE(daw::json::from_json<SolverOptions>(daw::json::to_json(unset))
                  .dual_pricing.has_value());

  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  REQUIRE(apply_set_options(
      planning,
      {
          "solver_options.dual_pricing=devex",
          "sddp_options.backward_solver_options.dual_pricing=steepest",
      }));
  CHECK(planning.options.solver_options.dual_pricing == DualPricing::devex);
  CHECK(planning.options.sddp_options.backward_solver_options
            .value_or(SolverOptions {})
            .dual_pricing
        == DualPricing::steepest);
  CHECK_FALSE(
      apply_set_options(planning, {"solver_options.dual_pricing=fastest"}));
}

TEST_CASE(  // NOLINT
    "forward_param_profile / forward_crossover_with_simulation plumbing")
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{"sddp_options":{)"
                        R"("forward_param_profile":"warm",)"
                        R"("forward_crossover_with_simulation":true}}})"});
  const auto& sddp = planning.options.sddp_options;
  CHECK(sddp.forward_param_profile == ForwardParamProfile::warm);
  CHECK(sddp.forward_crossover_with_simulation == true);

  const PlanningOptionsLP lp_opts {planning.options};
  CHECK(lp_opts.sddp_forward_param_profile() == ForwardParamProfile::warm);
  CHECK(lp_opts.sddp_forward_crossover_with_simulation());

  auto defaults = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  const PlanningOptionsLP def_opts {defaults.options};
  // Default `warm` since 2026-12-18 (barrier + crossover once, then a
  // warm dual simplex; test_sddp_forward_warm_guard.cpp).
  CHECK(def_opts.sddp_forward_param_profile() == ForwardParamProfile::warm);
  CHECK(def_opts.sddp_forward_crossover_with_simulation());

  REQUIRE(apply_set_options(
      defaults,
      {
          "sddp_options.forward_param_profile=warm",
          "sddp_options.forward_crossover_with_simulation=true",
      }));
  CHECK(defaults.options.sddp_options.forward_param_profile
        == ForwardParamProfile::warm);
  CHECK(defaults.options.sddp_options.forward_crossover_with_simulation
        == true);
}

// ── Forward crossover policy (training forward vs simulation) ────────────

namespace warm_params_test
{
namespace
{

/// Run SDDP and return whether the log announced @p crossover for the
/// training forward pass, plus the captured log.
[[nodiscard]] bool forward_crossover_logged(Planning planning,
                                            const SDDPOptions& opts,
                                            std::string_view crossover,
                                            std::string_view reason)
{
  const gtopt::test::LogCapture logs {20000};
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  const auto needle =
      std::format("SDDP: forward crossover = {} ({}", crossover, reason);
  return logs.contains(needle);
}

}  // namespace
}  // namespace warm_params_test

TEST_CASE(  // NOLINT
    "Forward crossover: off with apertures, on without (Benders duals)")
{
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 3;
  base.convergence_tol = 1e-3;
  base.enable_api = false;
  base.basis_cross_mode = BasisCrossMode::off;
  // No backward chain seed: an explicit `backward_seed_source = forward`
  // makes the forward cross over for the capture whatever the subcases
  // below set.  That rule has its own subcases at the end.
  base.backward_seed_source = BackwardSeedSource::none;

  SUBCASE("apertures + simulation pass, opt-out => none")
  {
    auto opts = base;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    opts.forward_crossover_with_simulation = false;
    CHECK(forward_crossover_logged(make_2phase_2scenario_planning(),
                                   opts,
                                   "none",
                                   "forward crossover off"));
  }
  SUBCASE("apertures + simulation pass (default) => automatic")
  {
    // forward_crossover_with_simulation defaults to true again (owner
    // 2026-12-08): unset behaves as the explicit true below.
    auto opts = base;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    CHECK(forward_crossover_logged(make_2phase_2scenario_planning(),
                                   opts,
                                   "auto",
                                   "forward crossover on: "
                                   "forward_crossover_with_simulation"));
  }
  SUBCASE("apertures + forward_crossover_with_simulation => automatic")
  {
    auto opts = base;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    opts.forward_crossover_with_simulation = true;
    CHECK(forward_crossover_logged(make_2phase_2scenario_planning(),
                                   opts,
                                   "auto",
                                   "forward crossover on: "
                                   "forward_crossover_with_simulation"));
  }
  SUBCASE("no apertures => automatic, with or without target re-solve")
  {
    for (const bool resolve_target : {true, false}) {
      for (const bool skip_sim : {false, true}) {
        CAPTURE(resolve_target);
        CAPTURE(skip_sim);
        auto opts = base;
        opts.apertures = std::vector<Uid> {};
        opts.backward_resolve_target = resolve_target;
        opts.skip_simulation_pass = skip_sim;
        CHECK(forward_crossover_logged(
            make_3phase_hydro_planning(),
            opts,
            "auto",
            "forward crossover on: plain Benders, no apertures"));
      }
    }
  }
  SUBCASE("apertures + backward_seed_source auto => the opt-out holds")
  {
    // `auto` seeds the backward chain from a vertex the forward has
    // anyway; it never asks the forward pass for one.
    auto opts = base;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    opts.forward_crossover_with_simulation = false;
    opts.backward_seed_source = BackwardSeedSource::automatic;
    CHECK(forward_crossover_logged(make_2phase_2scenario_planning(),
                                   opts,
                                   "none",
                                   "forward crossover off"));
  }
  SUBCASE("apertures + backward_seed_source forward => forward basis capture")
  {
    // The backward chain start reads the forward basis, so the forward
    // crosses over even with the simulation opt-out.
    auto opts = base;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    opts.forward_crossover_with_simulation = false;
    opts.backward_seed_source = BackwardSeedSource::forward;
    CHECK(forward_crossover_logged(make_2phase_2scenario_planning(),
                                   opts,
                                   "auto",
                                   "forward crossover on: forward basis "
                                   "capture (basis_cross_mode)"));
  }
}

TEST_CASE(  // NOLINT
    "Plain Benders with target re-solve: interior vs vertex forward")
{
  // Data for: the plain-Benders cut takes z / pi from the
  // backward target re-solve, so on this small case an interior forward
  // converges as the vertex forward (default).  The default stays at the
  // vertex: a CPLEX cascade stalled with the interior forward (see
  // sddp_iteration.cpp).
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 30;
  base.convergence_tol = 1e-4;
  base.apertures = std::vector<Uid> {};
  base.enable_api = false;
  base.basis_cross_mode = BasisCrossMode::off;

  const auto run = [](const SDDPOptions& opts)
  {
    PlanningLP plp(make_3phase_hydro_planning());
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE(results->size() >= 2);
    // the last entry is the simulation pass
    const auto& last_train = (*results)[results->size() - 2];
    return std::tuple {
        results->size() - 1,
        last_train.lower_bound,
        last_train.upper_bound,
        last_train.converged,
    };
  };

  // Default: vertex forward.  Interior: explicit barrier, no crossover.
  const auto [it_old, lb_old, ub_old, conv_old] = run(base);
  auto int_opts = base;
  SolverOptions interior;
  interior.algorithm = LPAlgo::barrier;
  interior.crossover = CrossoverMode::none;
  int_opts.forward_solver_options = interior;
  const auto [it_new, lb_new, ub_new, conv_new] = run(int_opts);
  MESSAGE("forward vertex (default): ",
          it_old,
          " iterations, lb=",
          lb_old,
          " ub=",
          ub_old,
          "; forward interior: ",
          it_new,
          " iterations, lb=",
          lb_new,
          " ub=",
          ub_new);
  CHECK(conv_old);
  CHECK(conv_new);
  CHECK(it_new <= it_old);
  CHECK(lb_new <= ub_new + (1e-9 * std::abs(ub_new)));
  CHECK(lb_new == doctest::Approx(lb_old).epsilon(1e-4));
  CHECK(ub_new == doctest::Approx(ub_old).epsilon(1e-4));
}
