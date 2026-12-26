// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_pinned_alpha_cut.cpp
 * @brief     No backward cut from a target whose future cost is still
 *            pinned at the bootstrap 0 without a proof that it is >= 0
 * @date      2026-12-21
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The α of every non-terminal phase starts pinned at `[0, 0]` and is
 * released by the first optimality cut installed on it.  When a cell
 * gets no optimality cut (all its apertures infeasible: feasibility cuts
 * only), the phase before it keeps α = 0 for the rest of the backward
 * pass.  With a non-negative future cost 0 is a lower bound and a cut
 * built from that phase is valid.  With a negative future cost (rewards,
 * negative prices) the phase's value is too HIGH, and the cut built
 * from it over-estimates the cost-to-go for the rest of the run: the
 * lower bound ends above the optimum (seen on the CEN case with the
 * Laja / Maule agreements, which pay 1100 USD per unit of irrigation).
 *
 * Known truth: a deterministic tree (one scene, the aperture = the
 * scene's own data) solved as ONE LP by the monolithic method.  A
 * constant reward (a must-run unit at a negative cost feeding its own
 * load) makes the future cost negative without changing the dispatch.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Reward per MWh of the must-run unit [$/MWh] (negative cost).
constexpr double pin_reward = 1.0e5;

/// Index of the forward scenario (uid 4, the wet one) and of the
/// aperture-only scenario (uid 5) in `scenario_array`.
constexpr Size forward_scenario = 3;
constexpr Size aperture_scenario = 4;
/// Copies of the two for a second scene (uids 6 and 7).
constexpr Size forward_scenario_2 = 5;
constexpr Size aperture_scenario_2 = 6;

/// The wet scenario (uid 4) of the four-aperture, ten-phase,
/// two-reservoir fixture with its hard `efin = 150` as the only scene,
/// and ONE aperture, scenario 5: the same inflows except phase 9 (50
/// instead of 25) and phase 10 (0).  The forward pass leaves each
/// reservoir at the 125 hm³ the wet last phase needs; from there the
/// aperture's last phase cannot reach 150, so that cell gets a
/// feasibility cut only and phase 9 keeps α pinned, while phase 9's
/// own aperture (inflow 50) is feasible and would build a cut from the
/// pinned α.  @p reward adds the constant reward; @p single_lp merges
/// the ten stages into one phase on scenario @p scenario (the
/// monolithic reference).  @p second_scenario adds a second scene with
/// the same future (one_phi: the scenes share their cuts).
[[nodiscard]] Planning make_pinned_alpha_planning(
    bool reward,
    bool single_lp,
    Size scenario = forward_scenario,
    std::optional<Size> second_scenario = std::nullopt)
{
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  auto& sim = planning.simulation;
  for (const int uid : {5, 6, 7}) {
    sim.scenario_array.push_back(Scenario {
        .uid = Uid {uid},
        .probability_factor = 0.25,
    });
  }
  using Vec3D = std::vector<std::vector<std::vector<double>>>;
  for (auto& flow : planning.system.flow_array) {
    if (!flow.discharge.has_value()) {
      continue;
    }
    auto* vec3d = std::get_if<Vec3D>(&*flow.discharge);
    if (vec3d == nullptr) {
      continue;
    }
    auto dry_end = vec3d->at(forward_scenario);
    dry_end.at(8) = {50.0};
    dry_end.at(9) = {0.0};
    auto wet = vec3d->at(forward_scenario);
    vec3d->push_back(dry_end);
    vec3d->push_back(std::move(wet));
    vec3d->push_back(std::move(dry_end));
  }
  sim.scene_array = {
      Scene {
          .uid = Uid {1},
          .name = "wet",
          .active = true,
          .first_scenario = scenario,
          .count_scenario = 1,
      },
  };
  if (second_scenario) {
    sim.scene_array.push_back(Scene {
        .uid = Uid {2},
        .name = "wet_2",
        .active = true,
        .first_scenario = *second_scenario,
        .count_scenario = 1,
    });
  }
  sim.aperture_array = {
      Aperture {
          .uid = Uid {5},
          .source_scenario = Uid {5},
          .probability_factor = 1.0,
      },
  };
  for (auto& phase : sim.phase_array) {
    phase.apertures = {Uid {5}};
  }
  if (single_lp) {
    sim.phase_array = {
        Phase {
            .uid = Uid {1},
            .first_stage = 0,
            .count_stage = 10,
        },
    };
  }
  if (reward) {
    planning.system.demand_array.push_back(Demand {
        .uid = Uid {99},
        .name = "reward_load",
        .bus = Uid {1},
        .capacity = 1.0,
    });
    planning.system.generator_array.push_back(Generator {
        .uid = Uid {99},
        .name = "reward_unit",
        .bus = Uid {1},
        .pmin = 1.0,
        .gcost = -pin_reward,
        .capacity = 1.0,
    });
  }
  return planning;
}

/// Monolithic optimum of the one-scene tree on @p scenario: the
/// aperture model (scenario 5: the backward pass sees only its data) or
/// the forward scenario (pure Benders, the backward pass sees the
/// scene's own data).
[[nodiscard]] double pinned_alpha_mono(
    bool reward,
    Size scenario = aperture_scenario,
    std::optional<Size> second_scenario = std::nullopt)
{
  PlanningLP lp(make_pinned_alpha_planning(
      reward, /*single_lp=*/true, scenario, second_scenario));
  MonolithicMethod mono;
  REQUIRE(mono.solve(lp, {}).has_value());
  double total = 0.0;
  for (const auto scene :
       iota_range<SceneIndex>(0, lp.simulation().scene_count()))
  {
    total += lp.system(scene, first_phase_index())
                 .linear_interface()
                 .get_obj_value();
  }
  return total;
}

struct PinnedAlphaRun
{
  std::vector<SDDPIterationResult> results;
  int pinned_skips {0};
  bool proven {false};
};

[[nodiscard]] PinnedAlphaRun run_pinned_alpha(
    bool reward,
    bool with_apertures,
    CutSharingMode sharing,
    std::optional<Size> second_scenario = std::nullopt)
{
  PlanningLP plp(make_pinned_alpha_planning(
      reward, /*single_lp=*/false, forward_scenario, second_scenario));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 40;
  o.convergence_tol = 1e-7;
  o.stationary_tol = 0.0;
  o.enable_api = false;
  o.log_directory = "";
  o.cut_sharing = sharing;
  if (with_apertures) {
    o.apertures = std::nullopt;  // the phases' lists: the scene's own data
    o.aperture_infeasibility = ApertureInfeasibilityMode::feasibility_cut;
    // The L-shaped rule: a cell with an infeasible aperture gets its
    // feasibility cut only, so the phase before it keeps α pinned.
    o.aperture_fcut_cell_cut = ApertureFcutCellCut::skip;
    o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  } else {
    o.apertures = std::vector<Uid> {};  // pure Benders backward
  }
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  PinnedAlphaRun run {
      .results = std::move(*results),
      .proven = plp.future_cost_nonnegative(PhaseIndex {0}),
  };
  for (const auto& ir : run.results) {
    run.pinned_skips += ir.pinned_alpha_cuts_skipped;
  }
  return run;
}

/// Every reported lower bound that is a bound (not flagged
/// `lower_bound_pinned`), and the last master value, stay at or below
/// the optimum; the last iteration's bound is a bound.
void check_never_above(const PinnedAlphaRun& run, double optimum)
{
  REQUIRE_FALSE(run.results.empty());
  const double tol = 1e-6 * std::max(1.0, std::abs(optimum));
  for (std::size_t i = 0; i < run.results.size(); ++i) {
    CAPTURE(i);
    if (!run.results[i].lower_bound_pinned) {
      CHECK(run.results[i].lower_bound <= optimum + tol);
    }
  }
  CHECK_FALSE(run.results.back().lower_bound_pinned);
  CHECK(run.results.back().lower_bound_raw <= optimum + tol);
}

}  // namespace

