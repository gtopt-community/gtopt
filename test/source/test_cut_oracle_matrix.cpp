// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_matrix.cpp
 * @brief     Cut-validity oracle over the SDDP cut paths (regression gate)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every case solves a small hydrothermal Planning with SDDP and audits
 * every installed cut row, every alpha floor and every reported lower
 * bound against the exact deterministic equivalent
 * (`gtopt/sddp_cut_oracle.hpp`).  A case passes when
 *
 *   * no row overestimates the true cost-to-go on the reachable states
 *     nor on the state box, and
 *   * no reported lower bound exceeds the true optimum.
 *
 * One MESSAGE line per case feeds the coverage table of the SDDP docs.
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

[[nodiscard]] SDDPOptions cut_oracle_matrix_opts(int max_iterations)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};  // plain Benders unless a case says so
  opts.enable_api = false;
  return opts;
}

/// Per-scenario constant inflow on the 2-scene / 3-phase hydro fixture.
void cut_oracle_matrix_set_inflows(Planning& planning, double q0, double q1)
{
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
}

void cut_oracle_matrix_report(const std::string& name,
                              const test::CutOracleOutcome& out)
{
  MESSAGE("ORACLE "
          << name << " | records=" << out.report.records.size()
          << " skipped=" << out.report.skipped.size() << " viol_reach="
          << out.report.violation_count(CutOracleDomain::reachable)
          << " viol_box=" << out.report.violation_count(CutOracleDomain::box)
          << " max_viol[USD]=" << out.report.max_violation()
          << " lb_excess[USD]=" << out.max_lb_excess
          << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
          << " UB[USD]=" << out.final_ub << " lps=" << out.report.lps_solved
          << " nodes=" << out.report.tree_nodes
          << " iters=" << out.iterations.size());
  for (const auto& s : out.report.skipped) {
    MESSAGE("  skipped: " << s);
  }
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE(
      "cut oracle matrix - plain Benders on the hydro fixtures")  // NOLINT
  {
    SUBCASE("3-phase hydro")
    {
      PlanningLP plp(make_3phase_hydro_planning());
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(10));
      cut_oracle_matrix_report("plain/3phase_hydro", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("5-phase reservoir")
    {
      PlanningLP plp(make_5phase_reservoir_planning());
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(12));
      cut_oracle_matrix_report("plain/5phase_reservoir", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("5-phase small reservoir")
    {
      PlanningLP plp(make_5phase_small_reservoir_planning());
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(12));
      cut_oracle_matrix_report("plain/5phase_small_reservoir", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("tight reservoir, 3 phases")
    {
      PlanningLP plp(make_tight_reservoir_3phase_planning());
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(12));
      cut_oracle_matrix_report("plain/tight_reservoir_3phase", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("12-phase yearly hydro")
    {
      PlanningLP plp(make_12phase_yearly_hydro_planning());
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(12));
      cut_oracle_matrix_report("plain/12phase_yearly", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("5-phase capacity expansion")
    {
      PlanningLP plp(make_5phase_expansion_planning());
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(12));
      cut_oracle_matrix_report("plain/5phase_expansion", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("2 scenes, heterogeneous inflows, no sharing")
    {
      auto planning = make_2scene_3phase_hydro_planning(0.7, 0.3);
      cut_oracle_matrix_set_inflows(planning, 11.0, 5.0);
      PlanningLP plp(std::move(planning));
      const auto out = test::cut_oracle_run(plp, cut_oracle_matrix_opts(10));
      cut_oracle_matrix_report("plain/2scene_hetero", out);
      test::cut_oracle_require_valid(out);
    }
  }

  TEST_CASE("cut oracle matrix - aperture expected cuts")  // NOLINT
  {
    const auto run_mode = [](const std::string& name,
                             ApertureSolveMode mode,
                             ApertureChunkMode chunk)
    {
      auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
      cut_oracle_matrix_set_inflows(planning, 11.0, 5.0);
      PlanningLP plp(std::move(planning));
      auto opts = cut_oracle_matrix_opts(10);
      opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
      opts.aperture_solve_mode = mode;
      opts.aperture_chunk_mode = chunk;
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_matrix_report("aperture/" + name, out);
      test::cut_oracle_require_valid(out);
    };
    SUBCASE("warm, per_scene")
    {
      run_mode("warm_per_scene",
               ApertureSolveMode::warm,
               ApertureChunkMode::per_scene);
    }
    SUBCASE("cold, per_aperture")
    {
      run_mode("cold_per_aperture",
               ApertureSolveMode::cold,
               ApertureChunkMode::per_aperture);
    }
    SUBCASE("reduced_cost, per_scene")
    {
      run_mode("reduced_cost",
               ApertureSolveMode::reduced_cost,
               ApertureChunkMode::per_scene);
    }
    SUBCASE("dual_shared")
    {
      run_mode("dual_shared",
               ApertureSolveMode::dual_shared,
               ApertureChunkMode::per_scene);
    }
    SUBCASE("screened")
    {
      run_mode("screened",
               ApertureSolveMode::screened,
               ApertureChunkMode::per_scene);
    }
  }

  TEST_CASE(
      "cut oracle matrix - elastic filter and feasibility cuts")  // NOLINT
  {
    struct Fixture
    {
      std::string name;
      Planning (*make)();
    };
    const std::vector<Fixture> fixtures = {
        {
            .name = "forced_infeasibility",
            .make = &make_forced_infeasibility_planning,
        },
        {
            .name = "backtracking_recovery",
            .make = &make_backtracking_recovery_planning,
        },
        {
            .name = "backtracking_2rsv",
            .make = +[] -> Planning
            { return make_backtracking_recovery_two_reservoir_planning(2.0); },
        },
        {
            .name = "tight_reservoir",
            .make = &make_tight_reservoir_3phase_planning,
        },
    };
    struct Mode
    {
      std::string name;
      ElasticFilterMode mode;
    };
    const std::vector<Mode> modes = {
        {
            .name = "single_cut",
            .mode = ElasticFilterMode::single_cut,
        },
        {
            .name = "multi_cut",
            .mode = ElasticFilterMode::multi_cut,
        },
        {
            .name = "chinneck",
            .mode = ElasticFilterMode::chinneck,
        },
        {
            .name = "state_repair",
            .mode = ElasticFilterMode::state_repair,
        },
        {
            .name = "elastic_recursive",
            .mode = ElasticFilterMode::elastic_recursive,
        },
    };
    for (const auto& fx : fixtures) {
      for (const auto& md : modes) {
        CAPTURE(fx.name);
        CAPTURE(md.name);
        PlanningLP plp(fx.make());
        auto opts = cut_oracle_matrix_opts(12);
        opts.elastic_filter_mode = md.mode;
        const auto out = test::cut_oracle_run(plp, opts);
        cut_oracle_matrix_report("elastic/" + fx.name + "/" + md.name, out);
        if (!out.solved) {
          MESSAGE("  (SDDP did not solve: no cuts to audit)");
          continue;
        }
        INFO("violations:\n" << out.report.describe_violations());
        CHECK(out.report.violation_count(CutOracleDomain::reachable) == 0);
        CHECK(out.report.violation_count(CutOracleDomain::box) == 0);
        CHECK(out.max_lb_excess <= test::cut_oracle_lb_tol(out.true_optimum));
      }
    }
  }

  TEST_CASE("cut oracle matrix - scaling and memory modes")  // NOLINT
  {
    struct Variant
    {
      std::string name;
      double scale_objective;
      LpEquilibrationMethod equilibration;
      LowMemoryMode low_memory;
      bool apertures;
    };
    const std::vector<Variant> variants = {
        {
            .name = "so1",
            .scale_objective = 1.0,
            .equilibration = LpEquilibrationMethod::none,
            .low_memory = LowMemoryMode::off,
            .apertures = false,
        },
        {
            .name = "so1000",
            .scale_objective = 1000.0,
            .equilibration = LpEquilibrationMethod::none,
            .low_memory = LowMemoryMode::off,
            .apertures = false,
        },
        {
            .name = "so1000_ruiz",
            .scale_objective = 1000.0,
            .equilibration = LpEquilibrationMethod::ruiz,
            .low_memory = LowMemoryMode::off,
            .apertures = false,
        },
        {
            .name = "so1000_rowmax",
            .scale_objective = 1000.0,
            .equilibration = LpEquilibrationMethod::row_max,
            .low_memory = LowMemoryMode::off,
            .apertures = false,
        },
        {
            .name = "so1000_ruiz_ap",
            .scale_objective = 1000.0,
            .equilibration = LpEquilibrationMethod::ruiz,
            .low_memory = LowMemoryMode::off,
            .apertures = true,
        },
        {
            .name = "so1000_compress",
            .scale_objective = 1000.0,
            .equilibration = LpEquilibrationMethod::none,
            .low_memory = LowMemoryMode::compress,
            .apertures = false,
        },
        {
            .name = "so1000_ruiz_compress_ap",
            .scale_objective = 1000.0,
            .equilibration = LpEquilibrationMethod::ruiz,
            .low_memory = LowMemoryMode::compress,
            .apertures = true,
        },
    };
    for (const auto& v : variants) {
      CAPTURE(v.name);
      auto planning = make_2scene_3phase_hydro_planning(0.6, 0.4);
      cut_oracle_matrix_set_inflows(planning, 11.0, 5.0);
      planning.options.model_options.scale_objective = v.scale_objective;
      planning.options.lp_matrix_options.equilibration_method = v.equilibration;
      PlanningLP plp(std::move(planning));
      auto opts = cut_oracle_matrix_opts(10);
      opts.low_memory_mode = v.low_memory;
      if (v.apertures) {
        opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
      }
      if (v.low_memory != LowMemoryMode::off) {
        // The cells are released (and their snapshots dropped) once the
        // solve ends: audit inside the solve, through the option.
        opts.cut_audit_oracle = CutAuditOracleMode::full;
        SDDPMethod sddp(plp, opts);
        const auto results = sddp.solve();
        REQUIRE(results.has_value());
        int checked = 0;
        int violations = 0;
        double lb_excess = 0.0;
        for (const auto& ir : *results) {
          checked += ir.cut_oracle_checked;
          violations += ir.cut_oracle_violations;
          if (std::isfinite(ir.cut_oracle_optimum)) {
            lb_excess =
                std::max(lb_excess, ir.lower_bound - ir.cut_oracle_optimum);
          }
        }
        MESSAGE("ORACLE scaling/" << v.name << " | in-solve checked=" << checked
                                  << " violations=" << violations
                                  << " lb_excess[USD]=" << lb_excess);
        CHECK(checked > 0);
        CHECK(violations == 0);
        CHECK(lb_excess <= 1.0e-3);
        continue;
      }
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_matrix_report("scaling/" + v.name, out);
      test::cut_oracle_require_valid(out);
    }
  }
}
