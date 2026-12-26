// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_backward_fallback.cpp
 * @brief     Fallback paths of the SDDP backward pass and its set-up
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Paths the profiled 1.5.0 runs executed and no unit test reached
 * (coverage x profiling cross-check of the 1.5.0 candidate):
 *
 *  1. `backward_pass_with_apertures` with apertures requested (the
 *     default) and no aperture pool falls back to `backward_pass`: the
 *     run is the plain Benders run, iteration by iteration.  (The
 *     profile of `sddp_hydro_3phase` charged this to the scene fallback
 *     line below: the two identical tail calls are merged in a release
 *     build.)
 *  2. `backward_pass_with_apertures` on a scene WITHOUT scenarios falls
 *     back to `backward_pass` after the aperture pool was resolved
 *     (source/sddp_aperture_pass.cpp, `scene_scenarios.empty()`): same
 *     result, no crash.
 *  3. `boundary_cuts_mode = phi_expectation` with a boundary-cut file
 *     that cannot be read, under `input_options.missing_cuts_file =
 *     warn`, warns and runs without boundary cuts: the same bounds as a
 *     run without a boundary-cut file.  Under the default (`error`) the
 *     run is refused.
 */

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/aperture.hpp>
#include <gtopt/input_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace sddp_bwd_fallback_test
{
namespace
{

[[nodiscard]] SDDPOptions bwd_fallback_opts()
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 8;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  return opts;
}

[[nodiscard]] std::vector<SDDPIterationResult> bwd_fallback_solve(
    Planning planning, SDDPOptions opts)
{
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, std::move(opts));
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return std::move(*results);
}

/// Bounds and cut counts of two runs agree iteration by iteration.
void bwd_fallback_check_same_run(const std::vector<SDDPIterationResult>& a,
                                 const std::vector<SDDPIterationResult>& b)
{
  REQUIRE(a.size() == b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    CAPTURE(i);
    CHECK(a[i].lower_bound == doctest::Approx(b[i].lower_bound).epsilon(1e-6));
    CHECK(a[i].upper_bound == doctest::Approx(b[i].upper_bound).epsilon(1e-6));
    CHECK(a[i].cuts_added == b[i].cuts_added);
  }
}

/// One phase, two scenes: "full" holds the only scenario, "empty" (uid 7)
/// holds none.  One aperture (scenario 1), so the aperture pool of the
/// backward pass is non-empty and the scene check is what decides.
[[nodiscard]] Planning bwd_fallback_empty_scene_planning()
{
  auto planning = make_single_phase_planning();
  planning.simulation.scene_array = {
      {
          .uid = Uid {1},
          .name = "full",
          .active = {},
          .first_scenario = 0,
          .count_scenario = 1,
      },
      {
          .uid = Uid {7},
          .name = "empty",
          .active = {},
          .first_scenario = 1,
          .count_scenario = 0,
      },
  };
  planning.simulation.aperture_array = {
      {
          .uid = Uid {1},
          .source_scenario = Uid {1},
          .probability_factor = 1.0,
      },
  };
  return planning;
}

}  // namespace
}  // namespace sddp_bwd_fallback_test

TEST_CASE(  // NOLINT
    "SDDP backward fallback - no aperture pool runs the plain Benders pass")
{
  using namespace sddp_bwd_fallback_test;

  // Default options: apertures requested, but the case has no
  // aperture_array, so every scene goes through
  // backward_pass_with_apertures -> backward_pass.
  auto requested = bwd_fallback_opts();
  REQUIRE(requested.apertures_requested());
  // `apertures = []`: the drivers call backward_pass directly.
  auto disabled = bwd_fallback_opts();
  disabled.apertures = std::vector<Uid> {};
  REQUIRE_FALSE(disabled.apertures_requested());

  const auto via_apertures =
      bwd_fallback_solve(make_3phase_hydro_planning(), requested);
  const auto plain = bwd_fallback_solve(make_3phase_hydro_planning(), disabled);

  bwd_fallback_check_same_run(via_apertures, plain);
  int total_cuts = 0;
  for (const auto& r : via_apertures) {
    CHECK(r.aperture_solves == 0);
    total_cuts += r.cuts_added;
  }
  CHECK(total_cuts > 0);  // the fallback did build Benders cuts
}

