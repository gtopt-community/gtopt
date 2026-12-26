// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_reforward.cpp
 * @brief     `aperture_infeasibility = feasibility_cut_reforward` (PLP
 *            `plp-fasedual.f` handling of infeasible backward openings)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * PLP (CEN65 `plp-fasedual.f:713-901`): an infeasible backward opening of
 * stage t gets an elastic feasibility cut on stage t-1 of the same
 * simulation AT ONCE; after the stage's openings, the forward pass of that
 * simulation is re-run over t-1..t ("Fase dual reducida", while the
 * iteration is below DualFactIter) or to the horizon end (then the
 * backward restarts at the last stage), and the openings of t are solved
 * again before the optimality cut is built.  FactMXC caps the cycles.
 *
 * Coverage:
 *  1. Option plumbing: enum names / alias, `builds_aperture_fcuts`, JSON,
 *     merge, PlanningOptionsLP accessor, runtime default, cascade level.
 *  2. ApertureDropTracker re-forward counters.
 *  3. SDDP on a 3-phase, 1-reservoir, 2-aperture hydro fixture whose dry
 *     aperture is infeasible at the first trial state:
 *       - `drop` drops it;
 *       - `feasibility_cut_reforward` (reduced window) installs the cut on
 *         p2, re-runs the forward over p2..p3, re-solves the apertures of
 *         p3 (now all feasible) and installs the optimality cut, all in
 *         iteration 1;
 *       - the full window (aperture_fcut_reduced_iterations = 0) with the
 *         infeasibility at p2 re-forwards p1..p3 and restarts the backward
 *         at p3;
 *       - `fact_max_cycles = 0` falls back to drop and renormalise;
 *       - `aperture_fcut_sharing` stages a copy for the other scene only.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/update_context.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

// ─── 1. Option plumbing ─────────────────────────────────────────────────────

namespace
{

class ReforwardTestableCascade : public CascadePlanningMethod
{
public:
  using CascadePlanningMethod::CascadePlanningMethod;

  [[nodiscard]] auto level_opts(
      const std::optional<CascadeLevelMethod>& level) const -> SDDPOptions
  {
    return build_level_sddp_opts(level, -1);
  }
};

}  // namespace

TEST_CASE(  // NOLINT
    "ApertureInfeasibilityMode - feasibility_cut_reforward names and alias")
{
  CHECK(enum_name(ApertureInfeasibilityMode::feasibility_cut_reforward)
        == "feasibility_cut_reforward");
  CHECK(enum_from_name<ApertureInfeasibilityMode>("feasibility_cut_reforward")
            .value_or(ApertureInfeasibilityMode::drop)
        == ApertureInfeasibilityMode::feasibility_cut_reforward);
  CHECK(enum_from_name<ApertureInfeasibilityMode>("reforward")
            .value_or(ApertureInfeasibilityMode::drop)
        == ApertureInfeasibilityMode::feasibility_cut_reforward);

  CHECK_FALSE(builds_aperture_fcuts(ApertureInfeasibilityMode::drop));
  CHECK(builds_aperture_fcuts(ApertureInfeasibilityMode::feasibility_cut));
  CHECK(builds_aperture_fcuts(
      ApertureInfeasibilityMode::feasibility_cut_reforward));

  // The default stays `feasibility_cut` (today's behaviour).
  const SDDPOptions runtime;
  CHECK(runtime.aperture_infeasibility
        == ApertureInfeasibilityMode::feasibility_cut);
  CHECK(runtime.aperture_fcut_reduced_iterations == 10);
  CHECK(default_aperture_fcut_reduced_iterations == 10);
  CHECK(runtime.fact_max_cycles == 500);
}

