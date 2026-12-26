// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_inherited_line_loss.cpp
 * @brief     Regression: a cascade level that declares
 *            `use_line_losses = true` without a `line_losses_mode` must
 *            not silently run lossless when an inherited mode is 'none'
 *
 *
 * Invariant under test: with the cascade base (or the top-level
 * model_options) declaring `line_losses_mode = "none"`, a level that only
 * sets `use_line_losses = true` is ASKING for losses.  Before the fix the
 * inherited `'none'` won over the explicit bool (the LP priority makes a
 * named mode beat the deprecated flag), the level's LP was built lossless,
 * and `cascade_inherited_loss_off` stayed silent because its guard returned
 * nullopt exactly when the level fixed `use_line_losses` or the effective
 * mode was 'none'.
 *
 * Fixed behaviour:
 *   - `resolve_inherited_line_loss_mode` drops the inherited `'none'` so
 *     the effective mode falls back to the default: the level LP carries
 *     the loss model and the objective reflects the losses.
 *   - the guard fires exactly in the trap case (and stays silent when the
 *     level declares BOTH `use_line_losses = true` and
 *     `line_losses_mode = "none"` — that combination is intentional).
 *
 * Everything is synthetic and inline: 2 buses, 1 lossy line, 3 phases.
 */

#include <cmath>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "fixture_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;
using gtopt::test_fixtures::make_single_stage_phases;
using gtopt::test_fixtures::make_uniform_blocks;
using gtopt::test_fixtures::make_uniform_stages;

namespace
{

/// 3-phase 2-bus hydro case with a RESISTIVE line so the line-loss model
/// changes the objective (lossless vs lossy LPs give different costs).
auto make_lossy_2bus_planning() -> Planning
{
  constexpr int num_phases = 3;
  constexpr int blocks_per_phase = 4;
  constexpr int total_blocks = num_phases * blocks_per_phase;

  auto block_array =
      make_uniform_blocks(static_cast<std::size_t>(total_blocks), 1.0);
  auto stage_array =
      make_uniform_stages(static_cast<std::size_t>(num_phases),
                          static_cast<std::size_t>(blocks_per_phase));
  auto phase_array =
      make_single_stage_phases(static_cast<std::size_t>(num_phases));

  const Array<Bus> bus_array = {
      {.uid = Uid {1}, .name = "bus_hydro"},
      {.uid = Uid {2}, .name = "bus_load"},
  };
  const Array<Generator> generator_array = {
      {.uid = Uid {1},
       .name = "hydro_gen",
       .bus = Uid {1},
       .gcost = 5.0,
       .capacity = 80.0},
      {.uid = Uid {2},
       .name = "thermal_gen",
       .bus = Uid {2},
       .gcost = 50.0,
       .capacity = 200.0},
  };
  const Array<Demand> demand_array = {
      {.uid = Uid {1}, .name = "load1", .bus = Uid {2}, .capacity = 60.0},
  };
  const Array<Line> line_array = {
      {.uid = Uid {1},
       .name = "line_1_2",
       .bus_a = Uid {1},
       .bus_b = Uid {2},
       .resistance = 0.02,
       .reactance = 0.05,
       .tmax_ba = 100.0,
       .tmax_ab = 100.0},
  };
  const Array<Junction> junction_array = {
      {.uid = Uid {1}, .name = "j_up"},
      {.uid = Uid {2}, .name = "j_down", .drain = true},
  };
  const Array<Waterway> waterway_array = {
      {.uid = Uid {1},
       .name = "ww1",
       .junction_a = Uid {1},
       .junction_b = Uid {2},
       .fmin = 0.0,
       .fmax = 100.0},
  };
  const Array<Reservoir> reservoir_array = {
      {.uid = Uid {1},
       .name = "rsv1",
       .junction = Uid {1},
       .capacity = 300.0,
       .emin = 0.0,
       .emax = 300.0,
       .eini = 150.0,
       .fmin = -500.0,
       .fmax = 500.0,
       .flow_conversion_rate = 1.0},
  };
  const Array<Flow> flow_array = {
      {.uid = Uid {1},
       .name = "inflow",
       .direction = 1,
       .junction = Uid {1},
       .discharge = 10.0},
  };
  const Array<Turbine> turbine_array = {
      {.uid = Uid {1},
       .name = "tur1",
       .waterway = Uid {1},
       .generator = Uid {1},
       .production_factor = 1.0},
  };

  Simulation simulation = {
      .block_array = std::move(block_array),
      .stage_array = std::move(stage_array),
      .scenario_array = {{.uid = Uid {1}}},
      .phase_array = std::move(phase_array),
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {false};
  options.model_options.use_kirchhoff = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "cascade_loss_trap",
              .bus_array = bus_array,
              .demand_array = demand_array,
              .generator_array = generator_array,
              .line_array = line_array,
              .junction_array = junction_array,
              .waterway_array = waterway_array,
              .flow_array = flow_array,
              .reservoir_array = reservoir_array,
              .turbine_array = turbine_array,
          },
  };
}

