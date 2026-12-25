// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_scaling_auto.cpp
 * @brief     Default solver scaling `auto_equilibrated` (resolution table,
 *            parse / name round trip, backend query, retry reset, e2e)
 * @date      2026-12-17
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Owner decision 2026-12-17 from the solver-scaling study: when gtopt has
 * equilibrated a monolithic LP, HiGHS simplex (1.6-2.8x faster) and cuOpt
 * PDLP (converges) run without their own scaling; SDDP / cascade phase
 * LPs, LPs with cut rows and every other backend keep the solver's
 * scaling.  Explicit `automatic` is the behaviour before the auto mode.
 */

#include <array>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cuopt_pdlp_scaling.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/solver_scaling_policy.hpp>

#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool ssa_have_solver(std::string_view name)
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver(name);
}

/// min x1 + x2  s.t.  x1 + x2 >= 2,  0 <= x <= 10  (optimum 2).
void ssa_add_feasible_lp(LinearInterface& li)
{
  const auto x1 = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
  });
  const auto x2 = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
  });
  SparseRow row;
  row[x1] = 1.0;
  row[x2] = 1.0;
  row.lowb = 2.0;
  row.uppb = LinearProblem::DblMax;
  (void)li.add_row(row);
}

/// x <= 5 and x >= 10: primal infeasible, so the fallback cycle runs.
void ssa_add_infeasible_lp(LinearInterface& li)
{
  const auto x1 = li.add_col(SparseCol {
      .uppb = 5.0,
      .cost = 1.0,
  });
  SparseRow row;
  row[x1] = 1.0;
  row.lowb = 10.0;
  row.uppb = LinearProblem::DblMax;
  (void)li.add_row(row);
}

/// A HiGHS LinearInterface plus a view of its backend, to read the
/// native `simplex_scale_strategy` the last apply left.
struct SsaHighs
{
  SolverBackend* backend {nullptr};
  LinearInterface li;

  explicit SsaHighs(std::unique_ptr<SolverBackend> b)
      : backend(b.get())
      , li(std::move(b))
  {
  }

  [[nodiscard]] int strategy() const
  {
    return backend->native_int_param("simplex_scale_strategy").value_or(-1);
  }
};

[[nodiscard]] SsaHighs ssa_make_highs()
{
  return SsaHighs {SolverRegistry::instance().create("highs")};
}

}  // namespace

// ─── Enum: name / parse / JSON round trip ─────────────────────────────────

TEST_CASE("SolverScaling auto_equilibrated name and parse")  // NOLINT
{
  CHECK(enum_name(SolverScaling::auto_equilibrated) == "auto_equilibrated");
  CHECK(require_enum<SolverScaling>("scaling", "auto_equilibrated")
        == SolverScaling::auto_equilibrated);
  // The old values keep their names and codes.
  CHECK(static_cast<int>(SolverScaling::none) == 0);
  CHECK(static_cast<int>(SolverScaling::automatic) == 1);
  CHECK(static_cast<int>(SolverScaling::aggressive) == 2);
  CHECK(static_cast<int>(SolverScaling::auto_equilibrated) == 3);
  for (const auto& e : enum_entries(SolverScaling {})) {
    CAPTURE(e.name);
    CHECK(require_enum<SolverScaling>("scaling", e.name) == e.value);
  }
}

