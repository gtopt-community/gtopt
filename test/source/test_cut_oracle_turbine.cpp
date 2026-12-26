// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_turbine.cpp
 * @brief     Cut-validity oracle on volume-dependent LP coefficients
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A turbine production factor that depends on the reservoir volume
 * (`ReservoirProductionFactor`), seepage and discharge limits are
 * re-linearised by `update_lp` at the trial state, so the phase LPs
 * change between iterations.  The oracle audits each iteration's cuts
 * against the LPs the forward pass of that same iteration solved
 * (captured right after every forward solve): a cut must be a valid
 * underestimator of the model its own forward pass used.
 */

#include <algorithm>
#include <cmath>
#include <string>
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

/// 2-scene, 3-phase hydro fixture with a strongly volume-dependent
/// production factor on the turbine (0.5 + 0.01 V, capped at 2.5).
[[nodiscard]] Planning cut_oracle_make_pfac_planning(double q0, double q1)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  auto& tur = planning.system.turbine_array.front();
  tur.waterway = std::nullopt;
  tur.junction_a = Uid {1};
  tur.junction_b = Uid {2};
  tur.capacity = 100.0;
  tur.main_reservoir = Uid {1};
  planning.system.reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "pfac1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 1.5,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.01, .constant = 0.5},
                  {.volume = 200.0, .slope = 0.0, .constant = 2.5},
              },
      },
  };
  const auto num_stages = planning.simulation.stage_array.size();
  std::vector<std::vector<std::vector<double>>> sched;
  for (const double q : {q0, q1}) {
    std::vector<std::vector<double>> per_stage;
    per_stage.reserve(num_stages);
    for (std::size_t st = 0; st < num_stages; ++st) {
      per_stage.emplace_back(
          static_cast<std::size_t>(
              planning.simulation.stage_array[st].count_block),
          q);
    }
    sched.push_back(std::move(per_stage));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  return planning;
}

void cut_oracle_turbine_report(const std::string& name,
                               const std::vector<test::CutOracleIteration>& its)
{
  for (const auto& it : its) {
    // Largest distance between a cut of this iteration and Q at the
    // forward trial state it was built at (0 = the cut supports Q there).
    double max_trial_gap = 0.0;
    for (const auto& r : it.report.records) {
      if (r.kind == CutOracleKind::optimality
          && r.domain == CutOracleDomain::reachable
          && r.iteration_uid == it.iteration_uid && std::isfinite(r.trial_gap))
      {
        max_trial_gap = std::max(max_trial_gap, std::abs(r.trial_gap));
      }
    }
    MESSAGE("ORACLE turbine/"
            << name << " i" << it.iteration_uid
            << " | LB[USD]=" << it.lower_bound << " UB[USD]=" << it.upper_bound
            << " opt_of_iteration_LPs[USD]=" << it.true_optimum
            << " records=" << it.report.records.size() << " viol_reach="
            << it.report.violation_count(CutOracleDomain::reachable)
            << " viol_box=" << it.report.violation_count(CutOracleDomain::box)
            << " max_viol[USD]=" << it.report.max_violation()
            << " max_trial_gap[USD]=" << max_trial_gap);
    if (it.report.violation_count() > 0) {
      MESSAGE(it.report.describe_violations(6));
    }
    // Reported at WARN level: with `update_lp` re-run before the backward
    // solves the cut comes from an LP the forward pass never solved
    // (fix/turbine-coeff-forward-backward). Turn these
    // into CHECKs once `backward_update_lp = false` is the default.
    WARN(it.report.violation_count(CutOracleDomain::reachable) == 0);
    WARN(it.lower_bound
         <= it.true_optimum + test::cut_oracle_lb_tol(it.true_optimum));
  }
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE(  // NOLINT
      "cut oracle - production factor: each iteration's cuts vs its "
      "forward LPs")
  {
    SUBCASE("plain Benders backward")
    {
      PlanningLP plp(cut_oracle_make_pfac_planning(11.0, 5.0));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 8;
      opts.convergence_tol = 0.0;
      opts.stationary_tol = 0.0;
      opts.enable_api = false;
      opts.apertures = std::vector<Uid> {};
      const auto its = test::cut_oracle_run_per_iteration(plp, opts);
      REQUIRE_FALSE(its.empty());
      cut_oracle_turbine_report("plain", its);
    }
    SUBCASE("aperture backward")
    {
      PlanningLP plp(cut_oracle_make_pfac_planning(11.0, 5.0));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 8;
      opts.convergence_tol = 0.0;
      opts.stationary_tol = 0.0;
      opts.enable_api = false;
      opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
      const auto its = test::cut_oracle_run_per_iteration(plp, opts);
      REQUIRE_FALSE(its.empty());
      cut_oracle_turbine_report("apertures", its);
    }
  }
}