TEST_CASE("future_cost_columns_pinned - pin, release, inert, range")  // NOLINT
{
  const std::vector<double> low {0.0, 0.0, -5.0, 0.0};
  const std::vector<double> upp {0.0, 0.0, 1e30, 0.0};
  const std::vector<double> obj {0.0, 1.0, 1.0, 0.0};
  const auto pinned = [&](std::vector<std::pair<ColIndex, Uid>> cols)
  { return future_cost_columns_pinned(low, upp, obj, cols); };

  // col 1: priced and pinned at [0, 0].
  CHECK(pinned({{ColIndex {1}, Uid {1}}}));
  // col 2: released (cut floor, free above).
  CHECK_FALSE(pinned({{ColIndex {2}, Uid {1}}}));
  // col 0 / col 3: pinned but inert (cost 0: suppressed built-in α).
  CHECK_FALSE(pinned({{ColIndex {0}, Uid {1}}, {ColIndex {3}, Uid {2}}}));
  // One pinned column among released ones (multicut varphi_r) is enough.
  CHECK(pinned({{ColIndex {2}, Uid {1}}, {ColIndex {1}, Uid {2}}}));
  // Out of range: ignored.
  CHECK_FALSE(pinned({{ColIndex {7}, Uid {1}}}));
  CHECK_FALSE(pinned({}));
}