TEST_CASE("SolverScaling auto_equilibrated JSON round trip")  // NOLINT
{
  SUBCASE("by name")
  {
    const auto so = daw::json::from_json<SolverOptions>(
        std::string_view {R"({"scaling": "auto_equilibrated"})"});
    CHECK(so.scaling.value_or(SolverScaling::none)
          == SolverScaling::auto_equilibrated);
  }
  SUBCASE("by code")
  {
    const auto so = daw::json::from_json<SolverOptions>(
        std::string_view {R"({"scaling": 3})"});
    CHECK(so.scaling.value_or(SolverScaling::none)
          == SolverScaling::auto_equilibrated);
  }
  SUBCASE("omitted: the auto mode is the top-level default")
  {
    const auto so =
        daw::json::from_json<SolverOptions>(std::string_view {"{}"});
    CHECK(so.scaling.value_or(SolverScaling::none)
          == SolverScaling::auto_equilibrated);
  }
  SUBCASE("explicit automatic stays automatic")
  {
    const auto so = daw::json::from_json<SolverOptions>(
        std::string_view {R"({"scaling": "automatic"})"});
    CHECK(so.scaling.value_or(SolverScaling::none) == SolverScaling::automatic);
  }
  SUBCASE("serialise and parse back")
  {
    SolverOptions so;
    so.scaling = SolverScaling::auto_equilibrated;
    const auto json = daw::json::to_json(so);
    const auto back = daw::json::from_json<SolverOptions>(json);
    CHECK(back.scaling.value_or(SolverScaling::none)
          == SolverScaling::auto_equilibrated);
  }
}

// ─── Resolution table (pure) ──────────────────────────────────────────────

TEST_CASE("is_auto_solver_scaling")  // NOLINT
{
  CHECK(is_auto_solver_scaling(std::nullopt));
  CHECK(is_auto_solver_scaling(SolverScaling::auto_equilibrated));
  CHECK(is_auto_solver_scaling(SolverScaling::auto_equilibrated_with_cuts));
  CHECK_FALSE(is_auto_solver_scaling(SolverScaling::none));
  CHECK_FALSE(is_auto_solver_scaling(SolverScaling::automatic));
  CHECK_FALSE(is_auto_solver_scaling(SolverScaling::aggressive));
}

TEST_CASE(
    "auto scaling resolves to none only when every fact allows")  // NOLINT
{
  // equilibrated x cut rows x method x backend: 16 rows, one `none`.
  int none_count = 0;
  for (const bool eq : {false, true}) {
    for (const bool cuts : {false, true}) {
      for (const bool method : {false, true}) {
        for (const bool backend : {false, true}) {
          const SolverScalingContext ctx {
              .equilibrated = eq,
              .has_cut_rows = cuts,
              .method_allows_skip = method,
              .backend_skips = backend,
          };
          CAPTURE(eq);
          CAPTURE(cuts);
          CAPTURE(method);
          CAPTURE(backend);
          const bool expect_none = eq && !cuts && method && backend;
          CHECK(auto_scaling_resolves_to_none(ctx) == expect_none);
          for (const auto user : {std::optional<SolverScaling> {},
                                  std::optional<SolverScaling> {
                                      SolverScaling::auto_equilibrated,
                                  }})
          {
            const auto r =
                resolve_solver_scaling(user, SolverScaling::automatic, ctx);
            CHECK(r.none_from_auto == expect_none);
            CHECK(r.scaling
                  == (expect_none ? SolverScaling::none
                                  : SolverScaling::automatic));
          }
          none_count += expect_none ? 1 : 0;
        }
      }
    }
  }
  CHECK(none_count == 1);
}

