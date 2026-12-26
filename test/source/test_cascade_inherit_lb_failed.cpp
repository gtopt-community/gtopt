// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_inherit_lb_failed.cpp
 * @brief     `transition.inherit_cuts_lb_failed` = warn | purge
 *            (internal #1100)
 *
 * Fixture: a 3-phase hydro-thermal system short of energy (unserved
 * demand in every phase), so the water value is the unserved-energy
 * price.  Level L0 prices unserved energy at 10000 USD/MWh, level L1 at
 * 1000 USD/MWh: L0 is NOT a relaxation of L1, its cuts over-estimate
 * L1's cost-to-go ~10x, and L1's first iteration has LB > UB — the
 * inherited-bound check fails.
 *
 *  - warn (default): cuts kept, flagged, the gap stays negative and the
 *    level says it is not a valid convergence certificate;
 *  - purge: every cut of the level is removed after the first iteration
 *    and the level re-solves with its own cuts: LB <= UB, UB at the
 *    single-level optimum;
 *  - error: the cascade stops with a clear message.
 */

#include <string>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/validate_planning.hpp>

#include "fixture_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace test_cascade_inherit_lb_failed_ns
{
namespace
{

/// 3 phases x 4 one-hour blocks; hydro 80 MW on a 300 MWh reservoir
/// (150 initial, 10 MWh/h inflow), thermal 10 MW at 50 USD/MWh, load
/// 60 MW: 720 MWh needed, at most 270 + 120 MWh served.
auto make_short_hydro_planning() -> Planning
{
  constexpr std::size_t num_phases = 3;
  constexpr std::size_t blocks_per_phase = 4;

  Simulation simulation = {
      .block_array = gtopt::test_fixtures::make_uniform_blocks(
          num_phases * blocks_per_phase, 1.0),
      .stage_array = gtopt::test_fixtures::make_uniform_stages(
          num_phases, blocks_per_phase),
      .scenario_array = {{.uid = Uid {1}}},
      .phase_array = gtopt::test_fixtures::make_single_stage_phases(num_phases),
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "inherit_lb_failed",
              .bus_array = {{.uid = Uid {1}, .name = "b1"}},
              .demand_array = {{.uid = Uid {1},
                                .name = "load",
                                .bus = Uid {1},
                                .capacity = 60.0}},
              .generator_array =
                  {
                      {.uid = Uid {1},
                       .name = "hydro_gen",
                       .bus = Uid {1},
                       .gcost = 0.0,
                       .capacity = 80.0},
                      {.uid = Uid {2},
                       .name = "thermal_gen",
                       .bus = Uid {1},
                       .gcost = 50.0,
                       .capacity = 10.0},
                  },
              .junction_array =
                  {
                      {.uid = Uid {1}, .name = "j_up"},
                      {.uid = Uid {2}, .name = "j_down", .drain = true},
                  },
              .waterway_array = {{.uid = Uid {1},
                                  .name = "ww1",
                                  .junction_a = Uid {1},
                                  .junction_b = Uid {2},
                                  .fmin = 0.0,
                                  .fmax = 100.0}},
              .flow_array = {{.uid = Uid {1},
                              .name = "inflow",
                              .direction = 1,
                              .junction = Uid {1},
                              .discharge = 10.0}},
              .reservoir_array = {{.uid = Uid {1},
                                   .name = "rsv1",
                                   .junction = Uid {1},
                                   .capacity = 300.0,
                                   .emin = 0.0,
                                   .emax = 300.0,
                                   .eini = 150.0,
                                   .fmin = -500.0,
                                   .fmax = 500.0,
                                   .flow_conversion_rate = 1.0}},
              .turbine_array = {{.uid = Uid {1},
                                 .name = "tur1",
                                 .waterway = Uid {1},
                                 .generator = Uid {1},
                                 .production_factor = 1.0}},
          },
  };
}

struct LbRun
{
  bool ok {false};
  std::string error {};
  std::vector<CascadeLevelStats> stats {};
};

/// L0 at 10000 USD/MWh unserved, L1 at the case's 1000 USD/MWh, L1
/// inheriting L0's cuts for good under @p mode (empty: unset).
auto run_lb_cascade(std::string_view mode) -> LbRun
{
  CascadeTransition transition {.inherit_optimality_cuts = OptInt {-1}};
  if (!mode.empty()) {
    transition.inherit_cuts_lb_failed = OptName {std::string {mode}};
  }
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_expensive"},
          .model_options = ModelOptions {.demand_fail_cost = 10000.0},
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {6},
                                  .convergence_tol = OptReal {1e-6}},
      },
      CascadeLevel {
          .name = OptName {"L1"},
          .model_options = ModelOptions {.demand_fail_cost = 1000.0},
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {8},
                                  .convergence_tol = OptReal {1e-6}},
          .transition = std::move(transition),
      },
  };
  PlanningLP planning_lp(make_short_hydro_planning());
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               std::move(cascade));
  const SolverOptions lp_opts;
  auto res = solver.solve(planning_lp, lp_opts);
  return LbRun {
      .ok = res.has_value(),
      .error = res.has_value() ? std::string {} : res.error().message,
      .stats = solver.level_stats(),
  };
}