TEST_CASE(  // NOLINT
    "pinned alpha: negative future cost, infeasible aperture -> LB never "
    "above the single-LP optimum")
{
  // Only the bounds of SDDPIterationResult: this case also builds (and
  // must fail) on the code before the fix.
  const double optimum = pinned_alpha_mono(/*reward=*/true);
  const auto run = run_pinned_alpha(
      /*reward=*/true, /*with_apertures=*/true, CutSharingMode::none);
  MESSAGE("optimum=",
          optimum,
          " LB=",
          run.results.back().lower_bound,
          " LB_raw=",
          run.results.back().lower_bound_raw,
          " UB=",
          run.results.back().upper_bound,
          " iterations=",
          run.results.size());
  check_never_above(run, optimum);
}

TEST_CASE(  // NOLINT
    "pinned alpha: the fixture reaches a pinned target and skips its cut")
{
  const auto run = run_pinned_alpha(
      /*reward=*/true, /*with_apertures=*/true, CutSharingMode::none);
  MESSAGE("pinned skips=", run.pinned_skips);
  CHECK_FALSE(run.proven);
  CHECK(run.pinned_skips > 0);
  // The first master is solved with α pinned: flagged, not a bound.
  CHECK(run.results.front().lower_bound_pinned);
}

TEST_CASE(  // NOLINT
    "pinned alpha: non-negative future cost -> no cut is skipped")
{
  const double optimum = pinned_alpha_mono(/*reward=*/false);
  const auto run = run_pinned_alpha(
      /*reward=*/false, /*with_apertures=*/true, CutSharingMode::none);
  CHECK(run.proven);
  CHECK(run.pinned_skips == 0);
  check_never_above(run, optimum);
}

TEST_CASE(  // NOLINT
    "pinned alpha: pure Benders backward and multicut stay below the "
    "optimum")
{
  const double optimum = pinned_alpha_mono(/*reward=*/true);
  SUBCASE("pure Benders")
  {
    // The backward pass sees the scene's own (forward) data.
    check_never_above(run_pinned_alpha(/*reward=*/true,
                                       /*with_apertures=*/false,
                                       CutSharingMode::none),
                      pinned_alpha_mono(/*reward=*/true, forward_scenario));
  }
  SUBCASE("multicut")
  {
    check_never_above(run_pinned_alpha(/*reward=*/true,
                                       /*with_apertures=*/true,
                                       CutSharingMode::multicut),
                      optimum);
  }
}

TEST_CASE(  // NOLINT
    "pinned alpha: one_phi, two scenes sharing their cuts -> LB never "
    "above the optimum")
{
  // Two scenes with the same future (the one aperture): one_phi installs
  // every scene's cut on every scene's α.  A cut built from a pinned
  // cell would reach both scenes; with the fix none is built.
  const double optimum = pinned_alpha_mono(
      /*reward=*/true, aperture_scenario, aperture_scenario_2);
  const auto run = run_pinned_alpha(/*reward=*/true,
                                    /*with_apertures=*/true,
                                    CutSharingMode::one_phi,
                                    forward_scenario_2);
  MESSAGE("optimum=",
          optimum,
          " LB=",
          run.results.back().lower_bound,
          " pinned skips=",
          run.pinned_skips);
  CHECK(run.pinned_skips > 0);
  check_never_above(run, optimum);
}