TEST_CASE(  // NOLINT
    "auto_equilibrated_with_cuts ignores only the cut-row condition")
{
  constexpr auto with_cuts = SolverScaling::auto_equilibrated_with_cuts;
  CHECK(is_auto_solver_scaling(with_cuts));
  CHECK(auto_scaling_ignores_cut_rows(with_cuts));
  CHECK_FALSE(auto_scaling_ignores_cut_rows(SolverScaling::auto_equilibrated));
  CHECK_FALSE(auto_scaling_ignores_cut_rows(std::nullopt));
  int none_count = 0;
  for (const bool eq : {false, true}) {
    for (const bool cuts : {false, true}) {
      for (const bool method : {false, true}) {
        for (const bool backend : {false, true}) {
          const SolverScalingContext ctx {
              .equilibrated = eq,
              .has_cut_rows = cuts,
              .method_allows_skip = method,
              .backend_skips = backend,
          };
          CAPTURE(eq);
          CAPTURE(cuts);
          CAPTURE(method);
          CAPTURE(backend);
          // Cut rows never matter; every other fact still does.
          const bool expect_none = eq && method && backend;
          const auto r =
              resolve_solver_scaling(with_cuts, SolverScaling::automatic, ctx);
          CHECK(r.none_from_auto == expect_none);
          CHECK(r.scaling
                == (expect_none ? SolverScaling::none
                                : SolverScaling::automatic));
          // The default auto mode is unchanged: cut rows keep scaling on.
          const auto d = resolve_solver_scaling(
              SolverScaling::auto_equilibrated, SolverScaling::automatic, ctx);
          CHECK(d.none_from_auto == (expect_none && !cuts));
          none_count += expect_none ? 1 : 0;
        }
      }
    }
  }
  CHECK(none_count == 2);
  // Name, code and JSON.
  CHECK(enum_name(with_cuts) == "auto_equilibrated_with_cuts");
  CHECK(static_cast<int>(with_cuts) == 4);
  const auto so = daw::json::from_json<SolverOptions>(
      std::string_view {R"({"scaling": "auto_equilibrated_with_cuts"})"});
  CHECK(so.scaling.value_or(SolverScaling::none) == with_cuts);
  // SDDP / cascade passes still resolve it to the solver's scaling.
  PlanningOptions po;
  po.solver_options.scaling = with_cuts;
  const PlanningOptionsLP opts {po};
  CHECK(opts.sddp_forward_solver_options().scaling == SolverScaling::automatic);
  CHECK(opts.monolithic_solver_options().scaling == with_cuts);
}

TEST_CASE("explicit scaling is never changed by the auto mode")  // NOLINT
{
  constexpr SolverScalingContext all_allow {
      .equilibrated = true,
      .has_cut_rows = false,
      .method_allows_skip = true,
      .backend_skips = true,
  };
  for (const auto s : {SolverScaling::none,
                       SolverScaling::automatic,
                       SolverScaling::aggressive})
  {
    CAPTURE(s);
    const auto r =
        resolve_solver_scaling(s, SolverScaling::automatic, all_allow);
    CHECK(r.scaling == s);
    CHECK_FALSE(r.none_from_auto);
  }
}

TEST_CASE("auto scaling not skipped keeps the backend default")  // NOLINT
{
  constexpr SolverScalingContext no_skip {};
  // A backend without a scaling default (cuOpt, SCIP): unset, as before.
  CHECK_FALSE(resolve_solver_scaling(std::nullopt, std::nullopt, no_skip)
                  .scaling.has_value());
  CHECK(resolve_solver_scaling(
            SolverScaling::auto_equilibrated, SolverScaling::automatic, no_skip)
            .scaling
        == SolverScaling::automatic);
  // The auto mode never reaches a backend, even as a backend default.
  CHECK(resolve_solver_scaling(
            std::nullopt, SolverScaling::auto_equilibrated, no_skip)
            .scaling
        == SolverScaling::automatic);
}

TEST_CASE("fallback retry resets aggressive and an auto none")  // NOLINT
{
  CHECK(fallback_solver_scaling(SolverScaling::aggressive, false)
        == SolverScaling::automatic);
  CHECK(fallback_solver_scaling(SolverScaling::aggressive, true)
        == SolverScaling::automatic);
  CHECK(fallback_solver_scaling(SolverScaling::none, true)
        == SolverScaling::automatic);
  // An explicit `none` stays (old behaviour).
  CHECK(fallback_solver_scaling(SolverScaling::none, false)
        == SolverScaling::none);
  CHECK(fallback_solver_scaling(SolverScaling::automatic, true)
        == SolverScaling::automatic);
  CHECK_FALSE(fallback_solver_scaling(std::nullopt, false).has_value());
}

