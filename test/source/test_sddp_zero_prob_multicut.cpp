// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_zero_prob_multicut.cpp
 * @brief     A scene with probability 0 under multicut / phi_expectation
 *            pricing contributes nothing to the lower bound
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Multicut puts scene r's cut on `varphi_r` in EVERY scene-LP.  The LP of
 * a scene with p_s = 0 folds its dispatch by 0, but its `varphi_r`
 * columns still receive the other scenes' cuts.  Priced at the old
 * uniform fallback `1/n_alpha`, that LP added `(1/N)·Σ_r varphi_r > 0`
 * to the lower bound `Σ_s obj_s`: with p = (0, 1) the LB counted half of
 * the probable scene's future a second time and stayed above the UB.  The
 * M4 weight of a zero-mass scene is 0, as the MK1 (markov) weight already
 * was.
 */

#include <cstddef>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Last-iteration (upper, lower) bounds of the 2-scene 3-phase hydro
/// fixture with scene probabilities (@p p1, @p p2), pure Benders backward.
[[nodiscard]] auto zpm_bounds(double p1, double p2, CutSharingMode sharing)
    -> std::pair<double, double>
{
  PlanningLP plp(make_2scene_3phase_hydro_planning(p1, p2));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 15;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = sharing;
  opts.apertures = std::vector<Uid> {};  // pure Benders backward pass
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {results->back().upper_bound, results->back().lower_bound};
}

}  // namespace

TEST_CASE(
    "alpha_col_weights - a zero-mass scene prices its columns 0")  // NOLINT
{
  const PlanningLP plp(make_2scene_3phase_hydro_planning(0.0, 1.0));
  const auto& sim = plp.simulation();
  constexpr std::size_t n_alpha = 2;

  SUBCASE("multicut (M4): w = p_s, 0 for the zero-mass scene")
  {
    const auto w0 = alpha_col_weights(sim,
                                      CutSharingMode::multicut,
                                      nullptr,
                                      SceneIndex {0},
                                      n_alpha,
                                      /*terminal_phase=*/false);
    const auto w1 = alpha_col_weights(sim,
                                      CutSharingMode::multicut,
                                      nullptr,
                                      SceneIndex {1},
                                      n_alpha,
                                      /*terminal_phase=*/false);
    REQUIRE(w0.size() == n_alpha);
    REQUIRE(w1.size() == n_alpha);
    for (std::size_t r = 0; r < n_alpha; ++r) {
      CHECK(w0[r] == 0.0);
      CHECK(w1[r] == doctest::Approx(1.0));
    }
  }

  SUBCASE("phi_expectation terminal: w = p_s / NVarPhi, 0 for p_s = 0")
  {
    const auto w0 = alpha_col_weights(sim,
                                      CutSharingMode::multicut,
                                      nullptr,
                                      SceneIndex {0},
                                      n_alpha,
                                      /*terminal_phase=*/true,
                                      /*terminal_phi_count=*/n_alpha);
    const auto w1 = alpha_col_weights(sim,
                                      CutSharingMode::multicut,
                                      nullptr,
                                      SceneIndex {1},
                                      n_alpha,
                                      /*terminal_phase=*/true,
                                      /*terminal_phi_count=*/n_alpha);
    REQUIRE(w0.size() == n_alpha);
    REQUIRE(w1.size() == n_alpha);
    for (std::size_t r = 0; r < n_alpha; ++r) {
      CHECK(w0[r] == 0.0);
      CHECK(w1[r] == doctest::Approx(0.5));
    }
  }

  SUBCASE("every scene degenerate: the uniform fallback stays")
  {
    const PlanningLP degenerate(make_2scene_3phase_hydro_planning(0.0, 0.0));
    const auto w = alpha_col_weights(degenerate.simulation(),
                                     CutSharingMode::multicut,
                                     nullptr,
                                     SceneIndex {0},
                                     n_alpha,
                                     /*terminal_phase=*/false);
    REQUIRE(w.size() == n_alpha);
    CHECK(w[0] == doctest::Approx(0.5));
    CHECK(w[1] == doctest::Approx(0.5));
  }
}

TEST_CASE(  // NOLINT
    "SDDP multicut - a zero-probability scene does not lift the LB over the "
    "UB")
{
  // Reference: single-α `none`.  The zero-mass scene's own cuts come from
  // an LP folded by 0, so its α stays 0 and the LB is the probable
  // scene's optimum alone.
  const auto [ub_none, lb_none] = zpm_bounds(0.0, 1.0, CutSharingMode::none);
  REQUIRE(lb_none > 0.0);
  CHECK(lb_none <= (ub_none * (1.0 + 1.0e-6)) + 1.0e-6);

  const auto [ub, lb] = zpm_bounds(0.0, 1.0, CutSharingMode::multicut);
  CAPTURE(ub);
  CAPTURE(lb);
  CAPTURE(lb_none);
  // Before the fix the zero-mass scene's varphi_1 (priced 1/2) carried
  // scene 2's future: LB ≈ lb_none + 0.5·future > UB.
  CHECK(lb <= (ub * (1.0 + 1.0e-6)) + 1.0e-6);
  CHECK(lb == doctest::Approx(lb_none).epsilon(1.0e-6));
  CHECK(ub == doctest::Approx(ub_none).epsilon(1.0e-6));
}