/// Single-level optimum at 1000 USD/MWh unserved (the reference L1).
auto reference_cost() -> double
{
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"only"},
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {10},
                                  .convergence_tol = OptReal {1e-6}},
      },
  };
  PlanningLP planning_lp(make_short_hydro_planning());
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
  REQUIRE(solver.level_stats().size() == 1);
  return solver.level_stats().front().upper_bound;
}

}  // namespace
}  // namespace test_cascade_inherit_lb_failed_ns

using namespace test_cascade_inherit_lb_failed_ns;

TEST_CASE(  // NOLINT
    "inherit_cuts_lb_failed - warn keeps the cuts and flags the gap")
{
  for (const auto mode : {std::string_view {}, std::string_view {"warn"}}) {
    CAPTURE(mode);
    gtopt::test::LogCapture logs(1U << 16U);
    const auto run = run_lb_cascade(mode);
    REQUIRE(run.ok);
    REQUIRE(run.stats.size() == 2);
    const auto& l1 = run.stats[1];
    CHECK(l1.inherited.lb_check_failed);
    CHECK_FALSE(l1.inherited.purged);
    CHECK(l1.inherited.first_lower_bound > l1.inherited.first_upper_bound);
    // The over-tight cuts stay: the level's bound is still above UB.
    CHECK(l1.lower_bound > l1.upper_bound);
    CHECK(logs.contains("INHERITED CUTS PUT LB ABOVE UB"));
    CHECK(logs.contains("the level iterated on"));
    CHECK(logs.contains("[LB above UB from the inherited cuts]"));
    // LB above UB is a warning only: never an invalid result.
    CHECK_FALSE(logs.contains("NOT a valid"));
    CHECK_FALSE(logs.contains("NOT certified"));
  }
}

TEST_CASE(  // NOLINT
    "inherit_cuts_lb_failed - purge re-solves the level with its own cuts")
{
  const double ref = reference_cost();
  REQUIRE(ref > 0.0);

  gtopt::test::LogCapture logs(1U << 16U);
  const auto run = run_lb_cascade("purge");
  REQUIRE(run.ok);
  REQUIRE(run.stats.size() == 2);
  const auto& l1 = run.stats[1];
  CHECK(l1.inherited.lb_check_failed);
  CHECK(l1.inherited.purged);
  CHECK(logs.contains("purging"));
  CHECK(logs.contains("[inherited cuts purged]"));
  // Own cuts only: a valid lower bound, and the level reaches the
  // single-level optimum.
  CHECK(l1.lower_bound <= (l1.upper_bound * (1.0 + 1e-6)) + 1e-6);
  CHECK(l1.upper_bound == doctest::Approx(ref).epsilon(1e-4));
  CHECK(l1.converged);
}

TEST_CASE(  // NOLINT
    "inherit_cuts_lb_failed - LB above UB never stops the cascade")
{
  // There is no abort mode: every mode runs every level to its end.
  for (const auto mode : {std::string_view {},
                          std::string_view {"warn"},
                          std::string_view {"purge"}})
  {
    CAPTURE(mode);
    const auto run = run_lb_cascade(mode);
    CHECK(run.ok);
    CHECK(run.stats.size() == 2);
  }
}

TEST_CASE(  // NOLINT
    "inherit_cuts_lb_failed - JSON round-trip and validation")
{
  auto planning = parse_planning_json(R"({
    "options": {"method": "cascade",
      "cascade_options": {"level_array": [
        {"name": "a"},
        {"name": "b", "transition": {"inherit_optimality_cuts": -1,
                                     "inherit_cuts_lb_failed": "purge"}}]}},
    "simulation": {"block_array": [{"uid": 1, "duration": 1}],
                   "stage_array": [{"uid": 1, "first_block": 0,
                                    "count_block": 1}],
                   "scenario_array": [{"uid": 1}]},
    "system": {"name": "s", "bus_array": [{"uid": 1, "name": "b1"}]}
  })");
  const auto& levels = planning.options.cascade_options.level_array;
  REQUIRE(levels.size() == 2);
  REQUIRE(levels[1].transition.has_value());
  CHECK(levels[1]
            .transition.value_or(CascadeTransition {})
            .inherit_cuts_lb_failed.value_or("")
        == "purge");
  const auto has_error = [](const ValidationResult& r)
  {
    return std::ranges::any_of(
        r.errors,
        [](const std::string& e)
        { return e.contains("inherit_cuts_lb_failed"); });
  };
  CHECK_FALSE(has_error(validate_planning(planning)));

  auto& level1 = planning.options.cascade_options.level_array[1];
  auto transition = level1.transition.value_or(CascadeTransition {});
  transition.inherit_cuts_lb_failed = OptName {"drop"};
  level1.transition = transition;
  CHECK(has_error(validate_planning(planning)));
  // The removed abort mode is not a value any more.
  transition.inherit_cuts_lb_failed = OptName {"error"};
  level1.transition = transition;
  CHECK(has_error(validate_planning(planning)));
}