TEST_CASE(  // NOLINT
    "SddpOptions - aperture_fcut_reduced_iterations JSON, merge, accessor")
{
  SUBCASE("JSON")
  {
    const auto opts = daw::json::from_json<SddpOptions>(std::string_view {
        R"({"aperture_infeasibility": "reforward",
            "aperture_fcut_reduced_iterations": 3})"});
    CHECK(opts.aperture_infeasibility.value_or(ApertureInfeasibilityMode::drop)
          == ApertureInfeasibilityMode::feasibility_cut_reforward);
    CHECK(opts.aperture_fcut_reduced_iterations.value_or(-1) == 3);

    const auto none =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(none.aperture_fcut_reduced_iterations.has_value());

    // Round trip keeps the canonical name.
    const auto text = daw::json::to_json(opts);
    CHECK(text.contains(R"("feasibility_cut_reforward")"));
    CHECK(text.contains(R"("aperture_fcut_reduced_iterations")"));
  }

  SUBCASE("merge")
  {
    SddpOptions base;
    base.aperture_fcut_reduced_iterations = 4;
    SddpOptions overlay;
    base.merge(std::move(overlay));
    CHECK(base.aperture_fcut_reduced_iterations.value_or(-1) == 4);
    SddpOptions overlay2;
    overlay2.aperture_fcut_reduced_iterations = 0;
    base.merge(std::move(overlay2));
    CHECK(base.aperture_fcut_reduced_iterations.value_or(-1) == 0);
  }

  SUBCASE("PlanningOptionsLP accessor")
  {
    {
      PlanningLP plp(make_3phase_hydro_planning());
      CHECK(plp.options().sddp_aperture_fcut_reduced_iterations() == 10);
    }
    auto planning = make_3phase_hydro_planning();
    planning.options.sddp_options.aperture_fcut_reduced_iterations = 2;
    PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_fcut_reduced_iterations() == 2);
  }

  SUBCASE("cascade level override")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.aperture_fcut_reduced_iterations = 7;
    const ReforwardTestableCascade cascade(std::move(base), CascadeOptions {});
    CascadeLevelMethod level;
    level.aperture_infeasibility = OptName {"reforward"};
    level.aperture_fcut_reduced_iterations = OptInt {1};
    const auto opts = cascade.level_opts(level);
    CHECK(opts.aperture_infeasibility
          == ApertureInfeasibilityMode::feasibility_cut_reforward);
    CHECK(opts.aperture_fcut_reduced_iterations == 1);
    CHECK(cascade.level_opts(CascadeLevelMethod {})
              .aperture_fcut_reduced_iterations
          == 7);

    CascadeLevelMethod a;
    CascadeLevelMethod b;
    b.aperture_fcut_reduced_iterations = OptInt {5};
    a.merge(b);
    CHECK(a.aperture_fcut_reduced_iterations.value_or(-1) == 5);
  }
}

// ─── 2. Tracker counters ───────────────────────────────────────────────────

TEST_CASE("ApertureDropTracker - re-forward counters")  // NOLINT
{
  ApertureDropTracker tracker;
  const IterationIndex it0 {0};
  const IterationIndex it1 {1};

  // Iteration 0: one infeasible aperture cut, re-forwarded (reduced), then
  // a second cell whose re-forward failed and whose aperture was dropped.
  const std::vector<ApertureDrop> cut {
      {
          .aperture_uid = Uid {2},
          .infeasible = true,
          .feasibility_cut = true,
      },
  };
  std::ignore = tracker.record(
      make_uid<Scene>(1), make_uid<Phase>(3), it0, /*n_solves=*/2, cut);
  tracker.record_reforward(it0, /*full=*/false, /*ok=*/true);
  tracker.record_reforward(it0, /*full=*/true, /*ok=*/false);
  const std::vector<ApertureDrop> dropped {
      {
          .aperture_uid = Uid {2},
          .infeasible = true,
      },
  };
  std::ignore = tracker.record(
      make_uid<Scene>(1), make_uid<Phase>(2), it0, /*n_solves=*/2, dropped);
  tracker.record_fcut_capped(it1);

  const auto c0 = tracker.iteration_counts(it0);
  CHECK(c0.fcuts == 1);
  CHECK(c0.infeasible == 1);
  CHECK(c0.infeasible_solves() == 2);
  CHECK(c0.reforwards == 2);
  CHECK(c0.reforwards_full == 1);
  CHECK(c0.reforward_failures == 1);
  CHECK(c0.fcut_capped == 0);

  const auto c1 = tracker.iteration_counts(it1);
  CHECK(c1.fcut_capped == 1);
  CHECK(c1.reforwards == 0);

  const auto empty = tracker.iteration_counts(IterationIndex {9});
  CHECK(empty.reforwards == 0);
  CHECK(empty.infeasible_solves() == 0);

  const auto sum = tracker.summary();
  CHECK(sum.reforwards == 2);
  CHECK(sum.reforwards_full == 1);
  CHECK(sum.reforward_failures == 1);
  CHECK(sum.fcut_capped == 1);

  ApertureSummary total {};
  total.accumulate(sum);
  total.accumulate(sum);
  CHECK(total.reforwards == 4);
  CHECK(total.fcut_capped == 2);

  tracker.reset();
  CHECK(tracker.summary().reforwards == 0);
}

