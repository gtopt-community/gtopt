// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_persistence.cpp
 * @brief     Cut-validity oracle on shared, boundary and reloaded cuts
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Cuts that did not come out of the cell's own backward pass: cuts
 * broadcast from other scenes (`cut_sharing = multicut`), boundary cuts
 * that define the terminal future cost, and cuts reloaded from a file
 * (hot start).  Every one of them must still underestimate the true
 * cost-to-go of the cell it is installed on.
 */

#include <filesystem>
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
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] SDDPOptions cut_oracle_persist_opts(int max_iterations)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  return opts;
}

void cut_oracle_persist_set_inflows(Planning& planning, double q0, double q1)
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

void cut_oracle_persist_report(const std::string& name,
                               const test::CutOracleOutcome& out)
{
  MESSAGE("ORACLE "
          << name << " | records=" << out.report.records.size()
          << " skipped=" << out.report.skipped.size()
          << " duplicates=" << out.report.duplicates.size() << " viol_reach="
          << out.report.violation_count(CutOracleDomain::reachable)
          << " viol_box=" << out.report.violation_count(CutOracleDomain::box)
          << " max_viol[USD]=" << out.report.max_violation()
          << " lb_excess[USD]=" << out.max_lb_excess
          << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
          << " UB[USD]=" << out.final_ub << " iters=" << out.iterations.size());
  if (out.report.violation_count() > 0) {
    MESSAGE(out.report.describe_violations(8));
  }
  for (const auto& s : out.report.skipped) {
    MESSAGE("  skipped: " << s);
  }
  for (const auto& s : out.report.duplicates) {
    MESSAGE("  duplicate: " << s);
  }
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("cut oracle - multicut sharing (resampled process)")  // NOLINT
  {
    struct Variant
    {
      std::string name;
      double p0;
      double q0;
      double q1;
      bool apertures;
    };
    const std::vector<Variant> variants = {
        {
            .name = "identical_uniform",
            .p0 = 0.5,
            .q0 = 8.0,
            .q1 = 8.0,
            .apertures = false,
        },
        {
            .name = "hetero_uniform",
            .p0 = 0.5,
            .q0 = 11.0,
            .q1 = 5.0,
            .apertures = false,
        },
        {
            .name = "hetero_70_30",
            .p0 = 0.7,
            .q0 = 11.0,
            .q1 = 5.0,
            .apertures = false,
        },
        {
            .name = "hetero_70_30_apertures",
            .p0 = 0.7,
            .q0 = 11.0,
            .q1 = 5.0,
            .apertures = true,
        },
    };
    for (const auto& v : variants) {
      CAPTURE(v.name);
      auto planning = make_2scene_3phase_hydro_planning(v.p0, 1.0 - v.p0);
      cut_oracle_persist_set_inflows(planning, v.q0, v.q1);
      PlanningLP plp(std::move(planning));
      auto opts = cut_oracle_persist_opts(10);
      opts.cut_sharing = CutSharingMode::multicut;
      if (v.apertures) {
        opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
      }
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_persist_report("multicut/" + v.name, out);
      test::cut_oracle_require_valid(out);
    }
  }

  TEST_CASE(
      "cut oracle - boundary cuts are the terminal future cost")  // NOLINT
  {
    // Terminal water value: alpha_T >= 600 - 3 efin (USD), i.e. stored
    // water is worth 3 USD per unit beyond the horizon.
    const auto cuts_file =
        (test::unique_test_dir("cut_oracle_boundary") / "boundary.csv")
            .string();
    test::cut_oracle_write_boundary_cuts(
        cuts_file,
        {
            {.iteration = 1, .scene = 1, .rhs = 600.0, .rsv1 = -3.0},
            {.iteration = 2, .scene = 1, .rhs = 450.0, .rsv1 = -1.0},
        });
    for (const auto mode :
         {BoundaryCutsMode::separated, BoundaryCutsMode::combined})
    {
      CAPTURE(static_cast<int>(mode));
      PlanningLP plp(make_3phase_hydro_planning());
      auto opts = cut_oracle_persist_opts(10);
      opts.boundary_cuts_file = cuts_file;
      opts.boundary_cuts_mode = mode;
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_persist_report(
          "boundary/mode" + std::to_string(static_cast<int>(mode)), out);
      test::cut_oracle_require_valid(out);
    }
  }

  TEST_CASE("cut oracle - hot start: reloaded cuts stay valid")  // NOLINT
  {
    const auto dir = test::unique_test_dir("cut_oracle_hot_start");
    {
      PlanningLP plp(make_3phase_hydro_planning());
      auto opts = cut_oracle_persist_opts(3);
      opts.cuts_output_file = (dir / "sddp_cuts.parquet").string();
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.solve().has_value());
      REQUIRE(sddp.num_stored_cuts() > 0);
    }
    std::filesystem::path latest;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
      const auto name = entry.path().filename().string();
      if (name.starts_with("sddp_cuts_") && name.ends_with(".parquet")
          && (latest.empty() || name > latest.filename().string()))
      {
        latest = entry.path();
      }
    }
    REQUIRE_FALSE(latest.empty());

    PlanningLP plp(make_3phase_hydro_planning());
    auto opts = cut_oracle_persist_opts(3);
    opts.cuts_input_file = latest.string();
    opts.recovery_mode = RecoveryMode::cuts;
    const auto out = test::cut_oracle_run(plp, opts);
    cut_oracle_persist_report("hot_start/reload", out);
    test::cut_oracle_require_valid(out);
    CHECK(out.report.duplicates.empty());
  }
}
