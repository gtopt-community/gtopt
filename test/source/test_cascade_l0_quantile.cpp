// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_l0_quantile.cpp
 * @brief     Quantile aperture selection (`aperture_quantile`) and the
 *            single-scene cascade level (`forward_scenes = 1`): the fast,
 *            deterministic L0 of a cascade.
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace l0_quantile_test
{
namespace
{

using Idx = std::vector<std::size_t>;

/// 4 scenes of one scenario each, 4 apertures (source = the scenario of
/// the same uid), inflow per scenario 12 / 9 / 6 / 3 (wettest first, the
/// `Phase.apertures` order).
auto make_4scene_wet_to_dry_planning() -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.25, 0.25);
  auto& sim = planning.simulation;
  sim.scenario_array = {
      {.uid = Uid {1}, .probability_factor = 0.25},
      {.uid = Uid {2}, .probability_factor = 0.25},
      {.uid = Uid {3}, .probability_factor = 0.25},
      {.uid = Uid {4}, .probability_factor = 0.25},
  };
  sim.scene_array.clear();
  for (std::size_t i = 0; i < 4; ++i) {
    sim.scene_array.push_back(Scene {
        .uid = static_cast<Uid>(i + 1),
        .name = std::format("scene{}", i + 1),
        .active = true,
        .first_scenario = i,
        .count_scenario = 1,
    });
  }
  sim.aperture_array.clear();
  for (int i = 1; i <= 4; ++i) {
    sim.aperture_array.push_back(Aperture {
        .uid = Uid {i},
        .source_scenario = Uid {i},
        .probability_factor = 0.25,
    });
  }
  for (auto& phase : sim.phase_array) {
    phase.apertures = {Uid {1}, Uid {2}, Uid {3}, Uid {4}};
  }
  // [scenario][stage][block]: 3 stages of 4 blocks each.
  std::vector<std::vector<std::vector<Real>>> discharge;
  for (const double q : {12.0, 9.0, 6.0, 3.0}) {
    discharge.emplace_back(3, std::vector<Real>(4, q));
  }
  planning.system.flow_array.front().discharge = discharge;
  return planning;
}

}  // namespace
}  // namespace l0_quantile_test

using namespace l0_quantile_test;

TEST_CASE("select_aperture_quantile_indices: equal weights")  // NOLINT
{
  // 10 entries, wettest first: entry i covers [i/10, (i+1)/10).
  CHECK(select_aperture_quantile_indices(10, 1, 0.0) == Idx {0});
  CHECK(select_aperture_quantile_indices(10, 1, 0.10) == Idx {1});  // P10
  CHECK(select_aperture_quantile_indices(10, 1, 0.05) == Idx {0});
  CHECK(select_aperture_quantile_indices(10, 1, 0.5) == Idx {5});
  CHECK(select_aperture_quantile_indices(10, 1, 1.0) == Idx {9});
  // Out of range clamps; NaN is the wettest.
  CHECK(select_aperture_quantile_indices(10, 1, 2.0) == Idx {9});
  CHECK(select_aperture_quantile_indices(10, 1, -1.0) == Idx {0});
  CHECK(select_aperture_quantile_indices(
            10, 1, std::numeric_limits<double>::quiet_NaN())
        == Idx {0});
}

TEST_CASE("select_aperture_quantile_indices: N > 1 window")  // NOLINT
{
  // Centre 5 (mid 0.55); neighbour 4 (mid 0.45, |0.05|) beats 6 (0.15);
  // then 3 (0.35) ties 6 (0.65): the wetter side wins.
  CHECK(select_aperture_quantile_indices(10, 3, 0.5) == Idx {3, 4, 5});
  // At the wet edge the window can only grow drier.
  CHECK(select_aperture_quantile_indices(10, 3, 0.0) == Idx {0, 1, 2});
  // At the dry edge only wetter.
  CHECK(select_aperture_quantile_indices(10, 2, 1.0) == Idx {8, 9});
  // Edges of N.
  CHECK(select_aperture_quantile_indices(10, 0, 0.5).empty());
  CHECK(select_aperture_quantile_indices(10, -3, 0.5).empty());
  CHECK(select_aperture_quantile_indices(4, 4, 0.5) == Idx {0, 1, 2, 3});
  CHECK(select_aperture_quantile_indices(4, 9, 0.5) == Idx {0, 1, 2, 3});
  CHECK(select_aperture_quantile_indices(0, 1, 0.5).empty());
}