// ─── 3. SDDP on the tiny hydro fixture ─────────────────────────────────────

namespace
{

/// Where the dry aperture is infeasible at the first trial state.
enum class DryPhase : std::uint8_t
{
  last,  ///< p3 (hard efin = 20): cut on p2, reduced window p2..p3
  middle,  ///< p2 (hard emin = 20 at stage 2): cut on p1
};

/// 3 phases x 1 block (1 h), 1 reservoir (no spillway), hydro 30 MW at
/// 1 $/MWh, thermal 60 MW at 100 $/MWh, demand 40 MW.  Scenario 1 is the
/// forward data; the apertures are scenario 1 (base) and scenario
/// `num_scenes + 1` (dry), weight 0.5 each.  With @p num_scenes = 2 a
/// second scene runs a copy of scenario 1.
///
/// DryPhase::last — eini 50, efin 20; base inflow 10/10/20, dry 10/10/0.
///   Forward i1 (no cuts yet, hydro flat out): v1 = 30, v2 = 10, p3 base
///   feasible.  Dry at p3: 10 + 0 - q >= 20 is infeasible → cut v2 >= 20
///   on p2.  Re-forward p2: v2 = 20 (q = 20); dry at p3 then feasible.
/// DryPhase::middle — eini 30, emin 20 at stage 2, no efin; base inflow
///   10/20/10, dry 10/0/10.  Forward i1: v1 = 10, v2 = 20.  Dry at p2:
///   10 + 0 - q >= 20 infeasible → cut v1 >= 20 on p1; re-forward p1
///   gives v1 = 20 and dry at p2 is feasible.
auto make_reforward_planning(DryPhase dry, int num_scenes = 1) -> Planning
{
  constexpr std::size_t num_phases = 3;
  const bool last = dry == DryPhase::last;

  using Vec2D = std::vector<std::vector<double>>;
  const Vec2D base = last ? Vec2D {{10.0}, {10.0}, {20.0},}
                          : Vec2D {{10.0}, {20.0}, {10.0},};
  const Vec2D dry_inflow = last ? Vec2D {{10.0}, {10.0}, {0.0},}
                                : Vec2D {{10.0}, {0.0}, {10.0},};
  const auto n_scenes = static_cast<std::size_t>(num_scenes);
  std::vector<Vec2D> inflow_3d(n_scenes, base);
  inflow_3d.push_back(dry_inflow);

  Array<Scenario> scenario_array;
  scenario_array.reserve(n_scenes + 1);
  const double p_scenario = 1.0 / static_cast<double>(num_scenes + 1);
  for (int s = 0; s <= num_scenes; ++s) {
    scenario_array.push_back(Scenario {
        .uid = Uid {s + 1},
        .probability_factor = p_scenario,
    });
  }
  Array<Scene> scene_array;
  scene_array.reserve(n_scenes);
  for (int s = 0; s < num_scenes; ++s) {
    scene_array.push_back(Scene {
        .uid = Uid {s + 1},
        .name = std::format("scene{}", s + 1),
        .active = true,
        .first_scenario = static_cast<Size>(s),
        .count_scenario = 1,
    });
  }
  const Uid dry_uid {num_scenes + 1};

  Array<Phase> phase_array = make_single_stage_phases(num_phases);
  for (auto& phase : phase_array) {
    phase.apertures = {
        Uid {1},
        Uid {2},
    };
  }

  Simulation simulation = {
      .block_array = make_uniform_blocks(num_phases, 1.0),
      .stage_array = make_uniform_stages(num_phases, 1),
      .scenario_array = std::move(scenario_array),
      .phase_array = std::move(phase_array),
      .scene_array = std::move(scene_array),
      .aperture_array =
          {
              Aperture {
                  .uid = Uid {1},
                  .source_scenario = Uid {1},
                  .probability_factor = 0.5,
              },
              Aperture {
                  .uid = Uid {2},
                  .source_scenario = dry_uid,
                  .probability_factor = 0.5,
              },
          },
  };

  Reservoir rsv {
      .uid = Uid {1},
      .name = "rsv1",
      .junction = Uid {1},
      .capacity = 200.0,
      .emin =
          std::vector<std::vector<double>> {
              {0.0},
              {last ? 0.0 : 20.0},
              {0.0},
          },
      .emax = 200.0,
      .eini = last ? 50.0 : 30.0,
      .fmin = -1000.0,
      .fmax = +1000.0,
      .flow_conversion_rate = 1.0,
  };
  if (last) {
    rsv.efin = 20.0;
  }

  Flow inflow;
  inflow.uid = Uid {1};
  inflow.name = "inflow";
  inflow.direction = 1;
  inflow.junction = Uid {1};
  inflow.discharge = STBRealFieldSched {std::move(inflow_3d)};

  PlanningOptions options;
  options.model_options.demand_fail_cost = 10'000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "sddp_aperture_reforward",
              .bus_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "b1",
                      },
                  },
              .demand_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "load",
                          .bus = Uid {1},
                          .capacity = 40.0,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "hydro",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 30.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "thermal",
                          .bus = Uid {1},
                          .gcost = 100.0,
                          .capacity = 60.0,
                      },
                  },
              .junction_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "j_up",
                      },
                      {
                          .uid = Uid {2},
                          .name = "j_down",
                          .drain = true,
                      },
                  },
              .waterway_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "ww1",
                          .junction_a = Uid {1},
                          .junction_b = Uid {2},
                          .fmin = 0.0,
                          .fmax = 100.0,
                      },
                  },
              .flow_array =
                  {
                      std::move(inflow),
                  },
              .reservoir_array =
                  {
                      std::move(rsv),
                  },
              .turbine_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "tur1",
                          .waterway = Uid {1},
                          .generator = Uid {1},
                          .production_factor = 1.0,
                      },
                  },
          },
  };
}

