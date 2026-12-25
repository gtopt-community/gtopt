// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_forward_coverage.cpp
 * @brief     SDDP forward sampling: cut routing (#1113) and the aperture
 *            forward pass (#1112) on the eflow hydro-thermal system
 * @date      2026-12-14
 *
 * The system is the three-stage hydro-thermal case of
 * `cases/hydro_thermal_eflow` (SDDP.jl *Hydro_thermal*): reservoir
 * [5, 15], x0 = 10, demand 7.5, thermal cost 1/2/3 by stage, inflows
 * {0, 3, 10}.  Hazard-decision tree values (`reference_lp.py`): 11.722222
 * over the equiprobable first-stage inflow, 5.5 given a first-stage
 * inflow of 10.
 *
 * internal #1113 — pure-Benders backward under `forward_sampling_mode =
 * resampled`: three Latin-square scenes (0/3/10, 3/10/0, 10/0/3), no
 * apertures.  The forward pass draws the scene data of phases 2-3, so the
 * resampled process is the tree (value 11.722222).  Before the fix the
 * backward cut, built at the drawn realization, was installed on the
 * driver's own column: LB 20.777778 (multicut) and 21.333333 (none), far
 * above every process value.  Now multicut puts it on `varphi_r` and the
 * other modes rebuild it from the scene's own data.
 *
 * internal #1112 — one scene with inflow 10 in every stage and apertures
 * {0, 3, 10}: the persistent forward path ends every phase full, never
 * visits the states the backward apertures reach, and the LB stalls (0
 * with HiGHS, 5.166667 with CPLEX after 30 iterations, tree 5.5).
 * `forward_sampling_mode = apertures` draws the forward inflow from the
 * apertures and reaches the tree value.
 *
 * The bound values after the fix are derived, not yet measured: this file
 * was written without a build (state as of 2026-12-14).
 */

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Three Latin-square scenes (first_dry 0/3/10, first_mid 3/10/0,
/// first_wet 10/0/3), p = 1/3 each, no apertures (pure-Benders backward).
constexpr std::string_view kLatinSquareNoApertures = R"({
  "options": {
    "method": "sddp",
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {
      "use_single_bus": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 1000.0
    },
    "sddp_options": {
      "max_iterations": 60,
      "min_iterations": 60,
      "convergence_tol": 1e-06,
      "stationary_tol": 0.0,
      "alpha_min": 0.0
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [
      {"uid": 1, "duration": 1.0},
      {"uid": 2, "duration": 1.0},
      {"uid": 3, "duration": 1.0}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1},
      {"uid": 3, "first_block": 2, "count_block": 1}
    ],
    "scenario_array": [
      {"uid": 1, "name": "p012", "probability_factor": 0.3333333333333333},
      {"uid": 2, "name": "p120", "probability_factor": 0.3333333333333333},
      {"uid": 3, "name": "p201", "probability_factor": 0.3333333333333333}
    ],
    "scene_array": [
      {"uid": 1, "name": "first_dry", "first_scenario": 0,
       "count_scenario": 1},
      {"uid": 2, "name": "first_mid", "first_scenario": 1,
       "count_scenario": 1},
      {"uid": 3, "name": "first_wet", "first_scenario": 2,
       "count_scenario": 1}
    ],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1},
      {"uid": 2, "first_stage": 1, "count_stage": 1},
      {"uid": 3, "first_stage": 2, "count_stage": 1}
    ]
  },
  "system": {
    "name": "eflow_latin_square",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "junction_array": [
      {"uid": 1, "name": "j_top"},
      {"uid": 2, "name": "j_mid"}
    ],
    "waterway_array": [
      {"uid": 1, "name": "ww_turb", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 50.0},
      {"uid": 2, "name": "ww_spill", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 10000.0},
      {"uid": 3, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv", "junction": "j_top", "capacity": 15.0,
       "emin": 5.0, "emax": 15.0, "eini": 10.0,
       "flow_conversion_rate": 1.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow", "direction": 1, "junction": "j_top",
       "discharge": [[[0.0], [3.0], [10.0]],
                     [[3.0], [10.0], [0.0]],
                     [[10.0], [0.0], [3.0]]]}
    ],
    "generator_array": [
      {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0,
       "capacity": 50.0},
      {"uid": 2, "name": "g_thermal", "bus": 1,
       "gcost": [[[1.0], [2.0], [3.0]],
                 [[1.0], [2.0], [3.0]],
                 [[1.0], [2.0], [3.0]]],
       "capacity": 100.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t", "waterway": "ww_turb",
       "generator": "g_hydro", "production_factor": 1.0}
    ],
    "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 7.5}]
  }
})";

/// One scene with inflow 10 in every stage (scenario p222) and the
/// apertures {0, 3, 10} (scenarios p000 / p111 / p222, q = 1/3) on every
/// phase.
constexpr std::string_view kAlwaysWetWithApertures = R"({
  "options": {
    "method": "sddp",
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {
      "use_single_bus": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 1000.0
    },
    "sddp_options": {
      "max_iterations": 30,
      "min_iterations": 30,
      "convergence_tol": 1e-06,
      "stationary_tol": 0.0,
      "alpha_min": 0.0
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [
      {"uid": 1, "duration": 1.0},
      {"uid": 2, "duration": 1.0},
      {"uid": 3, "duration": 1.0}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1},
      {"uid": 3, "first_block": 2, "count_block": 1}
    ],
    "scenario_array": [
      {"uid": 1, "name": "p000", "probability_factor": 0.0},
      {"uid": 2, "name": "p111", "probability_factor": 0.0},
      {"uid": 3, "name": "p222", "probability_factor": 1.0}
    ],
    "scene_array": [
      {"uid": 1, "name": "always_wet", "first_scenario": 2,
       "count_scenario": 1}
    ],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1, "apertures": [1, 2, 3]},
      {"uid": 2, "first_stage": 1, "count_stage": 1, "apertures": [1, 2, 3]},
      {"uid": 3, "first_stage": 2, "count_stage": 1, "apertures": [1, 2, 3]}
    ],
    "aperture_array": [
      {"uid": 1, "source_scenario": 1,
       "probability_factor": 0.3333333333333333},
      {"uid": 2, "source_scenario": 2,
       "probability_factor": 0.3333333333333333},
      {"uid": 3, "source_scenario": 3,
       "probability_factor": 0.3333333333333333}
    ]
  },
  "system": {
    "name": "eflow_always_wet",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "junction_array": [
      {"uid": 1, "name": "j_top"},
      {"uid": 2, "name": "j_mid"}
    ],
    "waterway_array": [
      {"uid": 1, "name": "ww_turb", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 50.0},
      {"uid": 2, "name": "ww_spill", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 10000.0},
      {"uid": 3, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv", "junction": "j_top", "capacity": 15.0,
       "emin": 5.0, "emax": 15.0, "eini": 10.0,
       "flow_conversion_rate": 1.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow", "direction": 1, "junction": "j_top",
       "discharge": [[[0.0], [0.0], [0.0]],
                     [[3.0], [3.0], [3.0]],
                     [[10.0], [10.0], [10.0]]]}
    ],
    "generator_array": [
      {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0,
       "capacity": 50.0},
      {"uid": 2, "name": "g_thermal", "bus": 1,
       "gcost": [[[1.0], [2.0], [3.0]],
                 [[1.0], [2.0], [3.0]],
                 [[1.0], [2.0], [3.0]]],
       "capacity": 100.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t", "waterway": "ww_turb",
       "generator": "g_hydro", "production_factor": 1.0}
    ],
    "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 7.5}]
  }
})";

/// Hazard-decision tree value over the equiprobable first-stage inflow.
constexpr double kTreeValue = 11.722222222222223;
/// Tree value given a first-stage inflow of 10.
constexpr double kTreeValueFirstWet = 5.5;
/// Persistent per-scene value of the three Latin-square paths (the
/// `none` bound: each scene on its own deterministic path).
constexpr double kLatinSquarePersistentValue = 6.0;
constexpr double kBoundTol = 1.0e-6;

/// Final reported (running-best) SDDP lower bound of @p json solved with
/// the given cut sharing and forward sampling.  The running best makes a
/// "≤" check cover every iteration.
[[nodiscard]] double coverage_lower_bound(std::string_view json,
                                          CutSharingMode sharing,
                                          ForwardSamplingMode sampling,
                                          std::string_view tag)
{
  auto planning = test_json::planning_from_json(json);
  planning.options.sddp_options.cut_sharing_mode = sharing;
  planning.options.sddp_options.forward_sampling_mode = sampling;
  planning.options.output_directory = test::unique_test_dir(tag).string();

  const PlanningOptionsLP options_lp(planning.options);
  auto method = make_planning_method(options_lp, /*num_phases=*/3);
  REQUIRE(method != nullptr);
  auto* sddp = dynamic_cast<SDDPPlanningMethod*>(method.get());
  REQUIRE(sddp != nullptr);
  PlanningLP plp(std::move(planning));
  REQUIRE(method->solve(plp, SolverOptions {}).has_value());
  REQUIRE_FALSE(sddp->last_results().empty());
  return sddp->last_results().back().lower_bound;
}

}  // namespace

TEST_CASE("resampled_cut_route — data and column of a backward cut")  // NOLINT
{
  const std::array masses {0.2, 0.3, 0.5};
  const SceneIndex s0 {0};
  const SceneIndex s1 {1};
  const SceneIndex s2 {2};

  SUBCASE("no draw: own data, own column")
  {
    const auto r =
        resampled_cut_route(CutSharingMode::multicut, s1, std::nullopt, masses);
    CHECK(r.realization == s1);
    CHECK(r.alpha_source == s1);
    CHECK(r.scale == doctest::Approx(1.0));
  }

  SUBCASE("draw of the driver itself: own data, own column")
  {
    const auto r =
        resampled_cut_route(CutSharingMode::multicut, s1, s1, masses);
    CHECK(r.realization == s1);
    CHECK(r.alpha_source == s1);
    CHECK(r.scale == doctest::Approx(1.0));
  }

  SUBCASE("multicut: drawn data, drawn column, scale p_r / p_s")
  {
    const auto r =
        resampled_cut_route(CutSharingMode::multicut, s0, s2, masses);
    CHECK(r.realization == s2);
    CHECK(r.alpha_source == s2);
    CHECK(r.scale == doctest::Approx(0.5 / 0.2));
  }

  SUBCASE("single-α and markov modes: own data, own column")
  {
    for (const auto mode : {CutSharingMode::none,
                            CutSharingMode::one_phi,
                            CutSharingMode::exchangeable,
                            CutSharingMode::markov})
    {
      const auto mode_name = enum_name(mode);
      CAPTURE(mode_name);
      const auto r = resampled_cut_route(mode, s0, s2, masses);
      CHECK(r.realization == s0);
      CHECK(r.alpha_source == s0);
      CHECK(r.scale == doctest::Approx(1.0));
    }
  }

  SUBCASE("zero mass or index out of range: own data, own column")
  {
    const std::array zero_driver {0.0, 0.5, 0.5};
    const auto a =
        resampled_cut_route(CutSharingMode::multicut, s0, s1, zero_driver);
    CHECK(a.realization == s0);
    CHECK(a.alpha_source == s0);
    const std::array zero_drawn {0.5, 0.0, 0.5};
    const auto b =
        resampled_cut_route(CutSharingMode::multicut, s0, s1, zero_drawn);
    CHECK(b.alpha_source == s0);
    const std::array short_masses {1.0};
    const auto c =
        resampled_cut_route(CutSharingMode::multicut, s0, s2, short_masses);
    CHECK(c.alpha_source == s0);
    CHECK(c.scale == doctest::Approx(1.0));
  }
}

TEST_CASE(  // NOLINT
    "SDDP resampled forward, pure-Benders backward: multicut bound is the "
    "resampled-process value, never above it (internal #1113)")
{
  // Before the fix: 20.777778 (the drawn realization's cut on the
  // driver's own varphi_s).
  const double lb = coverage_lower_bound(kLatinSquareNoApertures,
                                         CutSharingMode::multicut,
                                         ForwardSamplingMode::resampled,
                                         "cov_1113_multicut");
  CAPTURE(lb);
  CHECK(lb <= kTreeValue + kBoundTol);
  // 60 iterations draw every (driver, phase-2 draw, phase-3 draw)
  // combination of the deterministic seed at least once.
  CHECK(lb == doctest::Approx(kTreeValue).epsilon(kBoundTol));
}

TEST_CASE(  // NOLINT
    "SDDP resampled forward, pure-Benders backward: cut_sharing none bounds "
    "the scene's own path (internal #1113)")
{
  // Before the fix: 21.333333 (cuts of the drawn realizations on the
  // scene's single α).  Now every cut is rebuilt from the scene's own
  // data, so the bound is the persistent per-scene value.
  const double lb = coverage_lower_bound(kLatinSquareNoApertures,
                                         CutSharingMode::none,
                                         ForwardSamplingMode::resampled,
                                         "cov_1113_none");
  CAPTURE(lb);
  CHECK(lb <= kLatinSquarePersistentValue + kBoundTol);
  CHECK(lb == doctest::Approx(kLatinSquarePersistentValue).epsilon(kBoundTol));
}

TEST_CASE(  // NOLINT
    "SDDP forward sampling apertures: the bound reaches the tree value where "
    "the persistent path stalls (internal #1112)")
{
  SUBCASE("persistent: the forward path never leaves the full reservoir")
  {
    // Measured 2026-12-14 (1.4.0 build): 0 with HiGHS, 5.166667 with
    // CPLEX — a valid but loose bound for every solver tried.
    const double lb = coverage_lower_bound(kAlwaysWetWithApertures,
                                           CutSharingMode::none,
                                           ForwardSamplingMode::persistent,
                                           "cov_1112_persistent");
    CAPTURE(lb);
    CHECK(lb <= kTreeValueFirstWet + kBoundTol);
    CHECK(lb < kTreeValueFirstWet - 0.1);
  }

  SUBCASE("apertures: the forward inflow is drawn from the apertures")
  {
    const double lb = coverage_lower_bound(kAlwaysWetWithApertures,
                                           CutSharingMode::none,
                                           ForwardSamplingMode::apertures,
                                           "cov_1112_apertures");
    CAPTURE(lb);
    CHECK(lb <= kTreeValueFirstWet + kBoundTol);
    CHECK(lb == doctest::Approx(kTreeValueFirstWet).epsilon(kBoundTol));
  }
}

TEST_CASE("ForwardSamplingMode — apertures name round trip")  // NOLINT
{
  CHECK(enum_from_name<ForwardSamplingMode>("apertures")
        == ForwardSamplingMode::apertures);
  CHECK(enum_name(ForwardSamplingMode::apertures) == "apertures");
}
