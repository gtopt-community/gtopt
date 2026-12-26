// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_dependent_hydrology.cpp
 * @brief     Tests for dependent-hydrology stages in the SDDP apertures
 * @date      2026-12-06
 *
 * `Stage.dependent_hydrology` (PLP `FDesh = T`) + `Flow.independent_hydrology`
 * (PLP `Hid_Indep = T`): in a flagged stage a backward aperture re-draws
 * only the flagged flows, every other flow keeps the scene's own inflow.
 * `sddp_options.dependent_hydrology_mode = off` ignores the stage flag.
 */

#include <cmath>
#include <cstddef>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/json/json_flow.hpp>
#include <gtopt/json/json_phase.hpp>
#include <gtopt/json/json_stage.hpp>
#include <gtopt/phase_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int kDhStages = 3;
constexpr int kDhBlocks = 4;

/// One [scenario][stage][block] schedule with a value per scenario.
[[nodiscard]] auto dh_per_scenario(double scen1, double scen2)
    -> std::vector<std::vector<std::vector<double>>>
{
  const std::vector<double> row1(kDhBlocks, scen1);
  const std::vector<double> row2(kDhBlocks, scen2);
  return {
      std::vector<std::vector<double>>(kDhStages, row1),
      std::vector<std::vector<double>>(kDhStages, row2),
  };
}

struct DepHydroCase
{
  bool dependent_stages {false};  ///< flag every stage
  bool snow_independent {false};
  bool rain_independent {false};
  double rain1 {6.0};  ///< rain inflow of scenario 1
  double rain2 {1.0};  ///< rain inflow of scenario 2
  bool apertures {true};
  /// Probability of the wet aperture (the dry one gets the rest).  The
  /// scenes are equiprobable, so 0.5 makes "re-draw from the apertures"
  /// and "keep the scene's own hydrology" the same expectation.
  double wet_aperture_prob {0.5};
  DependentHydrologyMode mode {DependentHydrologyMode::apertures};
  CutSharingMode sharing {CutSharingMode::multicut};
  ApertureChunkMode chunk {ApertureChunkMode::per_scene};
  ApertureSolveMode solve {ApertureSolveMode::warm};
  ForwardSamplingMode sampling {ForwardSamplingMode::persistent};
  /// Bit k flags stage k `dependent_hydrology` (on top of
  /// `dependent_stages`, which flags every stage).
  unsigned dependent_mask {0};
  /// Load of the single demand [MW]; the fixture's default is 80.
  double demand {80.0};
  int max_iterations {12};
  /// Bit k sets `Phase.hydro_dependent` on phase k.
  unsigned phase_mask {0};
};

/// The 2-scene 3-phase hydro fixture with a wet (1) and a dry (2)
/// scenario: a "snow" and a "rain" inflow on the reservoir junction, one
/// aperture per scenario in every phase.
[[nodiscard]] auto dh_make_planning(const DepHydroCase& c) -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.system.flow_array = {
      {
          .uid = Uid {1},
          .name = "snow",
          .direction = 1,
          .junction = Uid {1},
          .discharge = dh_per_scenario(12.0, 3.0),
          .independent_hydrology =
              c.snow_independent ? OptBool {true} : OptBool {},
      },
      {
          .uid = Uid {2},
          .name = "rain",
          .direction = 1,
          .junction = Uid {1},
          .discharge = dh_per_scenario(c.rain1, c.rain2),
          .independent_hydrology =
              c.rain_independent ? OptBool {true} : OptBool {},
      },
  };
  unsigned k = 0;
  for (auto& stage : planning.simulation.stage_array) {
    if (c.dependent_stages || ((c.dependent_mask >> k) & 1U) != 0U) {
      stage.dependent_hydrology = true;
    }
    ++k;
  }
  planning.system.demand_array.front().capacity = c.demand;
  unsigned pk = 0;
  for (auto& phase : planning.simulation.phase_array) {
    if (((c.phase_mask >> pk) & 1U) != 0U) {
      phase.hydro_dependent = true;
    }
    ++pk;
  }
  planning.simulation.aperture_array = Array<Aperture> {
      Aperture {
          .uid = Uid {1},
          .source_scenario = Uid {1},
          .probability_factor = c.wet_aperture_prob,
      },
      Aperture {
          .uid = Uid {2},
          .source_scenario = Uid {2},
          .probability_factor = 1.0 - c.wet_aperture_prob,
      },
  };
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {
        Uid {1},
        Uid {2},
    };
  }
  return planning;
}

/// Bounds and stored cuts of one solve.
struct DhRun
{
  double upper {0.0};
  double lower {0.0};
  std::vector<StoredCut> cuts {};
};