struct ReforwardRun
{
  std::vector<SDDPIterationResult> results;
  ApertureSummary summary {};
  int built {};
  int committed {};
  std::size_t pending_at_end {};
  /// Aperture feasibility cuts in the cut store.
  std::vector<StoredCut> afcuts {};
  /// Phases (index) visited by the forward passes of iteration 1.
  std::vector<int> first_iteration_forward {};
};

struct ReforwardSetup
{
  ApertureInfeasibilityMode mode {
      ApertureInfeasibilityMode::feasibility_cut_reforward};
  int max_iterations {3};
  std::optional<int> reduced_iterations {};
  std::optional<int> fact_max_cycles {};
  bool sharing {false};
  int num_scenes {1};
  std::optional<double> aperture_timeout {};
  CutSharingMode cut_sharing {CutSharingMode::none};
  /// PAMPL user constraint added to the case (empty: none).
  std::string user_constraint {};
};

auto run_reforward(const std::string& solver,
                   DryPhase dry,
                   const ReforwardSetup& setup) -> ReforwardRun
{
  auto planning = make_reforward_planning(dry, setup.num_scenes);
  planning.options.lp_matrix_options.solver_name = solver;
  if (!setup.user_constraint.empty()) {
    planning.system.user_constraint_array.push_back({
        .uid = Uid {1},
        .name = "scene1_reserve",
        .expression = setup.user_constraint,
    });
  }
  PlanningLP plp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = setup.max_iterations;
  sddp_opts.convergence_tol = 1e-6;
  sddp_opts.enable_api = false;
  sddp_opts.apertures = std::nullopt;
  sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
  sddp_opts.aperture_infeasibility = setup.mode;
  // Pinned to the pre-1.4 `aperture_failure_value` (the default is now
  // `wettest`): these fixtures assert the drop accounting.
  sddp_opts.aperture_failure_value = ApertureFailureValue::drop_weighting;
  sddp_opts.aperture_fcut_after_drops = 0;
  sddp_opts.aperture_fcut_sharing = setup.sharing;
  if (setup.reduced_iterations.has_value()) {
    sddp_opts.aperture_fcut_reduced_iterations = *setup.reduced_iterations;
  }
  if (setup.fact_max_cycles.has_value()) {
    sddp_opts.fact_max_cycles = *setup.fact_max_cycles;
  }
  if (setup.aperture_timeout.has_value()) {
    sddp_opts.aperture_timeout = *setup.aperture_timeout;
  }
  sddp_opts.cut_sharing = setup.cut_sharing;

  SDDPMethod sddp(plp, sddp_opts);
  ReforwardRun run;
  bool first_done = false;
  sddp.set_forward_phase_observer(
      [&](SceneIndex scene, PhaseIndex phase)
      {
        // Scene 0 only (the observer runs on the scene's own thread).
        if (!first_done && scene == SceneIndex {0}) {
          run.first_iteration_forward.push_back(static_cast<int>(phase));
        }
      });
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& /*r*/)
      {
        first_done = true;
        return false;
      });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  run.results = std::move(*results);
  run.summary = sddp.aperture_drop_tracker().summary();
  run.built = sddp.built_aperture_fcut_count();
  run.committed = sddp.committed_aperture_fcut_count();
  run.pending_at_end = sddp.pending_aperture_fcut_count();
  for (const auto& sc : sddp.stored_cuts()) {
    if (sc.type == CutType::Feasibility && sc.extra >= sddp_afcut_extra_base) {
      run.afcuts.push_back(sc);
    }
  }
  return run;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_infeasibility=drop drops the dry aperture")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto run = run_reforward(solver,
                                 DryPhase::last,
                                 ReforwardSetup {
                                     .mode = ApertureInfeasibilityMode::drop,
                                     .max_iterations = 1,
                                 });
  const auto& first = run.results.front();
  CHECK(first.apertures_dropped >= 1);
  CHECK(first.aperture_fcuts == 0);
  CHECK(first.aperture_reforwards == 0);
  CHECK(run.built == 0);
  CHECK(run.afcuts.empty());
  CHECK(run.summary.reforwards == 0);
  // One forward sweep p1..p3, no re-forward.
  CHECK(run.first_iteration_forward == std::vector<int> {0, 1, 2});
}