TEST_CASE(  // NOLINT
    "SDDP backward fallback - a scene without scenarios uses backward_pass")
{
  using namespace sddp_bwd_fallback_test;

  PlanningLP plp(bwd_fallback_empty_scene_planning());
  const auto& scenes = plp.simulation().scenes();
  REQUIRE(scenes.size() == 2);
  REQUIRE_FALSE(scenes.front().scenarios().empty());
  REQUIRE(scenes.back().scenarios().empty());

  SDDPMethod sddp(plp, bwd_fallback_opts());
  REQUIRE(sddp.ensure_initialized().has_value());
  // The pool is resolved from the aperture_array (non-empty): the empty
  // scene is what sends the pass back to backward_pass.
  REQUIRE(plp.simulation().apertures().size() == 1);

  const gtopt::test::LogCapture logs;
  const SolverOptions lp_opts {};
  const auto empty_scene = SceneIndex {1};
  const auto fallback = sddp.backward_pass_with_apertures(
      empty_scene, lp_opts, IterationIndex {0});
  const auto plain =
      sddp.backward_pass(empty_scene, lp_opts, IterationIndex {0});

  REQUIRE(fallback.has_value());
  REQUIRE(plain.has_value());
  CHECK(fallback.value_or(-1) == plain.value_or(-2));
  CHECK(fallback.value_or(-1) == 0);  // one phase: nothing to cut
  // The aperture pass started (past the pool resolution) for scene uid 7.
  CHECK(logs.contains("SDDP Aperture [i1 s7]: backward starting"));

  // The scene with a scenario takes the regular aperture path: same
  // (empty) result on a one-phase case, no crash either.
  const auto full = sddp.backward_pass_with_apertures(
      SceneIndex {0}, lp_opts, IterationIndex {0});
  REQUIRE(full.has_value());
  CHECK(full.value_or(-1) == 0);
}

TEST_CASE(  // NOLINT
    "SDDP phi_expectation with an unreadable boundary-cut file runs uncut")
{
  using namespace sddp_bwd_fallback_test;

  const auto dir = gtopt::test::unique_test_dir("sddp_phi_missing_cuts");
  const auto missing = (dir / "no_such_boundary_cuts.csv").string();
  REQUIRE_FALSE(std::filesystem::exists(missing));

  const auto baseline =
      bwd_fallback_solve(make_3phase_hydro_planning(), bwd_fallback_opts());

  auto phi = bwd_fallback_opts();
  phi.boundary_cuts_file = missing;
  phi.boundary_cuts_mode = BoundaryCutsMode::phi_expectation;

  // Default policy (missing_cuts_file = error): a named FutureCost that
  // is not there refuses the run instead of silently dropping it.
  {
    PlanningLP plp(make_3phase_hydro_planning());
    SDDPMethod sddp(plp, phi);
    const auto refused = sddp.solve();
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code == ErrorCode::FileIOError);
  }

  // missing_cuts_file = warn: the run goes on without boundary cuts.
  const gtopt::test::LogCapture logs;
  auto planning = make_3phase_hydro_planning();
  planning.options.input_options.missing_cuts_file =
      MissingCutsFilePolicy::warn;
  const auto uncut = bwd_fallback_solve(std::move(planning), phi);

  CHECK(logs.contains("no plane hydrologies could be read"));
  REQUIRE_FALSE(uncut.empty());
  CHECK(uncut.back().lower_bound
        == doctest::Approx(baseline.back().lower_bound).epsilon(1e-6));
  CHECK(uncut.back().upper_bound
        == doctest::Approx(baseline.back().upper_bound).epsilon(1e-6));
  std::filesystem::remove_all(dir);
}