/// Solve the 2-level cascade (L0 inherits the base 'none'; L1 applies
/// @p l1_options) and return the final-level upper bound.
auto run_cascade_l1(Planning planning,
                    ModelOptions cascade_base,
                    ModelOptions l1_options) -> double
{
  CascadeOptions cascade;
  cascade.model_options = std::move(cascade_base);
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {2},
                                  .convergence_tol = OptReal {1e-6}},
      },
      CascadeLevel {
          .name = OptName {"L1"},
          .model_options = std::move(l1_options),
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {3},
                                  .convergence_tol = OptReal {1e-6}},
          .transition =
              CascadeTransition {.inherit_optimality_cuts = OptInt {-1}},
      },
  };

  PlanningLP planning_lp(std::move(planning));
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
  REQUIRE(solver.level_stats().size() == 2);
  return solver.level_stats()[1].upper_bound;
}

}  // namespace

TEST_CASE(
    "cascade inherited line_losses_mode=none: use_line_losses=true "
    "on the level is repaired to the default mode")  // NOLINT
{
  const ModelOptions base {.line_losses_mode = OptName {"none"}};
  const ModelOptions level1 {.use_line_losses = OptBool {true}};

  // ── Raw resolution: the trap ────────────────────────────────────
  // The named mode beats the deprecated bool: before the fix the level
  // would run lossless.
  const auto raw = resolve_level_model_options(
      base, base, level1, ModelOptionsInherit::base);
  CHECK(PlanningOptionsLP::line_losses_mode_of(raw) == LineLossesMode::none);

  // ── Repair: inherited 'none' dropped → default mode ─────────────
  const auto repaired = resolve_inherited_line_loss_mode(level1, raw);
  CHECK(PlanningOptionsLP::line_losses_mode_of(repaired)
        == PlanningOptionsLP::default_line_losses_mode.value());

  // ── Guard fires exactly in the trap case ────────────────────────
  // ... even with an empty `source` (the 'none' comes from the base):
  REQUIRE(cascade_inherited_loss_off("L1", level1, raw, "").has_value());
  // ... and with a source level named:
  REQUIRE(cascade_inherited_loss_off("L1", level1, raw, "L0").has_value());
  // After the repair the guard no longer fires on the effective options.
  CHECK_FALSE(
      cascade_inherited_loss_off("L1", level1, repaired, "L0").has_value());

  // ── Compat: the level declares BOTH → intentional 'none' ────────
  const ModelOptions explicit_none {.use_line_losses = OptBool {true},
                                    .line_losses_mode = OptName {"none"}};
  const auto raw_explicit = resolve_level_model_options(
      base, base, explicit_none, ModelOptionsInherit::base);
  const auto repaired_explicit =
      resolve_inherited_line_loss_mode(explicit_none, raw_explicit);
  CHECK(PlanningOptionsLP::line_losses_mode_of(repaired_explicit)
        == LineLossesMode::none);
  CHECK_FALSE(cascade_inherited_loss_off("L1", explicit_none, raw_explicit, "")
                  .has_value());
  CHECK_FALSE(
      cascade_inherited_loss_off("L1", explicit_none, raw_explicit, "L0")
          .has_value());

  // ── A level that does NOT set use_line_losses is untouched ──────
  const ModelOptions no_flag {.use_kirchhoff = OptBool {true}};
  const auto raw_noflag = resolve_level_model_options(
      base, base, no_flag, ModelOptionsInherit::base);
  CHECK(PlanningOptionsLP::line_losses_mode_of(
            resolve_inherited_line_loss_mode(no_flag, raw_noflag))
        == LineLossesMode::none);
  CHECK_FALSE(
      cascade_inherited_loss_off("L1", no_flag, raw_noflag, "L0").has_value());
}