TEST_CASE(  // NOLINT
    "SDDPMethod - feasibility_cut_reforward: cut, reduced re-forward, "
    "re-solve in the same iteration")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto run = run_reforward(solver, DryPhase::last, ReforwardSetup {});

  const auto& first = run.results.front();
  // The dry aperture of p3 was cut (not dropped), the scene re-forwarded
  // p2..p3 once, and the re-solve found every aperture feasible.
  CHECK(first.aperture_fcuts >= 1);
  CHECK(first.aperture_reforwards >= 1);
  CHECK(first.apertures_dropped == 0);
  CHECK(run.summary.reforwards_full == 0);
  CHECK(run.summary.reforward_failures == 0);
  CHECK(run.summary.fcut_capped == 0);
  CHECK(run.summary.fcut_fallbacks == 0);

  // Forward of iteration 1: p1 p2 p3, then the reduced re-forward p2 p3.
  REQUIRE(run.first_iteration_forward.size() >= 5);
  CHECK(std::vector<int> {run.first_iteration_forward.begin(),
                          run.first_iteration_forward.begin() + 5}
        == std::vector<int> {0, 1, 2, 1, 2});

  // Installed at once on p2 of its own scene: no staging, built == rows.
  CHECK(run.built >= 1);
  CHECK(run.committed == run.built);
  CHECK(run.pending_at_end == 0);
  REQUIRE_FALSE(run.afcuts.empty());
  for (const auto& sc : run.afcuts) {
    CHECK(sc.extra
          >= sddp_afcut_extra_base + sddp_afcut_reforward_extra_offset);
    CHECK(sc.phase_uid == make_uid<Phase>(2));
    CHECK_FALSE(sc.coefficients.empty());
  }
  // Optimality cuts were still built in iteration 1 (p2 and p1).
  CHECK(first.cuts_added >= 2);

  // Every later iteration starts from the cut: nothing infeasible.
  for (std::size_t i = 1; i < run.results.size(); ++i) {
    CAPTURE(i);
    CHECK(run.results[i].apertures_dropped == 0);
    CHECK(run.results[i].aperture_reforwards == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - feasibility_cut_reforward: full window re-forwards to the "
    "last phase and restarts the backward")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto run = run_reforward(solver,
                                 DryPhase::middle,
                                 ReforwardSetup {
                                     .max_iterations = 1,
                                     .reduced_iterations = 0,
                                 });
  const auto& first = run.results.front();
  CHECK(first.aperture_fcuts >= 1);
  CHECK(first.apertures_dropped == 0);
  CHECK(run.summary.reforwards >= 1);
  CHECK(run.summary.reforwards_full == run.summary.reforwards);
  CHECK(run.summary.reforward_failures == 0);
  // Cut on p1 (the source of the infeasible p2).
  REQUIRE_FALSE(run.afcuts.empty());
  for (const auto& sc : run.afcuts) {
    CHECK(sc.phase_uid == make_uid<Phase>(1));
  }
  // Forward p1..p3, then the full re-forward p1..p3.
  REQUIRE(run.first_iteration_forward.size() >= 6);
  CHECK(std::vector<int> {run.first_iteration_forward.begin(),
                          run.first_iteration_forward.begin() + 6}
        == std::vector<int> {0, 1, 2, 0, 1, 2});
  // p3 cut, the restarted p3 cut, the p2 cut after the re-solve.
  CHECK(first.cuts_added >= 3);
}

