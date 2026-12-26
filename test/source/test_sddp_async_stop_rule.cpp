// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_async_stop_rule.cpp
 * @brief     The asynchronous SDDP path stops by the synchronous rule
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `solve_async` used to stop a scene (and, once every scene had, the
 * run) on the scene's own gap in every configuration: also with bound
 * stationarity on and under the nested mean-CVaR, where the synchronous
 * `iterate()` never stops on the gap.  Its aggregate stationary /
 * stateless check ran only when `stationary_tol > 0` and
 * `stationary_window > 0`, and its all-scenes-converged gate ignored
 * `aperture_drop_tolerance`.  Both paths now share one predicate
 * (`decide_iteration_stop` / `convergence_stop`, and its per-scene form
 * `evaluate_scene_gap_check`).  Each solve case below runs the same
 * planning and options through both paths.
 */

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Solve @p planning with @p opts on the synchronous (`async = false`)
/// or the asynchronous path (independent scenes, `max_async_spread = 2`).
[[nodiscard]] auto run_stop_rule(Planning planning,
                                 SDDPOptions opts,
                                 bool async) -> std::vector<SDDPIterationResult>
{
  opts.enable_api = false;
  opts.cut_sharing = CutSharingMode::none;
  opts.max_async_spread = async ? 2 : 0;
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  // The async aggregation reports the per-scene iterations; the sync
  // path does not.
  CHECK(results->front().scene_iterations.empty() == !async);
  return std::move(*results);
}

/// Iteration index of the first converged result (-1 = none).
[[nodiscard]] auto first_converged(const std::vector<SDDPIterationResult>& rs)
    -> int
{
  for (const auto& r : rs) {
    if (r.converged) {
      return static_cast<int>(r.iteration_index);
    }
  }
  return -1;
}

[[nodiscard]] auto first_converged_result(
    const std::vector<SDDPIterationResult>& rs) -> const SDDPIterationResult*
{
  for (const auto& r : rs) {
    if (r.converged) {
      return &r;
    }
  }
  return nullptr;
}

[[nodiscard]] auto any_converged(const std::vector<SDDPIterationResult>& rs)
    -> bool
{
  return first_converged(rs) >= 0;
}

}  // namespace

TEST_CASE("scene gap check follows the synchronous gap rule")  // NOLINT
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.convergence_tol = 0.01;
  const auto scene = [&](double gap, int dropped = 0, int solves = 0)
  {
    return evaluate_scene_gap_check(gap,
                                    IterationIndex {3},
                                    IterationIndex {0},
                                    o,
                                    dropped,
                                    /*fcuts=*/0,
                                    solves);
  };

  SUBCASE("stationarity on (default): the gap never stops a scene")
  {
    REQUIRE(o.stationarity_enabled());
    CHECK_FALSE(gap_stop_enabled(o));
    CHECK_FALSE(scene(0.0).converged());
  }
  SUBCASE("stationarity off: the gap band stops a scene")
  {
    o.stationary_tol = 0.0;
    CHECK(gap_stop_enabled(o));
    CHECK(scene(0.001).converged());
    CHECK_FALSE(scene(0.02).converged());
    // LB above UB (foreign / hot-start cuts): never a gap stop.
    CHECK_FALSE(scene(-0.5).converged());
  }
  SUBCASE("stationary_window = 0 disables stationarity as tol = 0 does")
  {
    o.stationary_window = 0;
    CHECK(gap_stop_enabled(o));
    CHECK(scene(0.001).converged());
  }
  SUBCASE("nested mean-CVaR: the gap is never a signal")
  {
    o.stationary_tol = 0.0;
    o.risk_measure = RiskMeasure::cvar;
    o.cvar_weight = 0.5;
    CHECK_FALSE(gap_stop_enabled(o));
    CHECK_FALSE(scene(0.0).converged());
  }
  SUBCASE("aperture_drop_tolerance gates the scene like the aggregate")
  {
    o.stationary_tol = 0.0;
    CHECK_FALSE(scene(0.001, /*dropped=*/1, /*solves=*/8).converged());
    CHECK(scene(0.001, 1, 8).apertures_blocked());
    o.aperture_drop_tolerance = 0.25;
    const auto c = scene(0.001, 1, 8);
    CHECK(c.converged());
    CHECK(c.apertures_tolerated);
    CHECK_FALSE(scene(0.001, 3, 8).converged());
  }
}