/// Solve the case; bounds of the last iteration plus every stored cut.
[[nodiscard]] auto dh_solve(const DepHydroCase& c) -> DhRun
{
  PlanningLP planning_lp(dh_make_planning(c));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = c.max_iterations;
  sddp_opts.convergence_tol = 1e-9;
  sddp_opts.stationary_tol = 0.0;
  sddp_opts.cut_sharing = c.sharing;
  sddp_opts.aperture_solve_mode = c.solve;
  sddp_opts.aperture_chunk_mode = c.chunk;
  sddp_opts.forward_sampling = c.sampling;
  sddp_opts.enable_api = false;
  sddp_opts.dependent_hydrology_mode = c.mode;
  if (!c.apertures) {
    sddp_opts.apertures = std::vector<Uid> {};  // pure Benders backward
  }

  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  return {
      .upper = last.upper_bound,
      .lower = last.lower_bound,
      .cuts = sddp.stored_cuts(),
  };
}

/// Converged (upper, lower) bounds of the case.
[[nodiscard]] auto dh_solve_bounds(const DepHydroCase& c)
    -> std::pair<double, double>
{
  const auto run = dh_solve(c);
  return {run.upper, run.lower};
}

/// Same cuts: count, owner, phase, rhs and coefficients (bit for bit).
void dh_check_same_cuts(const std::vector<StoredCut>& a,
                        const std::vector<StoredCut>& b)
{
  REQUIRE(a.size() == b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    CHECK(a[i].phase_uid == b[i].phase_uid);
    CHECK(a[i].scene_uid == b[i].scene_uid);
    CHECK(a[i].rhs == b[i].rhs);  // bit for bit
    CHECK(a[i].coefficients == b[i].coefficients);
  }
}

constexpr double kDhTol = 1e-6;

}  // namespace

TEST_CASE("Stage.dependent_hydrology JSON round trip")  // NOLINT
{
  const auto stage = daw::json::from_json<Stage>(
      R"({"uid":3,"first_block":0,"count_block":4,"dependent_hydrology":true})");
  CHECK(stage.dependent_hydrology.value_or(false));
  const auto back = daw::json::from_json<Stage>(daw::json::to_json(stage));
  CHECK(back.dependent_hydrology.value_or(false));

  const auto plain = daw::json::from_json<Stage>(
      R"({"uid":3,"first_block":0,"count_block":4})");
  CHECK_FALSE(plain.dependent_hydrology.has_value());
}

TEST_CASE("Flow.independent_hydrology JSON round trip")  // NOLINT
{
  const auto flow = daw::json::from_json<Flow>(
      R"({"uid":7,"name":"rain","junction":1,"discharge":4.0,)"
      R"("independent_hydrology":true})");
  CHECK(flow.independent_hydrology.value_or(false));
  const auto back = daw::json::from_json<Flow>(daw::json::to_json(flow));
  CHECK(back.independent_hydrology.value_or(false));

  const auto plain = daw::json::from_json<Flow>(
      R"({"uid":7,"name":"rain","junction":1,"discharge":4.0})");
  CHECK_FALSE(plain.independent_hydrology.has_value());
}

TEST_CASE("dependent_hydrology_mode defaults to apertures")  // NOLINT
{
  const SddpOptions opts;
  CHECK_FALSE(opts.dependent_hydrology_mode.has_value());

  const PlanningLP plp(dh_make_planning({}));
  CHECK(plp.options().sddp_dependent_hydrology_mode()
        == DependentHydrologyMode::apertures);
  const SDDPOptions rt;
  CHECK(rt.dependent_hydrology_mode == DependentHydrologyMode::apertures);

  auto planning = dh_make_planning({});
  planning.options.sddp_options.dependent_hydrology_mode = "off";
  const PlanningLP plp_off(std::move(planning));
  CHECK(plp_off.options().sddp_dependent_hydrology_mode()
        == DependentHydrologyMode::off);

  CHECK(enum_name(DependentHydrologyMode::off) == "off");
  CHECK(enum_name(DependentHydrologyMode::apertures) == "apertures");
  CHECK(enum_name(DependentHydrologyMode::persistent) == "persistent");
  CHECK((enum_from_name<DependentHydrologyMode>("persistent")
         == DependentHydrologyMode::persistent));
  CHECK_FALSE(enum_from_name<DependentHydrologyMode>("plp").has_value());
}

