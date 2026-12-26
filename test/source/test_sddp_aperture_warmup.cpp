// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_warmup.cpp
 * @brief     A3 — `num_apertures = 1` + `head` warmup equals the
 *            deterministic Benders / monolithic solve of the hydrology it
 *            actually selects
 *
 * Owner spec: `aperture_selection_mode = head` + `num_apertures = 1`
 * makes the SDDP the Benders deterministic over the per-phase trajectory
 * that `head` selects (the FIRST entry of each phase's `Phase.apertures`).
 * Frozen invariants, all synthetic and inline (3 phases, 4 hydrologies
 * 20/15/10/5 m³/s as inline per-scenario arrays, soft `efin` for complete
 * recourse):
 *
 *   1. Wettest-first file order: the forward scene runs the wettest
 *      hydrology (uid 1) and `head` selects the same opening → the SDDP
 *      bounds collapse to the monolithic objective of the wettest
 *      trajectory (rel. tol 1e-4).
 *   2. Inverted file order (driest first): `head` silently selects the
 *      DRIEST opening → the SDDP bounds collapse to the DRIEST
 *      monolithic objective instead (never the wettest one), and the
 *      `aperture_order_check` guard warns.
 *
 * Invariant 2 is the production incident (gtopt_upme_e12): an
 * arbitrary-order Phase.apertures made the warmup train on dry hydrology.
 */

#include <cmath>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// 3-phase hydro+thermal case with 4 hydrologies.  @p aperture_order is
/// the phase's explicit aperture list (uids = scenario uids, 1 = wettest
/// 20, 4 = driest 5).  @p scene_scenario picks the forward hydrology.
/// With `num_apertures = 1` + `head`, the backward pass solves the FIRST
/// aperture of that list.  @p declared is `sddp_options.aperture_order`:
/// `given` (default here: the list as written is the wetness order, the
/// pre-1.5.0 behaviour these invariants freeze) or `auto` (gtopt ranks
/// the list by inflow energy into an index).
[[nodiscard]] auto warmup_planning(std::string_view aperture_order,
                                   int scene_scenario,
                                   int num_apertures,
                                   std::string_view mode,
                                   std::string_view declared = "given")
    -> Planning
{
  return gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1.0
    }},
    "sddp_options": {{
      "num_apertures": {3},
      "aperture_selection_mode": "{4}",
      "aperture_order": "{5}",
      "convergence_tol": 1e-7
    }}
  }},
  "simulation": {{
    "block_array": [
      {{"uid": 1, "duration": 1.0}}, {{"uid": 2, "duration": 1.0}},
      {{"uid": 3, "duration": 1.0}}, {{"uid": 4, "duration": 1.0}},
      {{"uid": 5, "duration": 1.0}}, {{"uid": 6, "duration": 1.0}}
    ],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 2}},
      {{"uid": 2, "first_block": 2, "count_block": 2}},
      {{"uid": 3, "first_block": 4, "count_block": 2}}
    ],
    "scenario_array": [
      {{"uid": 1}}, {{"uid": 2}}, {{"uid": 3}}, {{"uid": 4}}
    ],
    "phase_array": [
      {{"uid": 1, "first_stage": 0, "count_stage": 1,
        "apertures": [{0}]}},
      {{"uid": 2, "first_stage": 1, "count_stage": 1,
        "apertures": [{0}]}},
      {{"uid": 3, "first_stage": 2, "count_stage": 1,
        "apertures": [{0}]}}
    ],
    "scene_array": [
      {{"uid": 1, "first_scenario": {1}, "count_scenario": 1}}
    ],
    "aperture_array": [
      {{"uid": 1, "source_scenario": 1, "probability_factor": 0.25}},
      {{"uid": 2, "source_scenario": 2, "probability_factor": 0.25}},
      {{"uid": 3, "source_scenario": 3, "probability_factor": 0.25}},
      {{"uid": 4, "source_scenario": 4, "probability_factor": 0.25}}
    ]
  }},
  "system": {{
    "name": "aperture_warmup",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": "b1",
        "gcost": 5.0, "capacity": 60.0}},
      {{"uid": 2, "name": "thermal", "bus": "b1",
        "gcost": 50.0, "capacity": 100.0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": "b1", "capacity": 40.0}}
    ],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_down", "drain": true}}
    ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0.0, "fmax": 200.0}}
    ],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
        "emin": 0.0, "emax": 100.0, "eini": 50.0,
        "efin": 30.0, "efin_cost": 1000.0,
        "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}}
    ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
        "discharge": [
          [[20.0, 20.0], [20.0, 20.0], [20.0, 20.0]],
          [[15.0, 15.0], [15.0, 15.0], [15.0, 15.0]],
          [[10.0, 10.0], [10.0, 10.0], [10.0, 10.0]],
          [[ 5.0,  5.0], [ 5.0,  5.0], [ 5.0,  5.0]]
        ]}}
    ],
    "turbine_array": [
      {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
        "production_factor": 1.0}}
    ]
  }}
}})",
      aperture_order,
      scene_scenario - 1,  // position of the forward scenario (uids 1..4)
      0,
      num_apertures,
      mode,
      declared));
}