TEST_CASE("select_aperture_quantile_indices: weights")  // NOLINT
{
  const std::vector<double> w {0.5, 0.1, 0.1, 0.1, 0.2};
  // cumulative 0.5 0.6 0.7 0.8 1.0
  CHECK(select_aperture_quantile_indices(5, 1, 0.10, w) == Idx {0});
  CHECK(select_aperture_quantile_indices(5, 1, 0.55, w) == Idx {1});
  CHECK(select_aperture_quantile_indices(5, 1, 0.85, w) == Idx {4});
  // Unnormalised weights are normalised.
  const std::vector<double> w10 {5.0, 1.0, 1.0, 1.0, 2.0};
  CHECK(select_aperture_quantile_indices(5, 1, 0.55, w10) == Idx {1});

  // A zero-weight entry is never the centre.
  const std::vector<double> zero_first {0.0, 1.0, 1.0};
  CHECK(select_aperture_quantile_indices(3, 1, 0.0, zero_first) == Idx {1});
  const std::vector<double> zero_last {1.0, 1.0, 0.0};
  CHECK(select_aperture_quantile_indices(3, 1, 1.0, zero_last) == Idx {1});

  // Unusable weights fall back to equal weights.
  const std::vector<double> negative {1.0, -1.0, 1.0, 1.0};
  CHECK(select_aperture_quantile_indices(4, 1, 0.3, negative) == Idx {1});
  const std::vector<double> wrong_size {1.0, 1.0};
  CHECK(select_aperture_quantile_indices(4, 1, 0.3, wrong_size) == Idx {1});
  const std::vector<double> all_zero {0.0, 0.0, 0.0, 0.0};
  CHECK(select_aperture_quantile_indices(4, 1, 0.3, all_zero) == Idx {1});
}

TEST_CASE("select_apertures: aperture_quantile replaces the mode")  // NOLINT
{
  const std::vector<Uid> list {Uid {11}, Uid {12}, Uid {13}, Uid {14}};
  // q = 0.30 → second entry, whatever the mode.
  for (const auto mode : {ApertureSelectionMode::head,
                          ApertureSelectionMode::stride,
                          ApertureSelectionMode::tail})
  {
    CHECK(select_apertures(list, std::optional<int> {1}, mode, 0.30)
          == std::vector<Uid> {Uid {12}});
  }
  // q = 0 is head(1).
  CHECK(select_apertures(
            list, std::optional<int> {1}, ApertureSelectionMode::head, 0.0)
        == select_apertures(list, std::optional<int> {1}));
  // Without num_apertures the quantile selects nothing away.
  CHECK(select_apertures(list, std::nullopt, ApertureSelectionMode::head, 0.30)
        == list);
  // The weighted list follows the probabilities.
  const std::vector<double> probs {0.7, 0.1, 0.1, 0.1};
  const auto out = ordered_phase_aperture_list(list,
                                               probs,
                                               std::optional<int> {1},
                                               ApertureSelectionMode::head,
                                               ApertureSolveOrder::given,
                                               {},
                                               0.75);
  CHECK(out.uids == std::vector<Uid> {Uid {12}});
  CHECK(out.probabilities == std::vector<double> {0.1});
}

