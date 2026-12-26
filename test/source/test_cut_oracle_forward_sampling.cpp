// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_forward_sampling.cpp
 * @brief     Cut-validity oracle over forward_sampling_mode × cut_sharing
 * @date      2026-12-16
 *
 * The class of test that would have caught the 1.4.0 `resampled` bug (the
 * drawn realization's cut installed on the driver's own column, #1113):
 * every installed cut row, every α floor and every lower bound is checked
 * against the exact deterministic equivalent of the model
 * (`SddpCutOracle`, which reads the phase LPs and stitches its own tree —
 * it shares no code with the cut builders, the cut routing or the forward
 * re-draw), for each forward sampling mode (persistent, resampled,
 * apertures) and each cut-sharing mode (none, exchangeable, one_phi,
 * multicut).
 *
 * Fixtures (2 scenes, 3 phases, one reservoir):
 *  * `none` / `multicut`: WET / DRY scenes in every phase, so a drawn
 *    realization changes the data the cut is built from;
 *  * `exchangeable` / `one_phi`: the scenes differ in phase 0 only — the
 *    regime where sharing one α is valid (identical futures; `one_phi`
 *    refuses anything else at start-up).
 */

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "cut_oracle_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Per-scenario inflow: scenario 0 is WET (`wet`), scenario 1 DRY (`dry`)
/// in phase 0; from phase 1 on both carry `later_wet` / `later_dry`.
[[nodiscard]] Planning cofs_planning(double later_wet, double later_dry)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  constexpr std::size_t phases = 3;
  constexpr std::size_t blocks = 4;
  std::vector<std::vector<std::vector<double>>> sched;
  for (const auto& [first, later] :
       {std::pair {11.0, later_wet}, std::pair {5.0, later_dry}})
  {
    std::vector<std::vector<double>> per_stage;
    per_stage.reserve(phases);
    for (std::size_t st = 0; st < phases; ++st) {
      per_stage.emplace_back(blocks, st == 0 ? first : later);
    }
    sched.push_back(std::move(per_stage));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  return planning;
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  // 24 SDDP solves of 8 iterations: the `heavy` tier (and out of the
  // build without GTOPT_BUILD_HEAVY_UNIT_TESTS).
  TEST_CASE(  // NOLINT
      "cut oracle - every forward sampling mode × cut sharing mode installs "
      "only valid cuts"
      * doctest::test_suite("heavy"))
  {
    const std::vector<ForwardSamplingMode> samplings = {
        ForwardSamplingMode::persistent,
        ForwardSamplingMode::resampled,
        ForwardSamplingMode::apertures,
    };
    const std::vector<CutSharingMode> sharings = {
        CutSharingMode::none,
        CutSharingMode::exchangeable,
        CutSharingMode::one_phi,
        CutSharingMode::multicut,
    };
    for (const auto sampling : samplings) {
      for (const auto sharing : sharings) {
        for (const bool resolve_target : {true, false}) {
          CAPTURE(enum_name(sampling));
          CAPTURE(enum_name(sharing));
          CAPTURE(resolve_target);
          const bool shared_future = sharing == CutSharingMode::exchangeable
              || sharing == CutSharingMode::one_phi;
          PlanningLP plp(shared_future ? cofs_planning(8.0, 8.0)
                                       : cofs_planning(11.0, 5.0));
          SDDPOptions opts = gtopt::test::engine_sddp_options();
          opts.max_iterations = 8;
          opts.convergence_tol = 1.0e-9;
          opts.stationary_tol = 0.0;
          opts.enable_api = false;
          opts.cut_sharing = sharing;
          opts.forward_sampling = sampling;
          opts.backward_resolve_target = resolve_target;
          // The aperture backward pass (one synthetic aperture per
          // scenario) is needed by the `apertures` draw and by `one_phi`
          // (refused at start-up without backward apertures: a scene's
          // own-path cuts are not valid on the other scenes' α).  The
          // others audit plain Benders cuts, where the routing of #1113
          // lives.
          const bool backward_apertures =
              sampling == ForwardSamplingMode::apertures
              || sharing == CutSharingMode::one_phi;
          opts.apertures = backward_apertures
              ? std::vector<Uid> {Uid {1}, Uid {2}}
              : std::vector<Uid> {};
          const auto out = test::cut_oracle_run(plp, opts);
          MESSAGE("ORACLE fs/"
                  << enum_name(sampling) << "/" << enum_name(sharing)
                  << std::string {resolve_target ? "" : "/no_resolve"}
                  << " | records=" << out.report.records.size()
                  << " viol_reach="
                  << out.report.violation_count(CutOracleDomain::reachable)
                  << " viol_box="
                  << out.report.violation_count(CutOracleDomain::box)
                  << " lb_excess=" << out.max_lb_excess
                  << " opt=" << out.true_optimum << " LB=" << out.final_lb);
          for (const auto& s : out.report.skipped) {
            MESSAGE("  skipped: " << s);
          }
          test::cut_oracle_require_valid(out);
        }
      }
    }
  }
}