TEST_CASE(
    "cascade inherited line_losses_mode=none: the level LP actually "
    "carries the losses and the guard warns")  // NOLINT
{
  const ModelOptions base {.line_losses_mode = OptName {"none"}};
  // Reference level options that spell the repaired behaviour out
  // explicitly: use_line_losses = true + the DEFAULT mode (whatever the
  // defaults registry resolves it to — the repair must make the trap
  // level build exactly this LP).
  const ModelOptions explicit_default {
      .use_line_losses = OptBool {true},
      .line_losses_mode = OptName {std::string {
          enum_name(PlanningOptionsLP::default_line_losses_mode.value())}},
  };

  gtopt::test::LogCapture ref_logs(1U << 16U);
  const double obj_lossless =
      run_cascade_l1(make_lossy_2bus_planning(), base, ModelOptions {});
  const double obj_lossy = run_cascade_l1(
      make_lossy_2bus_planning(), ModelOptions {}, explicit_default);
  CHECK(std::isfinite(obj_lossless));
  CHECK(std::isfinite(obj_lossy));
  CHECK(obj_lossy > obj_lossless * (1.0 + 1e-6));
  CHECK_FALSE(ref_logs.contains("silently defeated"));

  // The trap: L1 only sets use_line_losses = true on a base with
  // line_losses_mode = 'none'.  Fixed behaviour: the level runs WITH
  // losses (objective == the explicit default-mode reference) and the
  // guard warns about the repaired inheritance.
  gtopt::test::LogCapture trap_logs(1U << 16U);
  const double obj_trap =
      run_cascade_l1(make_lossy_2bus_planning(),
                     base,
                     ModelOptions {.use_line_losses = OptBool {true}});
  CHECK(trap_logs.contains("silently defeated"));
  CHECK(obj_trap == doctest::Approx(obj_lossy).epsilon(1e-6));

  // Compat: an explicit 'none' + use_line_losses = true stays lossless
  // and silent.
  gtopt::test::LogCapture compat_logs(1U << 16U);
  const double obj_compat =
      run_cascade_l1(make_lossy_2bus_planning(),
                     base,
                     ModelOptions {.use_line_losses = OptBool {true},
                                   .line_losses_mode = OptName {"none"}});
  CHECK_FALSE(compat_logs.contains("silently defeated"));
  CHECK(obj_compat == doctest::Approx(obj_lossless).epsilon(1e-6));
}

TEST_CASE(
    "cascade inherited line_losses_mode=none from the TOP-LEVEL "
    "options is repaired on the cloned level options")  // NOLINT
{
  // Same trap through a different inheritance path: the 'none' lives in
  // planning.options.model_options (not the cascade base).  The level
  // clone merges the effective options ONTO those, so the repair must be
  // applied to the final merged options as well.
  auto planning = make_lossy_2bus_planning();
  planning.options.model_options.line_losses_mode = OptName {"none"};

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {2},
                                  .convergence_tol = OptReal {1e-6}},
      },
      CascadeLevel {
          .name = OptName {"L1"},
          .model_options = ModelOptions {.use_line_losses = OptBool {true}},
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {3},
                                  .convergence_tol = OptReal {1e-6}},
          .transition =
              CascadeTransition {.inherit_optimality_cuts = OptInt {-1}},
      },
  };

  PlanningLP planning_lp(std::move(planning));
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               std::move(cascade));
  const SolverOptions lp_opts;
  gtopt::test::LogCapture logs(1U << 16U);
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
  const auto obj = solver.level_stats()[1].upper_bound;
  CHECK(std::isfinite(obj));

  // The L1 LP merged the caller's 'none' with the level's
  // use_line_losses = true: the final options carry the repair (default
  // loss mode), so L1 is lossy here.
  auto explicit_planning = make_lossy_2bus_planning();
  explicit_planning.options.model_options.line_losses_mode = OptName {"none"};
  const double obj_explicit = run_cascade_l1(
      std::move(explicit_planning),
      ModelOptions {},
      ModelOptions {
          .use_line_losses = OptBool {true},
          .line_losses_mode = OptName {std::string {
              enum_name(PlanningOptionsLP::default_line_losses_mode.value())}},
      });
  CHECK(obj == doctest::Approx(obj_explicit).epsilon(1e-6));
}

