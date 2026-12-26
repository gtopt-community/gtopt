// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_matrix2.cpp
 * @brief     Cut-validity oracle over the secondary SDDP switches
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Second sheet of the oracle matrix (`test_cut_oracle_matrix.cpp`): the
 * switches that change HOW a cut is built or kept rather than which
 * family it belongs to — backward re-solve, aperture cut re-solve,
 * aperture chunking, basis reuse, alpha scale, variable scales, cut
 * pruning, feasibility-cut link selection, forward rollback and the
 * terminal `phi_expectation` layout.  Each case must leave every
 * installed row a valid underestimator and every lower bound at or
 * below the true optimum.
 */

#include <algorithm>
#include <filesystem>
#include <functional>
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

[[nodiscard]] SDDPOptions cut_oracle_matrix2_opts(bool apertures)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.apertures =
      apertures ? std::vector<Uid> {Uid {1}, Uid {2}} : std::vector<Uid> {};
  return opts;
}

[[nodiscard]] Planning cut_oracle_matrix2_planning()
{
  auto planning = make_2scene_3phase_hydro_planning(0.6, 0.4);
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

[[nodiscard]] std::size_t cut_oracle_matrix2_count(
    const test::CutOracleOutcome& out, CutOracleKind kind)
{
  return static_cast<std::size_t>(std::ranges::count_if(
      out.report.records,
      [kind](const CutOracleRecord& r)
      { return r.kind == kind && r.domain == CutOracleDomain::reachable; }));
}

void cut_oracle_matrix2_report(const std::string& name,
                               const test::CutOracleOutcome& out)
{
  MESSAGE("ORACLE "
          << name << " | records=" << out.report.records.size() << " opt_rows="
          << cut_oracle_matrix2_count(out, CutOracleKind::optimality)
          << " feas_rows="
          << cut_oracle_matrix2_count(out, CutOracleKind::feasibility)
          << " skipped=" << out.report.skipped.size()
          << " duplicates=" << out.report.duplicates.size() << " viol_reach="
          << out.report.violation_count(CutOracleDomain::reachable)
          << " viol_box=" << out.report.violation_count(CutOracleDomain::box)
          << " max_viol[USD]=" << out.report.max_violation()
          << " lb_excess[USD]=" << out.max_lb_excess
          << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
          << " UB[USD]=" << out.final_ub << " iters=" << out.iterations.size());
  if (out.report.violation_count() > 0) {
    MESSAGE(out.report.describe_violations(6));
  }
  for (const auto& s : out.report.skipped) {
    MESSAGE("  skipped: " << s);
  }
}

struct CutOracleMatrix2Case
{
  std::string name;
  bool apertures {false};
  std::function<void(Planning&, SDDPOptions&)> tweak {};
};

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("cut oracle matrix - how a cut is built and kept")  // NOLINT
  {
    const std::vector<CutOracleMatrix2Case> cases = {
        {
            .name = "backward_resolve_target_off",
            .apertures = false,
            .tweak = [](Planning&, SDDPOptions& o)
            { o.backward_resolve_target = false; },
        },
        {
            .name = "aperture_cut_resolve",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o)
            { o.aperture_cut_resolve = true; },
        },
        {
            .name = "aperture_chunked_k1",
            .apertures = true,
            .tweak =
                [](Planning&, SDDPOptions& o)
            {
              o.aperture_chunk_mode = ApertureChunkMode::chunked;
              o.aperture_chunk_size = 1;
            },
        },
        {
            .name = "basis_full_cross",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o)
            { o.basis_cross_mode = BasisCrossMode::full_cross; },
        },
        {
            .name = "basis_forward_to_backward",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o)
            { o.basis_cross_mode = BasisCrossMode::forward_to_backward; },
        },
        {
            .name = "aperture_seed_basis",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o)
            { o.aperture_seed_basis = true; },
        },
        {
            .name = "scale_alpha_1e3",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o) { o.scale_alpha = 1.0e3; },
        },
        {
            .name = "scale_alpha_1e-2",
            .apertures = false,
            .tweak = [](Planning&, SDDPOptions& o) { o.scale_alpha = 1.0e-2; },
        },
        {
            .name = "variable_scale_energy_10_ruiz",
            .apertures = true,
            .tweak =
                [](Planning& p, SDDPOptions&)
            {
              p.options.variable_scales.push_back({
                  .class_name = "Reservoir",
                  .variable = "energy",
                  .uid = unknown_uid,
                  .scale = 10.0,
              });
              p.options.model_options.scale_objective = 1000.0;
              p.options.lp_matrix_options.equilibration_method =
                  LpEquilibrationMethod::ruiz;
            },
        },
        {
            .name = "cut_pruning_2_per_phase",
            .apertures = false,
            .tweak =
                [](Planning&, SDDPOptions& o)
            {
              o.max_cuts_per_phase = 2;
              o.cut_prune_interval = 1;
            },
        },
        {
            .name = "cut_coeff_eps_1e-6",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o)
            { o.cut_coeff_eps = 1.0e-6; },
        },
        {
            .name = "warm_start_off",
            .apertures = true,
            .tweak = [](Planning&, SDDPOptions& o) { o.warm_start = false; },
        },
    };
    for (const auto& c : cases) {
      CAPTURE(c.name);
      auto planning = cut_oracle_matrix2_planning();
      auto opts = cut_oracle_matrix2_opts(c.apertures);
      c.tweak(planning, opts);
      PlanningLP plp(std::move(planning));
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_matrix2_report("build/" + c.name, out);
      test::cut_oracle_require_valid(out);
    }
  }

  TEST_CASE("cut oracle matrix - feasibility cut links and rollback")  // NOLINT
  {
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
    std::size_t feasibility_rows = 0;
    for (const auto& md : modes) {
      for (const auto links :
           {FeasibilityCutLinks::all, FeasibilityCutLinks::plp})
      {
        for (const bool rollback : {false, true}) {
          const std::string name = md.name
              + (links == FeasibilityCutLinks::plp ? "/links_plp"
                                                   : "/links_all")
              + (rollback ? "/rollback" : "");
          CAPTURE(name);
          PlanningLP plp(
              make_backtracking_recovery_two_reservoir_planning(2.0));
          auto opts = cut_oracle_matrix2_opts(/*apertures=*/false);
          opts.max_iterations = 8;
          opts.elastic_filter_mode = md.mode;
          opts.feasibility_cut_links = links;
          opts.forward_infeas_rollback = rollback;
          const auto out = test::cut_oracle_run(plp, opts);
          cut_oracle_matrix2_report("fcut/" + name, out);
          if (!out.solved) {
            MESSAGE("  (SDDP did not solve: no cuts to audit)");
            continue;
          }
          feasibility_rows +=
              cut_oracle_matrix2_count(out, CutOracleKind::feasibility);
          INFO("violations:\n" << out.report.describe_violations());
          CHECK(out.report.violation_count(CutOracleDomain::reachable) == 0);
          CHECK(out.report.violation_count(CutOracleDomain::box) == 0);
          CHECK(out.max_lb_excess <= test::cut_oracle_lb_tol(out.true_optimum));
        }
      }
    }
    // The fixture exists to force feasibility cuts: the audit above
    // means nothing if none was installed.
    CHECK(feasibility_rows > 0);
  }

  TEST_CASE("cut oracle matrix - terminal phi_expectation layout")  // NOLINT
  {
    const auto cuts_file =
        (test::unique_test_dir("cut_oracle_phi") / "boundary.csv").string();
    test::cut_oracle_write_boundary_cuts(
        cuts_file,
        {
            {.iteration = 1, .scene = 1, .rhs = 600.0, .rsv1 = -3.0},
            {.iteration = 1, .scene = 2, .rhs = 450.0, .rsv1 = -1.0},
        });
    for (const auto mode :
         {BoundaryCutsMode::phi_expectation, BoundaryCutsMode::noload})
    {
      CAPTURE(static_cast<int>(mode));
      PlanningLP plp(cut_oracle_matrix2_planning());
      auto opts = cut_oracle_matrix2_opts(/*apertures=*/true);
      opts.boundary_cuts_file = cuts_file;
      opts.boundary_cuts_mode = mode;
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_matrix2_report(
          "boundary/mode" + std::to_string(static_cast<int>(mode)), out);
      test::cut_oracle_require_valid(out);
    }
  }

  TEST_CASE("cut oracle matrix - multicut cuts reloaded from a file")  // NOLINT
  {
    const auto dir = test::unique_test_dir("cut_oracle_multicut_reload");
    {
      PlanningLP plp(cut_oracle_matrix2_planning());
      auto opts = cut_oracle_matrix2_opts(/*apertures=*/false);
      opts.max_iterations = 3;
      opts.cut_sharing = CutSharingMode::multicut;
      opts.cuts_output_file = (dir / "sddp_cuts.parquet").string();
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.solve().has_value());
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

    PlanningLP plp(cut_oracle_matrix2_planning());
    auto opts = cut_oracle_matrix2_opts(/*apertures=*/false);
    opts.max_iterations = 3;
    opts.cut_sharing = CutSharingMode::multicut;
    opts.cuts_input_file = latest.string();
    opts.recovery_mode = RecoveryMode::cuts;
    const auto out = test::cut_oracle_run(plp, opts);
    cut_oracle_matrix2_report("multicut/reload", out);
    test::cut_oracle_require_valid(out);
  }
}