TEST_CASE("aperture_quantile range check")  // NOLINT
{
  CHECK(PlanningOptionsLP::checked_aperture_quantile(std::nullopt)
        == std::nullopt);
  CHECK(PlanningOptionsLP::checked_aperture_quantile(0.1) == 0.1);
  CHECK(PlanningOptionsLP::checked_aperture_quantile(0.0) == 0.0);
  CHECK(PlanningOptionsLP::checked_aperture_quantile(1.0) == 1.0);
  CHECK_THROWS_AS(
      std::ignore = PlanningOptionsLP::checked_aperture_quantile(1.5),
      std::invalid_argument);
  CHECK_THROWS_AS(std::ignore = PlanningOptionsLP::checked_aperture_quantile(
                      std::numeric_limits<double>::quiet_NaN()),
                  std::invalid_argument);
}

TEST_CASE("aperture_quantile / forward_scenes JSON")  // NOLINT
{
  const std::string_view js = R"({
    "level_array": [
      {"name": "l0",
       "sddp_options": {"num_apertures": 1, "aperture_quantile": 0.1,
                        "forward_scenes": 1}}
    ]
  })";
  const auto opts = daw::json::from_json<CascadeOptions>(js);
  REQUIRE(opts.level_array.size() == 1);
  REQUIRE(opts.level_array[0].sddp_options.has_value());
  const auto lso =
      opts.level_array[0].sddp_options.value_or(CascadeLevelMethod {});
  CHECK(lso.aperture_quantile == OptReal {0.1});
  CHECK(lso.forward_scenes == OptInt {1});

  const auto round = daw::json::to_json(opts);
  const auto back = daw::json::from_json<CascadeOptions>(round);
  REQUIRE(back.level_array[0].sddp_options.has_value());
  const auto lso_back =
      back.level_array[0].sddp_options.value_or(CascadeLevelMethod {});
  CHECK(lso_back.aperture_quantile == OptReal {0.1});
  CHECK(lso_back.forward_scenes == OptInt {1});

  const auto sddp =
      daw::json::from_json<SddpOptions>(R"({"aperture_quantile": 0.25})");
  CHECK(sddp.aperture_quantile == OptReal {0.25});

  CascadeLevelMethod a {.aperture_quantile = OptReal {0.1}};
  a.merge(CascadeLevelMethod {.forward_scenes = OptInt {1}});
  CHECK(a.aperture_quantile == OptReal {0.1});
  CHECK(a.forward_scenes == OptInt {1});
}

TEST_CASE("cascade_forward_scene_position")  // NOLINT
{
  const auto planning = make_4scene_wet_to_dry_planning();
  const auto& sim = planning.simulation;
  const std::optional<int> one {1};

  // head → aperture 1 → scenario 1 → scene position 0.
  CHECK(cascade_forward_scene_position(
            sim, one, ApertureSelectionMode::head, std::nullopt)
        == std::optional<std::size_t> {0});
  // tail → aperture 4 → scene position 3.
  CHECK(cascade_forward_scene_position(
            sim, one, ApertureSelectionMode::tail, std::nullopt)
        == std::optional<std::size_t> {3});
  // P50 of 4 equal entries: [0.5, 0.75) → aperture 3 → position 2.
  CHECK(
      cascade_forward_scene_position(sim, one, ApertureSelectionMode::head, 0.5)
      == std::optional<std::size_t> {2});

  // Inactive scene holding the picked scenario → first active scene.
  auto partial = sim;
  partial.scene_array[0].active = false;
  CHECK(cascade_forward_scene_position(
            partial, one, ApertureSelectionMode::head, std::nullopt)
        == std::optional<std::size_t> {1});

  // No aperture list → first active scene.
  auto no_list = sim;
  for (auto& phase : no_list.phase_array) {
    phase.apertures.clear();
  }
  CHECK(cascade_forward_scene_position(
            no_list, one, ApertureSelectionMode::head, 0.5)
        == std::optional<std::size_t> {0});

  // One active scene: nothing to restrict.
  auto single = sim;
  single.scene_array.resize(1);
  CHECK_FALSE(cascade_forward_scene_position(
                  single, one, ApertureSelectionMode::head, 0.5)
                  .has_value());
}