// ─── Planning options: SDDP passes keep the solver's scaling ──────────────

TEST_CASE("SDDP pass options resolve the auto mode to automatic")  // NOLINT
{
  for (const auto global : {std::optional<SolverScaling> {},
                            std::optional<SolverScaling> {
                                SolverScaling::auto_equilibrated,
                            }})
  {
    PlanningOptions po;
    po.solver_options.scaling = global;
    const PlanningOptionsLP opts {po};
    CHECK(opts.sddp_forward_solver_options().scaling
          == SolverScaling::automatic);
    CHECK(opts.sddp_backward_solver_options().scaling
          == SolverScaling::automatic);
    // Monolithic keeps the auto mode for LinearInterface to resolve.
    CHECK(is_auto_solver_scaling(opts.monolithic_solver_options().scaling));
  }
  PlanningOptions explicit_none;
  explicit_none.solver_options.scaling = SolverScaling::none;
  const PlanningOptionsLP opts {explicit_none};
  CHECK(opts.sddp_forward_solver_options().scaling == SolverScaling::none);
}

// ─── Backend query: which backends skip their scaling ─────────────────────

TEST_CASE("skip_scaling_when_equilibrated per backend and algorithm")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  // cuOpt needs a GPU: its rule is covered by the pure helpers below.
  for (const auto* solver :
       {"highs", "cplex", "gurobi", "mindopt", "clp", "cbc", "scip"})
  {
    if (!reg.has_solver(solver)) {
      continue;
    }
    CAPTURE(solver);
    const auto backend = reg.create(solver);
    REQUIRE(backend != nullptr);
    for (const auto algo :
         {LPAlgo::default_algo, LPAlgo::dual, LPAlgo::primal, LPAlgo::barrier})
    {
      CAPTURE(algo);
      const SolverOptions opts {
          .algorithm = algo,
      };
      const bool expected =
          std::string_view {solver} == "highs" && algo != LPAlgo::barrier;
      CHECK(backend->skip_scaling_when_equilibrated(opts) == expected);
    }
  }
}

TEST_CASE("cuOpt PDLP scaling policy (pure)")  // NOLINT
{
  SUBCASE("GTOPT_CUOPT_METHOD override")
  {
    constexpr int dual = k_cuopt_method_dual_simplex;
    CHECK(cuopt_method_with_env(dual, "pdlp") == k_cuopt_method_pdlp);
    CHECK(cuopt_method_with_env(dual, "primal") == k_cuopt_method_pdlp);
    CHECK(cuopt_method_with_env(k_cuopt_method_pdlp, "dual") == dual);
    CHECK(cuopt_method_with_env(dual, "barrier") == k_cuopt_method_barrier);
    CHECK(cuopt_method_with_env(dual, "concurrent")
          == k_cuopt_method_concurrent);
    CHECK(cuopt_method_with_env(dual, "") == dual);
    CHECK(cuopt_method_with_env(dual, "bogus") == dual);
  }
  SUBCASE("tuning-file method wins")
  {
    const SolverCfgPairs pdlp {{"method", "1"}};
    CHECK(cuopt_cfg_method(pdlp).value_or(-1) == k_cuopt_method_pdlp);
    CHECK(cuopt_effective_lp_method(k_cuopt_method_dual_simplex,
                                    cuopt_cfg_method(pdlp))
          == k_cuopt_method_pdlp);
    const SolverCfgPairs dual {{"method", "2"}, {"presolve", "0"}};
    CHECK(cuopt_effective_lp_method(k_cuopt_method_pdlp, cuopt_cfg_method(dual))
          == k_cuopt_method_dual_simplex);
    const SolverCfgPairs none {{"presolve", "0"}, {"method", "x"}};
    CHECK_FALSE(cuopt_cfg_method(none).has_value());
    CHECK(cuopt_effective_lp_method(k_cuopt_method_pdlp, cuopt_cfg_method(none))
          == k_cuopt_method_pdlp);
  }
  SUBCASE("Curtis-Reid off only for an LP with none on PDLP")
  {
    CHECK(cuopt_disable_curtis_reid(
        SolverScaling::none, k_cuopt_method_pdlp, /*is_mip=*/false));
    CHECK_FALSE(cuopt_disable_curtis_reid(
        SolverScaling::none, k_cuopt_method_pdlp, /*is_mip=*/true));
    CHECK_FALSE(cuopt_disable_curtis_reid(
        SolverScaling::none, k_cuopt_method_dual_simplex, false));
    CHECK_FALSE(cuopt_disable_curtis_reid(
        SolverScaling::automatic, k_cuopt_method_pdlp, false));
    CHECK_FALSE(
        cuopt_disable_curtis_reid(std::nullopt, k_cuopt_method_pdlp, false));
  }
}