TEST_CASE(
    "cascade: level 0's pre-merged overrides do not leak into a later "
    "level (the sin_2026 shape)")  // NOLINT
{
  // build_solve_and_output() pre-merges level 0's model_options into the
  // caller's options to build the level-0 LP, and records the options
  // before that merge with set_cascade_base_model_options().  Level 0 is
  // lossless ('none'); L1 only says use_line_losses = true and resolves
  // on the base (`model_options_inherit = base`, as sin_2026 L3_full).
  // L1 must get the RUN's loss mode (here 'tangent_signed_flow'), not
  // level 0's 'none' and not the default mode.
  const ModelOptions level0 {.use_line_losses = OptBool {false},
                             .line_losses_mode = OptName {"none"}};
  const auto run =
      [&](ModelOptions l1, bool premerged, std::string_view inherit) -> double
  {
    auto planning = make_lossy_2bus_planning();
    planning.options.model_options.line_losses_mode =
        OptName {"tangent_signed_flow"};
    const auto run_base = planning.options.model_options;
    if (premerged) {
      planning.options.model_options.merge(level0);
    }
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0"},
            .model_options = level0,
            .sddp_options =
                CascadeLevelMethod {.max_iterations = OptInt {2},
                                    .convergence_tol = OptReal {1e-6}},
        },
        CascadeLevel {
            .name = OptName {"L1"},
            .model_options = std::move(l1),
            .model_options_inherit = OptName {std::string {inherit}},
            .sddp_options =
                CascadeLevelMethod {.max_iterations = OptInt {3},
                                    .convergence_tol = OptReal {1e-6}},
            .transition =
                CascadeTransition {.inherit_optimality_cuts = OptInt {-1}},
        },
    };
    PlanningLP planning_lp(std::move(planning));
    if (premerged) {
      planning_lp.set_cascade_base_model_options(run_base);
    }
    CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                                 std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
    REQUIRE(solver.level_stats().size() == 2);
    return solver.level_stats()[1].upper_bound;
  };

  const double obj_run_mode =
      run(ModelOptions {.use_line_losses = OptBool {true},
                        .line_losses_mode = OptName {"tangent_signed_flow"}},
          /*premerged=*/false,
          "base");
  const double obj_lossless =
      run(ModelOptions {.use_line_losses = OptBool {false}},
          /*premerged=*/false,
          "base");
  REQUIRE(obj_run_mode > obj_lossless * (1.0 + 1e-6));

  {
    gtopt::test::LogCapture logs(1U << 16U);
    const double obj_leak_fixed =
        run(ModelOptions {.use_line_losses = OptBool {true}},
            /*premerged=*/true,
            "base");
    CHECK(obj_leak_fixed == doctest::Approx(obj_run_mode).epsilon(1e-6));
    // The run's own mode applies: no inherited 'none', nothing to repair.
    CHECK_FALSE(logs.contains("silently defeated"));
  }

  SUBCASE("cumulative: level 0's 'none' is inherited, then repaired")
  {
    // Under `cumulative` L1 does inherit level 0's declared 'none': the
    // trap repair drops it (the default loss mode applies) and says so.
    gtopt::test::LogCapture logs(1U << 16U);
    const double obj_cumulative =
        run(ModelOptions {.use_line_losses = OptBool {true}},
            /*premerged=*/true,
            "cumulative");
    CHECK(obj_cumulative > obj_lossless * (1.0 + 1e-6));
    CHECK(logs.contains("silently defeated"));
  }
}