TEST_CASE("SddpOptions::merge propagates dependent_hydrology_mode")  // NOLINT
{
  SddpOptions base;
  base.merge(SddpOptions {.dependent_hydrology_mode = "off"});
  CHECK(base.dependent_hydrology_mode.value_or("") == "off");
  base.merge(SddpOptions {});
  CHECK(base.dependent_hydrology_mode.value_or("") == "off");
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - flags without a dependent stage change "
    "nothing")
{
  // No stage is flagged: `independent_hydrology` on a flow is not read.
  const auto [ub0, lb0] = dh_solve_bounds({});
  const auto [ub1, lb1] = dh_solve_bounds({
      .snow_independent = true,
  });
  const auto [ub2, lb2] = dh_solve_bounds({
      .rain_independent = true,
  });
  CHECK(ub1 == doctest::Approx(ub0).epsilon(kDhTol));
  CHECK(lb1 == doctest::Approx(lb0).epsilon(kDhTol));
  CHECK(ub2 == doctest::Approx(ub0).epsilon(kDhTol));
  CHECK(lb2 == doctest::Approx(lb0).epsilon(kDhTol));
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - mode off ignores the stage flag")
{
  const auto [ub0, lb0] = dh_solve_bounds({});
  const auto [ub, lb] = dh_solve_bounds({
      .dependent_stages = true,
      .rain_independent = true,
      .mode = DependentHydrologyMode::off,
  });
  CHECK(ub == doctest::Approx(ub0).epsilon(kDhTol));
  CHECK(lb == doctest::Approx(lb0).epsilon(kDhTol));
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - every flow independent equals the all-flows "
    "re-draw")
{
  // Dependent stages whose flows are ALL independent: each aperture
  // re-draws every flow, exactly as without the stage flag.
  const auto [ub0, lb0] = dh_solve_bounds({});
  const auto [ub, lb] = dh_solve_bounds({
      .dependent_stages = true,
      .snow_independent = true,
      .rain_independent = true,
  });
  CHECK(ub == doctest::Approx(ub0).epsilon(kDhTol));
  CHECK(lb == doctest::Approx(lb0).epsilon(kDhTol));
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - no independent flow equals the scene's own "
    "Benders cut")
{
  // Dependent stages without an independent flow: every aperture solves
  // the scene's own LP, so the expected cut is the plain Benders cut of
  // the scene (the deterministic backward pass, `apertures = []`).
  const auto [ub_dep, lb_dep] = dh_solve_bounds({
      .dependent_stages = true,
  });
  const auto [ub_ben, lb_ben] = dh_solve_bounds({
      .apertures = false,
  });
  CHECK(ub_dep == doctest::Approx(ub_ben).epsilon(kDhTol));
  CHECK(lb_dep == doctest::Approx(lb_ben).epsilon(kDhTol));

  // ... and it is NOT the all-flows re-draw once the apertures weight the
  // hydrologies differently from the scenes (wet 0.8 / dry 0.2 against
  // equiprobable scenes): keeping the scene's own inflow ignores those
  // weights, re-drawing applies them.
  const auto [ub_dep8, lb_dep8] = dh_solve_bounds({
      .dependent_stages = true,
      .wet_aperture_prob = 0.8,
  });
  const auto [ub_all8, lb_all8] = dh_solve_bounds({
      .wet_aperture_prob = 0.8,
  });
  CHECK(lb_dep8 == doctest::Approx(lb_dep).epsilon(kDhTol));
  CHECK(std::abs(lb_dep8 - lb_all8) > 1e-4 * std::abs(lb_all8));
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - only the independent flow is re-drawn")
{
  // The rain flow is independent but identical in both scenarios, the
  // snow flow differs and is dependent: re-drawing rain changes nothing,
  // so the result is the "no independent flow" one, not the all-flows
  // re-draw (which would also swap the snow).
  const auto [ub_none, lb_none] = dh_solve_bounds({
      .dependent_stages = true,
      .rain1 = 4.0,
      .rain2 = 4.0,
  });
  const auto [ub_rain, lb_rain] = dh_solve_bounds({
      .dependent_stages = true,
      .rain_independent = true,
      .rain1 = 4.0,
      .rain2 = 4.0,
  });
  CHECK(ub_rain == doctest::Approx(ub_none).epsilon(kDhTol));
  CHECK(lb_rain == doctest::Approx(lb_none).epsilon(kDhTol));

  // With rain that differs between scenarios and apertures weighted 0.8 /
  // 0.2 the independent flag does move the bound away from the "no
  // independent flow" result (which ignores the aperture weights).
  const auto [ub_none6, lb_none6] = dh_solve_bounds({
      .dependent_stages = true,
      .wet_aperture_prob = 0.8,
  });
  const auto [ub_rain6, lb_rain6] = dh_solve_bounds({
      .dependent_stages = true,
      .rain_independent = true,
      .wet_aperture_prob = 0.8,
  });
  CHECK(std::abs(lb_rain6 - lb_none6) > 1e-4 * std::abs(lb_none6));
}

// ─── persistent: PLP's future-cost pricing of a dependent phase ────────────

TEST_CASE("phase_has_dependent_hydrology reads the last stage flag")  // NOLINT
{
  const PlanningLP plain(dh_make_planning({}));
  for (const auto& phase : plain.simulation().phases()) {
    CHECK_FALSE(phase_has_dependent_hydrology(phase));
  }
  const PlanningLP flagged(dh_make_planning({
      .dependent_stages = true,
  }));
  for (const auto& phase : flagged.simulation().phases()) {
    CHECK(phase_has_dependent_hydrology(phase));
  }
}

TEST_CASE("alpha_col_weights own_only prices the scene's own column")  // NOLINT
{
  const PlanningLP plp(dh_make_planning({}));
  const auto& sim = plp.simulation();
  constexpr std::size_t n_alpha = 2;

  // Default multicut pricing (M4): w_r = p_s on every column.
  const auto uniform = alpha_col_weights(sim,
                                         CutSharingMode::multicut,
                                         nullptr,
                                         SceneIndex {1},
                                         n_alpha,
                                         /*terminal_phase=*/false);
  REQUIRE(uniform.size() == n_alpha);
  CHECK(uniform[0] == doctest::Approx(0.5));
  CHECK(uniform[1] == doctest::Approx(0.5));

  // own_only on a non-terminal multicut phase: weight 1 on the own column.
  for (const auto& scene : {SceneIndex {0}, SceneIndex {1}}) {
    const auto own = alpha_col_weights(sim,
                                       CutSharingMode::multicut,
                                       nullptr,
                                       scene,
                                       n_alpha,
                                       /*terminal_phase=*/false,
                                       /*terminal_phi_count=*/0,
                                       /*own_only=*/true);
    REQUIRE(own.size() == n_alpha);
    for (std::size_t r = 0; r < n_alpha; ++r) {
      CHECK(own[r] == doctest::Approx(r == to_size(scene) ? 1.0 : 0.0));
    }
  }

  // The terminal phase keeps its own rule.
  const auto terminal = alpha_col_weights(sim,
                                          CutSharingMode::multicut,
                                          nullptr,
                                          SceneIndex {1},
                                          n_alpha,
                                          /*terminal_phase=*/true,
                                          /*terminal_phi_count=*/0,
                                          /*own_only=*/true);
  CHECK(terminal == uniform);

  // A single-α layout (cut_sharing none) is already the scene's own.
  const auto single = alpha_col_weights(sim,
                                        CutSharingMode::none,
                                        nullptr,
                                        SceneIndex {1},
                                        1,
                                        /*terminal_phase=*/false,
                                        /*terminal_phi_count=*/0,
                                        /*own_only=*/true);
  REQUIRE(single.size() == 1);
  CHECK(single[0] == doctest::Approx(1.0));
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - persistent without flagged stages is "
    "multicut")
{
  const auto [ub0, lb0] = dh_solve_bounds({});
  const auto [ub, lb] = dh_solve_bounds({
      .mode = DependentHydrologyMode::persistent,
  });
  CHECK(ub == doctest::Approx(ub0).epsilon(kDhTol));
  CHECK(lb == doctest::Approx(lb0).epsilon(kDhTol));
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - persistent with no independent flow is the "
    "per-scene deterministic problem")
{
  // Every stage dependent, no independent flow, own future-cost column:
  // each scene solves its own deterministic multi-stage problem.  That is
  // `cut_sharing = none` with the plain Benders backward pass, and SDDP
  // is exact there: the gap closes.
  const auto [ub_p, lb_p] = dh_solve_bounds({
      .dependent_stages = true,
      .mode = DependentHydrologyMode::persistent,
  });
  const auto [ub_n, lb_n] = dh_solve_bounds({
      .apertures = false,
      .sharing = CutSharingMode::none,
  });
  CHECK(ub_p == doctest::Approx(ub_n).epsilon(kDhTol));
  CHECK(lb_p == doctest::Approx(lb_n).epsilon(kDhTol));
  CHECK(lb_p == doctest::Approx(ub_p).epsilon(1e-5));

  // (With equiprobable scenes and matching apertures the `apertures`
  // mode has the same bound here: its multicut pricing averages the two
  // scenes' own cost-to-go, which is the same expectation.)
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - same result for every chunk and solve mode")
{
  // The rule lives in the aperture update, so a clone per aperture
  // (`per_aperture`), the cold path and the default warm chain must agree.
  const DepHydroCase base {
      .dependent_stages = true,
      .rain_independent = true,
  };
  const auto [ub0, lb0] = dh_solve_bounds(base);
  for (const auto chunk :
       {ApertureChunkMode::per_scene, ApertureChunkMode::per_aperture})
  {
    for (const auto solve : {ApertureSolveMode::warm, ApertureSolveMode::cold})
    {
      CAPTURE(enum_name(chunk));
      CAPTURE(enum_name(solve));
      auto c = base;
      c.chunk = chunk;
      c.solve = solve;
      const auto [ub, lb] = dh_solve_bounds(c);
      CHECK(ub == doctest::Approx(ub0).epsilon(kDhTol));
      CHECK(lb == doctest::Approx(lb0).epsilon(kDhTol));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP dependent hydrology - resampled forward keeps the scene in every "
    "flagged phase")
{
  // Every stage flagged: `phase_keeps_scene_hydrology` holds in every
  // phase, so the resampled forward never re-draws and runs exactly the
  // persistent forward (same bounds, same cuts).  Before the snowmelt
  // rule the combination fell back to `off`.
  for (const auto mode :
       {DependentHydrologyMode::apertures, DependentHydrologyMode::persistent})
  {
    CAPTURE(enum_name(mode));
    const auto persistent = dh_solve({
        .dependent_stages = true,
        .rain_independent = true,
        .mode = mode,
    });
    const auto resampled = dh_solve({
        .dependent_stages = true,
        .rain_independent = true,
        .mode = mode,
        .sampling = ForwardSamplingMode::resampled,
    });
    CHECK(resampled.upper == persistent.upper);
    CHECK(resampled.lower == persistent.lower);
    dh_check_same_cuts(resampled.cuts, persistent.cuts);
  }
}

TEST_CASE("An unknown dependent_hydrology_mode is rejected")  // NOLINT
{
  auto planning = dh_make_planning({});
  planning.options.sddp_options.dependent_hydrology_mode = "plp";
  const PlanningLP plp(std::move(planning));
  CHECK_THROWS(std::ignore = plp.options().sddp_dependent_hydrology_mode());
}

// ─── Snowmelt rule: PLP `FDesh` cut sharing and forward sampling ─────────

TEST_CASE("phase_keeps_scene_hydrology truth table")  // NOLINT
{
  // Stage k is phase k in the fixture (single-stage phases).
  const PlanningLP season(dh_make_planning({
      .dependent_mask = 0b010U,  // phase 1 only
  }));
  const auto& sim = season.simulation();
  constexpr auto off = DependentHydrologyMode::off;
  constexpr auto apertures = DependentHydrologyMode::apertures;
  constexpr auto persistent = DependentHydrologyMode::persistent;

  // `off` never keeps the scene.
  for (const auto& pi : {PhaseIndex {0}, PhaseIndex {1}, PhaseIndex {2}}) {
    CHECK_FALSE(phase_keeps_scene_hydrology(sim, pi, off));
  }
  // Phase 0 is the scene's own data under any active mode.
  CHECK(phase_keeps_scene_hydrology(sim, PhaseIndex {0}, apertures));
  CHECK(phase_keeps_scene_hydrology(sim, PhaseIndex {0}, persistent));
  // The flagged phase keeps it (its apertures keep the forward inflow).
  CHECK(phase_keeps_scene_hydrology(sim, PhaseIndex {1}, apertures));
  CHECK(phase_keeps_scene_hydrology(sim, PhaseIndex {1}, persistent));
  // The phase after it: only `persistent` (identity transition out of a
  // dependent phase).
  CHECK_FALSE(phase_keeps_scene_hydrology(sim, PhaseIndex {2}, apertures));
  CHECK(phase_keeps_scene_hydrology(sim, PhaseIndex {2}, persistent));
  // Out of range is false.
  CHECK_FALSE(phase_keeps_scene_hydrology(sim, PhaseIndex {3}, persistent));

  // No flagged stage: only phase 0 (which the forward never re-draws).
  const PlanningLP plain(dh_make_planning({}));
  for (const auto mode : {apertures, persistent}) {
    CHECK_FALSE(
        phase_keeps_scene_hydrology(plain.simulation(), PhaseIndex {1}, mode));
    CHECK_FALSE(
        phase_keeps_scene_hydrology(plain.simulation(), PhaseIndex {2}, mode));
  }
}

TEST_CASE(  // NOLINT
    "SDDP snowmelt - no flagged stage gives the same cuts in every mode")
{
  // The rule is inert without flags: every mode, under both forward
  // samplings, produces bit-identical bounds and cuts.
  for (const auto sampling :
       {ForwardSamplingMode::persistent, ForwardSamplingMode::resampled})
  {
    CAPTURE(enum_name(sampling));
    const auto ref = dh_solve({
        .mode = DependentHydrologyMode::off,
        .sampling = sampling,
    });
    REQUIRE_FALSE(ref.cuts.empty());
    for (const auto mode : {DependentHydrologyMode::apertures,
                            DependentHydrologyMode::persistent})
    {
      CAPTURE(enum_name(mode));
      const auto run = dh_solve({
          .mode = mode,
          .sampling = sampling,
      });
      CHECK(run.upper == ref.upper);
      CHECK(run.lower == ref.lower);
      dh_check_same_cuts(run.cuts, ref.cuts);
    }
  }
}

namespace
{

/// Hand-computable variant of the fixture.  Load 30 MW (120 MWh a
/// phase), hydro 5 $/MWh (production factor 1), thermal 50 $/MWh, so a
/// unit of water is worth 45 $ while it displaces thermal and 0 once the
/// load is covered.  Inflow a phase: wet = 4 x (12 + 20) = 128, dry =
/// 4 x (3 + 1) = 16; the reservoir starts at 100.  Equiprobable scenes
/// and apertures.
[[nodiscard]] auto dh_hand_case(
    unsigned mask,
    DependentHydrologyMode mode,
    ForwardSamplingMode sampling = ForwardSamplingMode::persistent)
    -> DepHydroCase
{
  return {
      .rain1 = 20.0,
      .rain2 = 1.0,
      .mode = mode,
      .sampling = sampling,
      .dependent_mask = mask,
      .demand = 30.0,
      .max_iterations = 16,
  };
}

/// Every phase flagged, `persistent`, no independent flow: each scene
/// solves its own deterministic problem.  Wet: 100 + 3 x 128 water
/// covers the 360 MWh load, cost 5 x 360 = 1800.  Dry: 148 water,
/// 5 x 148 + 50 x 212 = 11340.  LB = 0.5 x 1800 + 0.5 x 11340.
constexpr double kHandOwn = 6570.0;

/// Phases 1-2 flagged, `persistent` (PLP melt season): the class is drawn
/// at the 0 -> 1 boundary and kept to the end.  Season cost of a class
/// from storage v: wet 1200; dry 12000 - 45 x min(240, v + 32).
/// Wet scene: phase 0 cost 600, stores 108, future
///   0.5 x 1200 + 0.5 x (12000 - 45 x 140) = 3450  -> 4050.
/// Dry scene: phase 0 uses all 116 (cost 780), future
///   0.5 x 1200 + 0.5 x (12000 - 45 x 32) = 5880   -> 6660.
/// LB = 0.5 x 4050 + 0.5 x 6660.
constexpr double kHandSeason = 5355.0;

/// Stagewise-independent (uniform) process, the true optimum: last phase
/// V3(v) = 3300 - 22.5 min(120, v + 16); wet scene 600 + V2(108) = 2925,
/// dry scene 780 + V2(0) = 6570; LB* = 0.5 x 2925 + 0.5 x 6570.  An SDDP
/// lower bound of that process can only be at or below it.
constexpr double kHandUniform = 4747.5;

constexpr double kHandTol = 1e-6;

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP snowmelt - every phase flagged is the per-scene problem (hand "
    "value)")
{
  const auto run =
      dh_solve(dh_hand_case(0b111U, DependentHydrologyMode::persistent));
  CHECK(run.lower == doctest::Approx(kHandOwn).epsilon(kHandTol));
  CHECK(run.upper == doctest::Approx(kHandOwn).epsilon(kHandTol));
}

TEST_CASE(  // NOLINT
    "SDDP snowmelt - melt season persists the class (hand value)")
{
  // PLP rule: the phase-1 and phase-2 LPs of scene s price only s's own
  // future-cost column, so the FCF of a season phase holds only s's cuts.
  const auto plp =
      dh_solve(dh_hand_case(0b110U, DependentHydrologyMode::persistent));
  CHECK(plp.lower == doctest::Approx(kHandSeason).epsilon(kHandTol));

  // The uniform rule (`off`, the pre-flag behaviour) on the same case
  // reproduces the unflagged run bit for bit and stays a valid bound of
  // the stagewise-independent process — below its optimum, far from the
  // season value.
  const auto uniform =
      dh_solve(dh_hand_case(0b110U, DependentHydrologyMode::off));
  const auto unflagged =
      dh_solve(dh_hand_case(0U, DependentHydrologyMode::off));
  CHECK(uniform.upper == unflagged.upper);
  CHECK(uniform.lower == unflagged.lower);
  dh_check_same_cuts(uniform.cuts, unflagged.cuts);
  CHECK(uniform.lower <= kHandUniform + 1e-6);
  CHECK(uniform.lower < kHandSeason - 1.0);

  // The resampled forward never re-draws inside the season (phases 1-2
  // keep the scene, phase 0 is the scene's own): same run.
  const auto resampled =
      dh_solve(dh_hand_case(0b110U,
                            DependentHydrologyMode::persistent,
                            ForwardSamplingMode::resampled));
  CHECK(resampled.upper == plp.upper);
  CHECK(resampled.lower == plp.lower);
  dh_check_same_cuts(resampled.cuts, plp.cuts);
}

TEST_CASE(  // NOLINT
    "SDDP snowmelt - resampled forward keeps a valid bound when it re-draws "
    "before the flagged phase")
{
  // Only the last phase flagged under `apertures`: phase 1 is re-drawn,
  // phase 2 keeps the scene's own inflow, so its kept-inflow aperture cut
  // still lands on the column of the scene whose data the LP carries.
  // The process is the uniform one; a valid LB cannot exceed its optimum.
  // (Re-drawing phase 2 too would put scene r's cut on scene s's column.)
  for (const auto mode :
       {DependentHydrologyMode::apertures, DependentHydrologyMode::persistent})
  {
    CAPTURE(enum_name(mode));
    const auto run =
        dh_solve(dh_hand_case(0b100U, mode, ForwardSamplingMode::resampled));
    CHECK(run.lower > 0.0);
    CHECK(run.lower <= kHandUniform + 1e-6);
  }
}

TEST_CASE(  // NOLINT
    "SDDP snowmelt - a cascade level handoff keeps the flags and the rule")
{
  // The stage flags live in the simulation and the mode in the base SDDP
  // options: the second level rebuilds its LP and must still run the
  // melt-season process, inheriting the first level's (valid) cuts.
  PlanningLP planning_lp(dh_make_planning(
      dh_hand_case(0b110U, DependentHydrologyMode::persistent)));

  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 30;
  base.convergence_tol = 1e-9;
  base.stationary_tol = 0.0;
  base.cut_sharing = CutSharingMode::multicut;
  base.enable_api = false;
  base.dependent_hydrology_mode = DependentHydrologyMode::persistent;

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"first"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {6},
              },
      },
      CascadeLevel {
          .name = OptName {"second"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {10},
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };

  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  const SolverOptions lp_opts;
  const auto result = solver.solve(planning_lp, lp_opts);
  REQUIRE(result.has_value());
  REQUIRE(solver.level_stats().size() == 2);
  for (const auto& stats : solver.level_stats()) {
    CHECK(stats.lower_bound <= kHandSeason + 1e-6);
  }
  CHECK(solver.level_stats().back().lower_bound
        == doctest::Approx(kHandSeason).epsilon(kHandTol));

  // The simulation still carries the flags after the handoff.
  CHECK(phase_has_dependent_hydrology(
      planning_lp.simulation().phases()[PhaseIndex {1}]));
}

// ─── Phase.hydro_dependent: the phase-level snowmelt flag ────────────────

TEST_CASE("Phase.hydro_dependent JSON round trip")  // NOLINT
{
  const auto phase = daw::json::from_json<Phase>(
      R"({"uid":2,"first_stage":1,"count_stage":1,"hydro_dependent":true})");
  CHECK(phase.is_hydro_dependent());
  CHECK(phase.hydro_dependent.value_or(false));
  const auto back = daw::json::from_json<Phase>(daw::json::to_json(phase));
  CHECK(back.hydro_dependent.value_or(false));
  CHECK(back.uid == phase.uid);

  const auto plain = daw::json::from_json<Phase>(
      R"({"uid":2,"first_stage":1,"count_stage":1})");
  CHECK_FALSE(plain.hydro_dependent.has_value());
  CHECK_FALSE(plain.is_hydro_dependent());
  // Unset stays unset on the way out (no spurious field).
  CHECK_FALSE(daw::json::to_json(plain).contains("hydro_dependent"));
}

TEST_CASE("Phase.hydro_dependent flags the last active stage only")  // NOLINT
{
  const auto blocks = gtopt::test_fixtures::make_uniform_blocks(6, 1.0);
  auto stages = gtopt::test_fixtures::make_uniform_stages(3, 2);
  const Phase phase {
      .uid = Uid {1},
      .first_stage = 0,
      .count_stage = 3,
      .hydro_dependent = true,
  };

  const auto flagged =
      detail::create_stage_array(phase, PhaseIndex {0}, 0.0, stages, blocks);
  REQUIRE(flagged.size() == 3);
  CHECK_FALSE(flagged[PhaseStageIndex {0}].is_dependent_hydrology());
  CHECK_FALSE(flagged[PhaseStageIndex {1}].is_dependent_hydrology());
  CHECK(flagged[PhaseStageIndex {2}].is_dependent_hydrology());

  // An inactive last stage: the flag moves to the last ACTIVE one.
  stages[2].active = false;
  const auto inactive_tail =
      detail::create_stage_array(phase, PhaseIndex {0}, 0.0, stages, blocks);
  REQUIRE(inactive_tail.size() == 2);
  CHECK_FALSE(inactive_tail[PhaseStageIndex {0}].is_dependent_hydrology());
  CHECK(inactive_tail[PhaseStageIndex {1}].is_dependent_hydrology());
  stages[2].active = true;

  // An explicit flag on the last stage wins.
  stages[2].dependent_hydrology = false;
  const auto explicit_off =
      detail::create_stage_array(phase, PhaseIndex {0}, 0.0, stages, blocks);
  CHECK_FALSE(explicit_off[PhaseStageIndex {2}].is_dependent_hydrology());

  // Unflagged phase: nothing changes.
  stages[2].dependent_hydrology.reset();
  const Phase plain {
      .uid = Uid {1},
      .first_stage = 0,
      .count_stage = 3,
  };
  const auto none =
      detail::create_stage_array(plain, PhaseIndex {0}, 0.0, stages, blocks);
  for (const auto& st : none) {
    CHECK_FALSE(st.is_dependent_hydrology());
  }
}

TEST_CASE(  // NOLINT
    "SDDP snowmelt - Phase.hydro_dependent equals the stage flag (hand "
    "value)")
{
  // Single-stage phases: flagging phases 1-2 is flagging stages 1-2.
  auto by_phase = dh_hand_case(0U, DependentHydrologyMode::persistent);
  by_phase.phase_mask = 0b110U;
  const auto phase_run = dh_solve(by_phase);
  const auto stage_run =
      dh_solve(dh_hand_case(0b110U, DependentHydrologyMode::persistent));
  CHECK(phase_run.lower == doctest::Approx(kHandSeason).epsilon(kHandTol));
  CHECK(phase_run.upper == stage_run.upper);
  CHECK(phase_run.lower == stage_run.lower);
  dh_check_same_cuts(phase_run.cuts, stage_run.cuts);

  // The phase flags reach phase_has_dependent_hydrology.
  const PlanningLP plp(dh_make_planning(by_phase));
  const auto& phases = plp.simulation().phases();
  CHECK_FALSE(phase_has_dependent_hydrology(phases[PhaseIndex {0}]));
  CHECK(phase_has_dependent_hydrology(phases[PhaseIndex {1}]));
  CHECK(phase_has_dependent_hydrology(phases[PhaseIndex {2}]));
}

// PLP (`FSeparaCortes`, plp-agrespd.f): under one phi the cuts installed on
// a snowmelt stage stay in their own simulation; the other stages share.
TEST_CASE(  // NOLINT
    "one_phi keeps each scene's cuts on a dependent-hydrology phase")
{
  constexpr unsigned kFlagPhase1 = 0b010U;
  struct Expect
  {
    DependentHydrologyMode mode;
    CutSharingMode sharing;
    PhaseIndex phase;
    Index added;
  };
  const std::vector<Expect> cases {
      {
          .mode = DependentHydrologyMode::persistent,
          .sharing = CutSharingMode::one_phi,
          .phase = PhaseIndex {0},
          .added = 1,
      },
      {
          .mode = DependentHydrologyMode::persistent,
          .sharing = CutSharingMode::one_phi,
          .phase = PhaseIndex {1},
          .added = 0,
      },
      {
          .mode = DependentHydrologyMode::apertures,
          .sharing = CutSharingMode::one_phi,
          .phase = PhaseIndex {1},
          .added = 1,
      },
      // `exchangeable` groups are proven, the rule is not needed there.
      {
          .mode = DependentHydrologyMode::persistent,
          .sharing = CutSharingMode::exchangeable,
          .phase = PhaseIndex {1},
          .added = 1,
      },
  };
  for (const auto& c : cases) {
    CAPTURE(enum_name(c.mode));
    CAPTURE(enum_name(c.sharing));
    CAPTURE(c.phase);
    auto planning = dh_make_planning(DepHydroCase {
        .dependent_mask = kFlagPhase1,
    });
    planning.options.sddp_options.dependent_hydrology_mode =
        std::string {enum_name(c.mode)};
    PlanningLP plp(std::move(planning));

    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 0;
    sddp_opts.enable_api = false;
    SDDPMethod sddp(plp, sddp_opts);
    REQUIRE(sddp.ensure_initialized().has_value());

    const auto src = SceneIndex {0};
    const auto dst = SceneIndex {1};
    const auto* alpha = find_alpha_state_var(plp.simulation(), src, c.phase);
    REQUIRE(alpha != nullptr);
    StrongIndexVector<SceneIndex, std::vector<SparseRow>> scene_cuts;
    scene_cuts.resize(plp.simulation().scene_count());
    SparseRow cut;
    cut[alpha->col()] = 1.0;
    cut[ColIndex {0}] = 0.5;
    cut.lowb = 10.0;
    cut.uppb = LinearProblem::DblMax;
    scene_cuts[src].push_back(cut);

    auto& li = plp.system(dst, c.phase).linear_interface();
    const auto before = li.get_numrows();
    share_cuts_for_phase(c.phase, scene_cuts, c.sharing, plp);
    CHECK(li.get_numrows() == before + c.added);
  }
}