// ─── LinearInterface: resolution per solve (HiGHS) ────────────────────────

TEST_CASE("LinearInterface resolves the auto scaling per solve")  // NOLINT
{
  if (!ssa_have_solver("highs")) {
    return;
  }
  const auto solve = [](bool equilibrated,
                        bool skip_allowed,
                        bool cut_row,
                        std::optional<SolverScaling> scaling,
                        LPAlgo algo = LPAlgo::dual)
  {
    auto h = ssa_make_highs();
    auto& li = h.li;
    ssa_add_feasible_lp(li);
    if (equilibrated) {
      li.set_equilibration_method(LpEquilibrationMethod::row_max);
    }
    li.set_solver_scaling_skip_allowed(skip_allowed);
    if (cut_row) {
      li.save_base_numrows();
      SparseRow cut;
      cut[ColIndex {0}] = 1.0;
      cut.lowb = 0.0;
      cut.uppb = 10.0;
      (void)li.add_row(cut);
      REQUIRE(li.has_post_build_rows());
    }
    SolverOptions opts {
        .algorithm = algo,
    };
    opts.scaling = scaling;
    const auto status = li.initial_solve(opts);
    REQUIRE(status.has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.get_obj_value() == doctest::Approx(2.0));
    return std::pair {li.last_solver_options().scaling, h.strategy()};
  };

  SUBCASE("monolithic equilibrated, no cuts: none (strategy 0)")
  {
    for (const auto user : {std::optional<SolverScaling> {},
                            std::optional<SolverScaling> {
                                SolverScaling::auto_equilibrated,
                            }})
    {
      const auto [s, native] = solve(true, true, false, user);
      CHECK(s == SolverScaling::none);
      CHECK(native == 0);
    }
  }
  SUBCASE("not equilibrated: automatic")
  {
    const auto [s, native] = solve(false, true, false, std::nullopt);
    CHECK(s == SolverScaling::automatic);
    CHECK(native == 2);
  }
  SUBCASE("method not monolithic: automatic")
  {
    const auto [s, native] = solve(true, false, false, std::nullopt);
    CHECK(s == SolverScaling::automatic);
    CHECK(native == 2);
  }
  SUBCASE("cut rows: automatic")
  {
    const auto [s, native] = solve(true, true, true, std::nullopt);
    CHECK(s == SolverScaling::automatic);
    CHECK(native == 2);
  }
  SUBCASE("cut rows with auto_equilibrated_with_cuts: none")
  {
    const auto [s, native] =
        solve(true, true, true, SolverScaling::auto_equilibrated_with_cuts);
    CHECK(s == SolverScaling::none);
    CHECK(native == 0);
  }
  SUBCASE("auto_equilibrated_with_cuts, SDDP method: automatic")
  {
    const auto [s, native] =
        solve(true, false, true, SolverScaling::auto_equilibrated_with_cuts);
    CHECK(s == SolverScaling::automatic);
    CHECK(native == 2);
  }
  SUBCASE("barrier: automatic")
  {
    const auto [s, native] =
        solve(true, true, false, std::nullopt, LPAlgo::barrier);
    CHECK(s == SolverScaling::automatic);
  }
  SUBCASE("explicit automatic keeps the old behaviour")
  {
    const auto [s, native] = solve(true, true, false, SolverScaling::automatic);
    CHECK(s == SolverScaling::automatic);
    CHECK(native == 2);
  }
  SUBCASE("explicit aggressive is kept")
  {
    const auto [s, native] =
        solve(true, true, false, SolverScaling::aggressive);
    CHECK(s == SolverScaling::aggressive);
    CHECK(native == 3);
  }
}