TEST_CASE(  // NOLINT
    "SDDPMethod - feasibility_cut_reforward: fact_max_cycles = 0 drops")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto run = run_reforward(solver,
                                 DryPhase::last,
                                 ReforwardSetup {
                                     .max_iterations = 1,
                                     .fact_max_cycles = 0,
                                 });
  const auto& first = run.results.front();
  CHECK(first.apertures_dropped >= 1);
  CHECK(first.aperture_fcuts == 0);
  CHECK(first.aperture_reforwards == 0);
  CHECK(run.summary.fcut_capped >= 1);
  CHECK(run.afcuts.empty());
}

TEST_CASE(  // NOLINT
    "SDDPMethod - feasibility_cut_reforward: sharing copies the cut to the "
    "other scene at the iteration boundary")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto shared = run_reforward(solver,
                                    DryPhase::last,
                                    ReforwardSetup {
                                        .max_iterations = 1,
                                        .sharing = true,
                                        .num_scenes = 2,
                                    });
  // Each scene installs its own cut at once; the commit adds each one to
  // the OTHER scene only (never a second copy on its own scene).
  CHECK(shared.built >= 2);
  CHECK(shared.committed == 2 * shared.built);
  CHECK(shared.pending_at_end == 0);
  CHECK(std::ssize(shared.afcuts) == shared.committed);
  CHECK(shared.results.front().apertures_dropped == 0);

  const auto local = run_reforward(solver,
                                   DryPhase::last,
                                   ReforwardSetup {
                                       .max_iterations = 1,
                                       .num_scenes = 2,
                                   });
  CHECK(local.committed == local.built);
  CHECK(std::ssize(local.afcuts) == local.built);
}

// A feasibility cut is valid only for the aperture LPs it was built on.
// Scenario 1 carries a user constraint the aperture does not rewrite
// (efin >= 30 at stage 3, scenario 1 only), so the dry aperture of scene 1
// needs v2 >= 30 while scene 2 needs only v2 >= 20.  Copying scene 1's
// cut to scene 2 would remove scene 2's feasible states v2 in [20, 30):
// the start-up exchangeability check puts the scenes in two groups and
// the cuts stay on their own scene.
TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_fcut_sharing never copies a cut to a scene with "
    "other aperture LPs")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const auto mode : {ApertureInfeasibilityMode::feasibility_cut,
                          ApertureInfeasibilityMode::feasibility_cut_reforward})
  {
    CAPTURE(enum_name(mode));
    const auto run = run_reforward(
        solver,
        DryPhase::last,
        ReforwardSetup {
            .mode = mode,
            .max_iterations = 1,
            .sharing = true,
            .num_scenes = 2,
            .user_constraint = R"(reservoir("rsv1").efin >= 30, )"
                               R"(for(scenario in {1}, stage in {3}))",
        });
    CHECK(run.built >= 2);
    // No copy: every committed cut sits on the scene that built it.
    CHECK(run.committed == run.built);
    CHECK(std::ssize(run.afcuts) == run.built);
    // Scene 2's own cut asks v2 >= 20 only (never scene 1's v2 >= 30).
    for (const auto& sc : run.afcuts) {
      if (sc.scene_uid != make_uid<Scene>(2)) {
        continue;
      }
      REQUIRE(sc.coefficients.size() == 1);
      const double pi = sc.coefficients.front().second;
      REQUIRE(pi > 0.0);
      CHECK(sc.rhs / pi <= 20.0 + 1e-6);
    }
  }
}

