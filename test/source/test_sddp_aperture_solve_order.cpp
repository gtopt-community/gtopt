// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_solve_order.cpp
 * @brief     Tests for `sddp_options.aperture_solve_order`
 * @date      2026-12-06
 *
 * The option orders the apertures of a (scene, phase) for the backward
 * warm chain.  It changes neither the aperture set nor the weights, so the
 * expected cut — and with it the bounds — must not depend on it.
 */

#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "sddp_helpers.hpp"

using namespace gtopt;

TEST_CASE("SddpOptions::aperture_solve_order defaults to reverse")  // NOLINT
{
  const SddpOptions opts;
  CHECK_FALSE(opts.aperture_solve_order.has_value());

  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  const PlanningLP plp(std::move(planning));
  CHECK(plp.options().sddp_aperture_solve_order()
        == ApertureSolveOrder::reverse);

  const SDDPOptions rt;
  CHECK(rt.aperture_solve_order == ApertureSolveOrder::reverse);
}

TEST_CASE(
    "PlanningOptionsLP resolves an explicit aperture_solve_order")  // NOLINT
{
  for (const auto& [name, order] :
       {std::pair {"given", ApertureSolveOrder::given},
        std::pair {"reverse", ApertureSolveOrder::reverse},
        std::pair {"uid", ApertureSolveOrder::uid}})
  {
    CAPTURE(name);
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_solve_order = name;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_solve_order() == order);
  }
}

TEST_CASE("SddpOptions::merge propagates aperture_solve_order")  // NOLINT
{
  SddpOptions base;
  base.merge(SddpOptions {.aperture_solve_order = "uid"});
  CHECK(base.aperture_solve_order.value_or("") == "uid");

  // An unset overlay keeps the base value.
  base.merge(SddpOptions {});
  CHECK(base.aperture_solve_order.value_or("") == "uid");
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_solve_order does not change the bounds")
{
  constexpr int kIters = 8;
  constexpr double kParityTol = 1e-6;

  const auto run_with_order =
      [&](ApertureSolveOrder order,
          ApertureSolveMode mode) -> std::pair<double, double>
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    PlanningLP planning_lp(std::move(planning));

    SDDPOptions sddp_opts;
    sddp_opts.max_iterations = kIters;
    sddp_opts.convergence_tol = 1e-9;
    sddp_opts.stationary_tol = 0.0;
    sddp_opts.cut_sharing = CutSharingMode::multicut;
    sddp_opts.apertures = std::vector<Uid> {
        Uid {1},
        Uid {2},
    };
    sddp_opts.aperture_solve_mode = mode;
    sddp_opts.enable_api = false;
    sddp_opts.aperture_solve_order = order;

    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    const auto& last = results->back();
    return {last.upper_bound, last.lower_bound};
  };

  for (const auto mode : {ApertureSolveMode::warm, ApertureSolveMode::cold}) {
    CAPTURE(enum_name(mode));
    const auto [ub0, lb0] = run_with_order(ApertureSolveOrder::given, mode);
    for (const auto order :
         {ApertureSolveOrder::reverse, ApertureSolveOrder::uid})
    {
      CAPTURE(enum_name(order));
      const auto [ub, lb] = run_with_order(order, mode);
      CHECK(ub == doctest::Approx(ub0).epsilon(kParityTol));
      CHECK(lb == doctest::Approx(lb0).epsilon(kParityTol));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_solve_order under cut_sharing none and an "
    "implicit aperture list")
{
  // `cut_sharing = none` runs the non-synchronized backward pass (the
  // second call site), and without `sddp_options.apertures` the phase
  // has no list of its own: the order applies to the active definitions.
  const auto run_with_order =
      [](ApertureSolveOrder order) -> std::pair<double, double>
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.simulation.aperture_array = Array<Aperture> {
        Aperture {
            .uid = Uid {2},
            .source_scenario = Uid {2},
            .probability_factor = 0.5,
        },
        Aperture {
            .uid = Uid {1},
            .source_scenario = Uid {1},
            .probability_factor = 0.5,
        },
    };
    PlanningLP planning_lp(std::move(planning));

    SDDPOptions sddp_opts;
    sddp_opts.max_iterations = 8;
    sddp_opts.convergence_tol = 1e-9;
    sddp_opts.stationary_tol = 0.0;
    sddp_opts.cut_sharing = CutSharingMode::none;
    sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
    sddp_opts.enable_api = false;
    sddp_opts.aperture_solve_order = order;

    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return {results->back().upper_bound, results->back().lower_bound};
  };

  const auto [ub0, lb0] = run_with_order(ApertureSolveOrder::given);
  for (const auto order :
       {ApertureSolveOrder::reverse, ApertureSolveOrder::uid})
  {
    CAPTURE(enum_name(order));
    const auto [ub, lb] = run_with_order(order);
    CHECK(ub == doctest::Approx(ub0).epsilon(1e-6));
    CHECK(lb == doctest::Approx(lb0).epsilon(1e-6));
  }
}

TEST_CASE("An unknown aperture_solve_order is rejected")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.sddp_options.aperture_solve_order = "driest";
  const PlanningLP plp(std::move(planning));
  CHECK_THROWS(std::ignore = plp.options().sddp_aperture_solve_order());
}