TEST_CASE("Fallback retry resets an auto none to automatic")  // NOLINT
{
  if (!ssa_have_solver("highs")) {
    return;
  }
  const auto run = [](std::optional<SolverScaling> scaling)
  {
    auto h = ssa_make_highs();
    auto& li = h.li;
    ssa_add_infeasible_lp(li);
    li.set_equilibration_method(LpEquilibrationMethod::row_max);
    li.set_solver_scaling_skip_allowed(/*allowed=*/true);
    SolverOptions opts {
        .algorithm = LPAlgo::dual,
        .max_fallbacks = 2,
    };
    opts.scaling = scaling;
    // Infeasible: the result is not under test, only the retries' scaling.
    std::ignore = li.initial_solve(opts);
    CHECK_FALSE(li.is_optimal());
    // The first attempt ran with the resolved scaling ...
    CHECK(li.last_solver_options().scaling == SolverScaling::none);
    // ... and the last apply is the last retry's.
    return h.strategy();
  };

  SUBCASE("auto none: retries run with HiGHS's scaling")
  {
    CHECK(run(std::nullopt) == 2);
  }
  SUBCASE("explicit none: retries keep it")
  {
    CHECK(run(SolverScaling::none) == 0);
  }
}

TEST_CASE("Clone keeps the scaling skip permission")  // NOLINT
{
  if (!ssa_have_solver("highs")) {
    return;
  }
  LinearInterface li("highs");
  ssa_add_feasible_lp(li);
  li.set_solver_scaling_skip_allowed(/*allowed=*/true);
  const auto cloned = li.clone();
  CHECK(cloned.solver_scaling_skip_allowed());
}

// ─── e2e: SystemLP sets the permission from the planning method ───────────

TEST_CASE(  // NOLINT
    "e2e: monolithic HiGHS solve reports scaling none, SDDP keeps automatic")
{
  if (!ssa_have_solver("highs")) {
    return;
  }

  SUBCASE("monolithic")
  {
    auto planning = make_single_phase_planning();
    planning.options.lp_matrix_options.solver_name = "highs";
    planning.options.method = MethodType::monolithic;
    PlanningLP planning_lp(std::move(planning));
    auto& li = planning_lp.systems().front().front().linear_interface();
    REQUIRE(li.equilibration_method() != LpEquilibrationMethod::none);
    CHECK(li.solver_scaling_skip_allowed());

    MonolithicMethod solver;
    const auto result = solver.solve(planning_lp, {});
    REQUIRE(result.has_value());
    const auto& solved =
        planning_lp.systems().front().front().linear_interface();
    CHECK(solved.last_solver_options().scaling == SolverScaling::none);
  }

  SUBCASE("sddp")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.lp_matrix_options.solver_name = "highs";
    planning.options.method = MethodType::sddp;
    PlanningLP planning_lp(std::move(planning));
    auto& li = planning_lp.systems().front().front().linear_interface();
    CHECK_FALSE(li.solver_scaling_skip_allowed());
    // Even a solve with the auto mode keeps the solver's scaling.
    std::ignore = li.initial_solve(SolverOptions {});
    CHECK(li.last_solver_options().scaling == SolverScaling::automatic);
    CHECK(planning_lp.options().sddp_forward_solver_options().scaling
          == SolverScaling::automatic);
  }
}