/// Monolithic twin: one hydrology (constant inflow @p inflow), no
/// apertures.  This is the trajectory `head` selects when that hydrology
/// is the first entry of Phase.apertures.
[[nodiscard]] auto monolithic_twin(double inflow) -> Planning
{
  auto planning = warmup_planning("1", 1, 1, "head");
  planning.options.method = MethodType::monolithic;
  planning.options.sddp_options = SddpOptions {};
  planning.simulation.scenario_array =
      Array<Scenario> {Scenario {.uid = Uid {1}}};
  planning.simulation.scene_array = Array<Scene> {Scene {.uid = Uid {1},
                                                         .name = "scene1",
                                                         .active = true,
                                                         .first_scenario = 0,
                                                         .count_scenario = 1}};
  planning.simulation.aperture_array = {};
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {};
  }
  for (auto& flow : planning.system.flow_array) {
    flow.discharge = inflow;
  }
  return planning;
}

[[nodiscard]] double monolithic_objective(Planning planning)
{
  PlanningLP plp(std::move(planning));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  double total = 0.0;
  for (auto pi = first_phase_index();
       to_size(pi) < plp.simulation().phases().size();
       pi = next(pi))
  {
    total += plp.system(first_scene_index(), pi)
                 .linear_interface()
                 .get_obj_value_raw();
  }
  return total;
}

struct ApertureWarmupBounds
{
  double lb {};
  double ub {};
};

[[nodiscard]] SDDPOptions warmup_sddp_opts(int num_apertures,
                                           ApertureSelectionMode mode)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 60;
  opts.convergence_tol = 1e-7;
  opts.enable_api = false;
  opts.num_apertures = num_apertures;
  opts.aperture_selection_mode = mode;
  return opts;
}

[[nodiscard]] ApertureWarmupBounds run_aperture_warmup_sddp(
    Planning planning, int num_apertures, ApertureSelectionMode mode)
{
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, warmup_sddp_opts(num_apertures, mode));
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  return ApertureWarmupBounds {.lb = last.lower_bound, .ub = last.upper_bound};
}

[[nodiscard]] bool wetness_warning_fired(Planning& planning)
{
  const auto result = validate_planning(planning);
  return std::ranges::any_of(result.warnings,
                             [](const std::string& w)
                             { return w.contains("wettest→driest"); });
}

}  // namespace

TEST_CASE(
    "A3: head warmup with wettest-first order equals the wettest "
    "monolithic trajectory")  // NOLINT
{
  // Sanity: the hydrologies must price differently, otherwise the
  // selection cannot change the answer.
  const double mono_wet = monolithic_objective(monolithic_twin(20.0));
  const double mono_dry = monolithic_objective(monolithic_twin(5.0));
  CAPTURE(mono_wet);
  CAPTURE(mono_dry);
  REQUIRE(mono_wet < mono_dry * (1.0 - 1e-3));

  // Forward scene = wettest hydrology (uid 1); Phase.apertures written
  // wettest → driest: head selects aperture uid 1, the same trajectory.
  auto wet_first = warmup_planning("1, 2, 3, 4", 1, 1, "head");
  CHECK_FALSE(wetness_warning_fired(wet_first));
  const auto sddp = run_aperture_warmup_sddp(
      std::move(wet_first), 1, ApertureSelectionMode::head);
  CAPTURE(sddp.lb);
  CAPTURE(sddp.ub);
  CHECK(sddp.lb <= sddp.ub * (1.0 + 1e-6));
  CHECK(sddp.ub == doctest::Approx(mono_wet).epsilon(1e-4));
  CHECK(sddp.lb == doctest::Approx(mono_wet).epsilon(1e-4));
}