TEST_CASE(  // NOLINT
    "Cascade L0 with forward_scenes=1 and one quantile aperture is a "
    "deterministic Benders whose cuts reach every L1 scene")
{
  using gtopt::test::LogCapture;

  PlanningLP planning_lp(make_4scene_wet_to_dry_planning());

  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 30;
  base.min_iterations = 2;
  base.convergence_tol = 1e-6;
  base.apertures = std::nullopt;  // per-phase apertures
  base.enable_api = false;

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"l0_p30"},
          .model_options = ModelOptions {.use_single_bus = OptBool {true}},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {20},
                  .num_apertures = OptInt {1},
                  // [0.25, 0.5) → aperture 2 (inflow 9), scene uid 2.
                  .aperture_quantile = OptReal {0.30},
                  .forward_scenes = OptInt {1},
                  .convergence_tol = OptReal {1e-6},
              },
      },
      CascadeLevel {
          .name = OptName {"l1_all"},
          .model_options = ModelOptions {.use_single_bus = OptBool {true}},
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

  // INFO and above only, in a ring large enough for both levels: at the
  // default trace level a 4096-entry ring dropped L0's early lines once
  // L1 logged more (the "scene uid=2 only" line is logged before L0's
  // first iteration).
  LogCapture logs(std::size_t {1} << 16U, spdlog::level::info);
  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  const SolverOptions lp_opts;
  auto result = solver.solve(planning_lp, lp_opts);
  REQUIRE(result.has_value());
  REQUIRE(solver.level_stats().size() == 2);

  // L0 ran scene uid 2 only, with the one selected aperture.
  bool single_scene_logged = false;
  int l0_aperture_lines = 0;
  int l0_aperture_lines_one = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains("Cascade [l0_p30]") && m.contains("scene uid=2 only")) {
      single_scene_logged = true;
    }
  }
  CHECK(single_scene_logged);
  for (const auto& m : logs.messages()) {
    if (m.contains("SDDP Aperture") && m.contains("feasible")) {
      ++l0_aperture_lines;
      if (m.contains("/1 feasible")) {
        ++l0_aperture_lines_one;
      }
    }
    if (m.contains("Cascade [l1_all]")) {
      break;  // only L0's lines
    }
  }
  CHECK(l0_aperture_lines > 0);
  CHECK(l0_aperture_lines_one == l0_aperture_lines);

  // Deterministic: forward = backward = the P30 hydrology, LB = UB.
  const auto& s0 = solver.level_stats()[0];
  CHECK(s0.converged);
  CHECK(std::isfinite(s0.lower_bound));
  CHECK(s0.lower_bound == doctest::Approx(s0.upper_bound).epsilon(1e-5));

  // L1 received every L0 cut on each of its 4 scenes.
  const auto& s1 = solver.level_stats()[1];
  CHECK(s1.inherited.loaded);
  CHECK(s1.inherited.rows_read > 0);
  CHECK(s1.inherited.installed == 4 * s1.inherited.rows_read);
  CHECK(std::isfinite(s1.lower_bound));
  CHECK(s1.lower_bound <= s1.upper_bound + 1e-6);
}

TEST_CASE("Cascade level rejects forward_scenes other than 1")  // NOLINT
{
  PlanningLP planning_lp(make_4scene_wet_to_dry_planning());
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 3;
  base.apertures = std::nullopt;
  base.enable_api = false;
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"l0"},
          .sddp_options =
              CascadeLevelMethod {
                  .num_apertures = OptInt {1},
                  .forward_scenes = OptInt {2},
              },
      },
  };
  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  const SolverOptions lp_opts;
  const auto result = solver.solve(planning_lp, lp_opts);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().message.contains("forward_scenes = 2"));
}