TEST_CASE("convergence_stop - one decision for both paths")  // NOLINT
{
  ConvergenceCheck c;
  c.past_min_iterations = true;
  CHECK(convergence_stop(c, false, false) == ConvergenceStop::none);
  // CI test only when it applies.
  CHECK(convergence_stop(c, false, true) == ConvergenceStop::none);
  CHECK(convergence_stop(c, true, true) == ConvergenceStop::statistical);
  c.gap_ok = true;
  CHECK(convergence_stop(c, false, false) == ConvergenceStop::gap);
  c.gap_ok = false;
  c.stationary_ok = true;
  CHECK(convergence_stop(c, false, false) == ConvergenceStop::stationary);
  c.stationary_ok = false;
  c.stateless_gap_ok = true;
  CHECK(convergence_stop(c, false, false) == ConvergenceStop::stateless);
  // The aperture gate blocks every criterion, the CI test included
  // (`statistical_ci_applies` needs `apertures_ok`).
  c.apertures_ok = false;
  CHECK(convergence_stop(c, false, false) == ConvergenceStop::none);
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.convergence_mode = ConvergenceMode::statistical;
  o.convergence_confidence = 0.95;
  CHECK_FALSE(statistical_ci_applies(c, o, 2));
  c.apertures_ok = true;
  CHECK(statistical_ci_applies(c, o, 2));
  CHECK_FALSE(statistical_ci_applies(c, o, 1));
  o.risk_measure = RiskMeasure::cvar;
  o.cvar_weight = 0.5;
  CHECK_FALSE(statistical_ci_applies(c, o, 2));

  SDDPIterationResult ir;
  c = ConvergenceCheck {};
  c.past_min_iterations = true;
  c.stationary_ok = true;
  c.ub_best_stalled = true;
  c.lb_stalled = true;
  apply_convergence_stop(
      ir, c, ConvergenceStop::stationary, StationaryBound::ub_best_lb);
  CHECK(ir.converged);
  CHECK(ir.stationary_converged);
  CHECK(ir.stalled_bound == StationaryBound::ub_best_lb);
}

TEST_CASE(  // NOLINT
    "SDDP stop rule - stationarity on: no early gap stop, sync and async")
{
  // convergence_tol = 1 puts every iteration's gap in the converged
  // band: before the fix the async path stopped both scenes on their gap
  // at the first iteration, the sync path waits for the bound stall.
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 12;
  o.min_iterations = 1;
  o.convergence_tol = 1.0;
  o.stationary_window = 3;
  REQUIRE(o.stationarity_enabled());

  const auto sync = run_stop_rule(
      make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/false);
  const auto async = run_stop_rule(
      make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/true);

  for (const auto* rs : {&sync, &async}) {
    const auto* first = first_converged_result(*rs);
    if (first == nullptr) {
      continue;  // ran to max_iterations: no gap stop either
    }
    CAPTURE(static_cast<int>(first->iteration_index));
    CHECK(first->stationary_converged);
    // The window needs stationary_window own iterations with cuts.
    CHECK(static_cast<int>(first->iteration_index) >= o.stationary_window);
  }
  CHECK(first_converged(async) == first_converged(sync));
}