// ─── re-forward under low_memory = compress (internal #920) ──────────────
//
// CEN plp_2y run B (reforward, compress, multicut, full_cross) showed the
// "solved state was dropped" warning and an LB dip at iteration 2.  The
// warning was a false positive of the elastic forward path (clone stats
// merged into the phase LP), not of the re-forward; the re-forward itself
// must keep every captured state and a non-decreasing LB once the cut
// model exists.  Here every phase's cost-to-go is >= 0 and the cuts cannot
// extrapolate below 0 inside the reservoir box, so the LB of the
// bootstrap iteration (alpha pinned at 0) is a true bound and the LB must
// not decrease over the iterations.

TEST_CASE(  // NOLINT
    "SDDPMethod - feasibility_cut_reforward under low_memory compress: "
    "monotone LB, no dropped state")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }

  for (const auto sharing : {CutSharingMode::none, CutSharingMode::multicut}) {
    CAPTURE(enum_name(sharing));
    auto planning = make_reforward_planning(DryPhase::last, /*num_scenes=*/2);
    planning.options.lp_matrix_options.solver_name = solver;
    planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
    PlanningLP plp(std::move(planning));

    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 3;
    sddp_opts.convergence_tol = 0.0;
    sddp_opts.stationary_tol = 0.0;
    sddp_opts.enable_api = false;
    sddp_opts.apertures = std::nullopt;
    sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
    sddp_opts.aperture_infeasibility =
        ApertureInfeasibilityMode::feasibility_cut_reforward;
    sddp_opts.aperture_failure_value = ApertureFailureValue::drop_weighting;
    sddp_opts.aperture_fcut_after_drops = 0;
    sddp_opts.cut_sharing = sharing;
    sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
    sddp_opts.low_memory_mode = LowMemoryMode::compress;

    const auto dropped_before = state_reader_dropped_count().load();
    SDDPMethod sddp(plp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE(results->size() >= 2);

    // The re-forward ran in iteration 1 and never failed.
    const auto& first = results->front();
    CHECK(first.aperture_fcuts >= 1);
    CHECK(first.aperture_reforwards >= 1);
    CHECK(first.apertures_dropped == 0);
    const auto summary = sddp.aperture_drop_tracker().summary();
    CHECK(summary.reforward_failures == 0);

    // LB non-decreasing over the iterations.
    for (std::size_t i = 1; i < results->size(); ++i) {
      CAPTURE(i);
      const double prev = (*results)[i - 1].lower_bound;
      const double cur = (*results)[i].lower_bound;
      CHECK(cur >= prev - (1e-6 * std::max(1.0, std::abs(prev))));
    }

    // No state read fell back after an optimal solve of its own LP.
    CHECK(state_reader_dropped_count().load() == dropped_before);
  }
}

// ─── aperture_timeout on the per-scene backward path ──────────────────────
//
// Regression: `backward_pass_with_apertures` (the per-scene loop used with
// cut_sharing = none, the default, and by the async path) passed 0.0 as
// the aperture time limit, so the 30 s `aperture_timeout` default was
// silently disabled there.  The drop WARNING names the limit in force.

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_timeout reaches the per-scene backward path")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const auto sharing : {CutSharingMode::none, CutSharingMode::multicut}) {
    CAPTURE(enum_name(sharing));
    const gtopt::test::LogCapture logs(8192);
    const auto run = run_reforward(solver,
                                   DryPhase::last,
                                   ReforwardSetup {
                                       .mode = ApertureInfeasibilityMode::drop,
                                       .max_iterations = 1,
                                       .aperture_timeout = 12.5,
                                       .cut_sharing = sharing,
                                   });
    CHECK(run.results.front().apertures_dropped >= 1);
    CHECK(logs.contains("at the 12.5s aperture_timeout"));
    CHECK_FALSE(logs.contains("at the 0.0s aperture_timeout"));
  }
}
