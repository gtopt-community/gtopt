// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_cancel.cpp
 * @brief     A stop request during the aperture backward pass is a
 *            cooperative cancel, not a solver failure
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `backward_pass` reports a stop as `ErrorCode::Cancelled`, which
 * `run_backward_pass_all_scenes` treats as a cooperative stop (cuts
 * already installed are valid).  `backward_pass_with_apertures` (the
 * default path) used to report the same stop as `ErrorCode::SolverError`,
 * so a stop was logged as a failed backward pass and flagged as a
 * feasibility issue.  Both paths must report `Cancelled`.
 */

#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/error.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SDDPOptions aperture_cancel_opts(ApertureInfeasibilityMode mode)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 2;
  opts.enable_api = false;
  // Synthetic apertures built from the two scenarios of the fixture.
  opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
  opts.aperture_infeasibility = mode;
  return opts;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP aperture backward pass reports a stop request as Cancelled")
{
  for (const auto mode : {ApertureInfeasibilityMode::feasibility_cut_reforward,
                          ApertureInfeasibilityMode::drop})
  {
    CAPTURE(static_cast<int>(mode));
    PlanningLP plp(make_2phase_2scenario_planning());
    SDDPMethod sddp(plp, aperture_cancel_opts(mode));
    REQUIRE(sddp.ensure_initialized().has_value());

    sddp.request_stop();
    const SolverOptions lp_opts {};

    const auto plain =
        sddp.backward_pass(SceneIndex {0}, lp_opts, IterationIndex {0});
    REQUIRE_FALSE(plain.has_value());
    CHECK(plain.error().code == ErrorCode::Cancelled);

    const auto via_apertures = sddp.backward_pass_with_apertures(
        SceneIndex {0}, lp_opts, IterationIndex {0});
    REQUIRE_FALSE(via_apertures.has_value());
    CHECK(via_apertures.error().code == ErrorCode::Cancelled);
  }
}