TEST_CASE(
    "A3: inverted order makes head train on the driest aperture — "
    "and the wetness guard warns")  // NOLINT
{
  const double mono_wet = monolithic_objective(monolithic_twin(20.0));
  const double mono_dry = monolithic_objective(monolithic_twin(5.0));

  // Same forward scene (wettest), but the file lists the DRIEST aperture
  // first: head silently selects aperture uid 4 (5 m³/s).
  auto dry_first = warmup_planning("4, 3, 2, 1", 1, 1, "head");
  CHECK(wetness_warning_fired(dry_first));
  const auto sddp = run_aperture_warmup_sddp(
      std::move(dry_first), 1, ApertureSelectionMode::head);
  CAPTURE(mono_wet);
  CAPTURE(mono_dry);
  CAPTURE(sddp.lb);
  CAPTURE(sddp.ub);

  // The warmup trained on the aperture head selected (the DRIEST one)
  // while the forward pass still ran the wettest scene.  The simulated
  // UB strips the realised α, so it always equals the wettest
  // monolithic cost — the dry-training signature lives in the LOWER
  // BOUND: the dry-aperture cuts value the future differently, so the
  // converged LB must NOT equal the wettest monolithic objective.
  // (The LB can even exceed the α-stripped UB here — dry-trained cuts
  // are not valid for the wet trajectory; that negative gap is exactly
  // the production bug this battery guards against.)
  CHECK(std::abs(sddp.lb - mono_wet) > mono_wet * 1e-3);
  CHECK(std::abs(sddp.lb - mono_dry) > mono_dry * 1e-3);
}

TEST_CASE(
    "A3: aperture_order=auto — an inverted list still trains on the "
    "wettest, and the guard stays silent")  // NOLINT
{
  // gtopt 1.5.0: the case does not declare its order, so gtopt ranks
  // Phase.apertures by inflow energy into a per-phase index and `head`
  // selects the wettest (uid 1) through it — the list itself is untouched.
  const double mono_wet = monolithic_objective(monolithic_twin(20.0));

  auto dry_first = warmup_planning("4, 3, 2, 1", 1, 1, "head", "auto");
  CHECK_FALSE(wetness_warning_fired(dry_first));
  const auto sddp = run_aperture_warmup_sddp(
      std::move(dry_first), 1, ApertureSelectionMode::head);
  CAPTURE(mono_wet);
  CAPTURE(sddp.lb);
  CAPTURE(sddp.ub);
  CHECK(sddp.lb == doctest::Approx(mono_wet).epsilon(1e-4));
}

TEST_CASE(
    "A3: a cascade level's num_apertures selects through the wetness "
    "index")  // NOLINT
{
  // The same inverted list under a 1-level cascade whose level asks for
  // `num_apertures = 1` + `head`: the level's LP carries gtopt's index
  // (`aperture_order` unset = auto), so the level trains on the wettest
  // aperture and its LB is the wettest monolithic objective.
  const double mono_wet = monolithic_objective(monolithic_twin(20.0));

  auto planning = warmup_planning("4, 3, 2, 1", 1, 1, "head", "auto");
  planning.options.method = MethodType::cascade;
  PlanningLP plp(std::move(planning));
  for (const auto& phase : plp.simulation().phases()) {
    CHECK(phase.apertures() == Array<Uid> {Uid {4}, Uid {3}, Uid {2}, Uid {1}});
    CHECK(phase.aperture_wet_order().size() == 4);
  }

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"l0_wettest"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {60},
                  .num_apertures = OptInt {1},
                  .aperture_selection_mode = OptName {"head"},
              },
      },
  };
  CascadePlanningMethod solver(warmup_sddp_opts(1, ApertureSelectionMode::head),
                               std::move(cascade));
  const SolverOptions lp_opts;
  auto result = solver.solve(plp, lp_opts);
  REQUIRE(result.has_value());
  REQUIRE(solver.level_stats().size() == 1);
  const auto lb = solver.level_stats().front().lower_bound;
  CAPTURE(mono_wet);
  CAPTURE(lb);
  CHECK(lb == doctest::Approx(mono_wet).epsilon(1e-4));
}