TEST_CASE(  // NOLINT
    "SDDP stop rule - nested mean-CVaR: same stop, sync and async")
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 6;
  o.min_iterations = 1;
  o.convergence_tol = 1.0;  // a gap test would stop at once
  o.risk_measure = RiskMeasure::cvar;
  o.cvar_alpha = 0.5;
  o.cvar_weight = 0.5;

  SUBCASE("stationarity off: only max_iterations stops either path")
  {
    o.stationary_tol = 0.0;
    const auto sync = run_stop_rule(
        make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/false);
    const auto async = run_stop_rule(
        make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/true);
    CHECK_FALSE(any_converged(sync));
    CHECK_FALSE(any_converged(async));
    // Every scene trained the full budget on the async path.
    for (const auto it : async.back().scene_iterations) {
      CHECK(it >= o.max_iterations - 1);
    }
  }
  SUBCASE("stationarity on: same stop iteration and reason")
  {
    o.max_iterations = 15;
    o.stationary_window = 2;
    const auto sync = run_stop_rule(
        make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/false);
    const auto async = run_stop_rule(
        make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/true);
    CHECK(first_converged(async) == first_converged(sync));
    const auto* s = first_converged_result(sync);
    const auto* a = first_converged_result(async);
    CHECK((s == nullptr) == (a == nullptr));
    if (s != nullptr && a != nullptr) {
      CHECK(s->stationary_converged);
      CHECK(a->stationary_converged);
      CHECK(a->stalled_bound == s->stalled_bound);
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP stop rule - aperture_drop_tolerance accepts convergence in both")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto planning = [&]
  {
    auto p = make_4aperture_10phase_two_reservoir_planning(
        /*soft_efin=*/false);
    p.options.lp_matrix_options.solver_name = solver;
    return p;
  };
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 10;
  o.min_iterations = 2;
  o.convergence_tol = 1.0;
  o.stationary_tol = 0.0;  // gap test: per scene on the async path
  o.apertures = std::nullopt;
  o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  o.aperture_drop_tolerance = 1.0;  // every infeasible solve tolerated

  const auto sync = run_stop_rule(planning(), o, /*async=*/false);
  const auto async = run_stop_rule(planning(), o, /*async=*/true);
  CHECK(any_converged(sync));
  CHECK(any_converged(async));
  CHECK(first_converged(async) == first_converged(sync));
  for (const auto* rs : {&sync, &async}) {
    for (const auto& r : *rs) {
      CHECK(r.apertures_dropped + r.aperture_fcuts <= r.aperture_solves);
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP stop rule - stationary_tol = 0 / stationary_window = 0, sync and "
    "async")
{
  for (const bool zero_window : {false, true}) {
    CAPTURE(zero_window);
    SDDPOptions o = gtopt::test::engine_sddp_options();
    o.max_iterations = 6;
    o.min_iterations = 2;
    if (zero_window) {
      o.stationary_window = 0;
    } else {
      o.stationary_tol = 0.0;
    }
    REQUIRE_FALSE(o.stationarity_enabled());

    // Gap band wide open: both stop on the gap at min_iterations.
    o.convergence_tol = 1.0;
    {
      const auto sync = run_stop_rule(
          make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/false);
      const auto async = run_stop_rule(
          make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/true);
      CHECK(first_converged(sync) == o.min_iterations - 1);
      CHECK(first_converged(async) == first_converged(sync));
      for (const auto* rs : {&sync, &async}) {
        const auto* first = first_converged_result(*rs);
        REQUIRE(first != nullptr);
        CHECK_FALSE(first->stationary_converged);
      }
    }
    // Gap test disabled: neither path has a stop criterion left.
    o.convergence_tol = -1.0;
    {
      const auto sync = run_stop_rule(
          make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/false);
      const auto async = run_stop_rule(
          make_2scene_3phase_hydro_planning(0.5, 0.5), o, /*async=*/true);
      CHECK_FALSE(any_converged(sync));
      CHECK_FALSE(any_converged(async));
    }
  }
}

TEST_CASE("SDDP async mode warns once that it is experimental")  // NOLINT
{
  const auto run = [](int spread)
  {
    const gtopt::test::LogCapture logs;
    PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
    SDDPOptions o = gtopt::test::engine_sddp_options();
    o.max_iterations = 2;
    o.enable_api = false;
    o.cut_sharing = CutSharingMode::none;
    o.max_async_spread = spread;
    SDDPMethod sddp(plp, o);
    REQUIRE(sddp.solve().has_value());
    return std::ranges::count_if(logs.messages(),
                                 [](const std::string& m)
                                 {
                                   return m.contains("max_async_spread")
                                       && m.contains("EXPERIMENTAL");
                                 });
  };
  CHECK(run(/*spread=*/2) == 1);
  CHECK(run(/*spread=*/0) == 0);
}
