// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_cascade.cpp
 * @brief     Cut-validity oracle inside the cascade (inherited cuts)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A cascade level starts from the cuts of the previous level.  With
 * `cut_audit_oracle = full` every level's solver audits the rows it
 * holds — inherited ones included, on the first iteration of the level —
 * against the deterministic equivalent of THAT level's LPs.
 */

#include <cmath>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] Planning cut_oracle_cascade_planning()
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  std::vector<std::vector<std::vector<double>>> sched;
  for (const double q : {11.0, 5.0}) {
    std::vector<std::vector<double>> per_stage;
    for (const auto& stage : planning.simulation.stage_array) {
      per_stage.emplace_back(static_cast<std::size_t>(stage.count_block), q);
    }
    sched.push_back(std::move(per_stage));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  return planning;
}

struct CutOracleCascadeTotals
{
  int checked {0};
  int violations {0};
  int duplicates {0};
  double max_violation {0.0};  ///< USD
  double max_lb_excess {0.0};  ///< USD
};

[[nodiscard]] CutOracleCascadeTotals cut_oracle_cascade_totals(
    const std::vector<SDDPIterationResult>& results)
{
  CutOracleCascadeTotals t;
  for (const auto& ir : results) {
    t.checked += ir.cut_oracle_checked;
    t.violations += ir.cut_oracle_violations;
    t.duplicates += ir.cut_oracle_duplicates;
    t.max_violation = std::max(t.max_violation, ir.cut_oracle_max_violation);
    if (std::isfinite(ir.cut_oracle_optimum)) {
      t.max_lb_excess =
          std::max(t.max_lb_excess, ir.lower_bound - ir.cut_oracle_optimum);
    }
  }
  return t;
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("cut oracle - cascade: inherited cuts stay valid")  // NOLINT
  {
    for (const bool apertures : {false, true}) {
      CAPTURE(apertures);
      PlanningLP planning_lp(cut_oracle_cascade_planning());

      SDDPOptions base = gtopt::test::engine_sddp_options();
      base.max_iterations = 12;
      base.convergence_tol = 1e-6;
      base.enable_api = false;
      base.apertures = std::vector<Uid> {};
      base.cut_audit_oracle = CutAuditOracleMode::full;

      const Array<Uid> level_apertures =
          apertures ? Array<Uid> {Uid {1}, Uid {2}} : Array<Uid> {};
      CascadeOptions cascade;
      cascade.level_array = {
          CascadeLevel {
              .name = OptName {"level0"},
              .model_options =
                  ModelOptions {
                      .use_single_bus = OptBool {true},
                  },
              .sddp_options =
                  CascadeLevelMethod {
                      .max_iterations = OptInt {4},
                      .apertures = level_apertures,
                  },
          },
          CascadeLevel {
              .name = OptName {"level1_inherits"},
              .model_options =
                  ModelOptions {
                      .use_single_bus = OptBool {true},
                  },
              .sddp_options =
                  CascadeLevelMethod {
                      .max_iterations = OptInt {6},
                      .apertures = level_apertures,
                  },
              .transition =
                  CascadeTransition {
                      .inherit_optimality_cuts = OptInt {-1},
                  },
          },
      };

      CascadePlanningMethod solver(std::move(base), std::move(cascade));
      const SolverOptions lp_opts;
      auto result = solver.solve(planning_lp, lp_opts);
      REQUIRE(result.has_value());
      REQUIRE(solver.level_stats().size() == 2);

      const auto t = cut_oracle_cascade_totals(solver.all_results());
      MESSAGE("ORACLE cascade/inherit"
              << std::string {apertures ? "_apertures" : ""}
              << " | checked=" << t.checked << " violations=" << t.violations
              << " duplicates=" << t.duplicates << " max_viol[USD]="
              << t.max_violation << " lb_excess[USD]=" << t.max_lb_excess);
      CHECK(t.checked > 0);
      CHECK(t.violations == 0);
      CHECK(t.duplicates == 0);
      CHECK(t.max_lb_excess <= 1.0e-3);
    }
  }
}
