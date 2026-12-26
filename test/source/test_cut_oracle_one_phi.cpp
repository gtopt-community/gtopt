// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_oracle_one_phi.cpp
 * @brief     `cut_sharing = one_phi` (PLP "one phi") under the oracle
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * PLP's one-phi mode (`PLP_ONEPHI_MODE`, `plp-agrespd.f`) keeps a single
 * future-cost variable per stage LP and installs every simulation's cut
 * in every simulation's LP.  In gtopt terms: one alpha per scene, and
 * each scene's cut is broadcast to the other scenes, rescaled by the
 * probability ratio.
 *
 * It is valid exactly when the scenes share the same future — the same
 * backward apertures and stage data from the next phase on.  The oracle
 * confirms it on the stagewise-independent hydro-thermal example and
 * measures the violation when the scenes follow different sample paths.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "cut_oracle_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// SDDP.jl hydro-thermal example (see test_cut_oracle_hydro_thermal.cpp)
/// with three forward scenes — dry, mid, wet — of the given
/// probabilities and, optionally, the three inflows as backward
/// apertures of every phase.
[[nodiscard]] Planning cut_oracle_one_phi_planning(
    const std::array<double, 3>& probs,
    bool with_apertures,
    const std::array<double, 3>& levels = {0.0, 3.0, 10.0})
{
  Simulation simulation;
  for (int t = 0; t < 3; ++t) {
    simulation.block_array.push_back({
        .uid = Uid {t + 1},
        .duration = 1.0,
    });
    simulation.stage_array.push_back({
        .uid = Uid {t + 1},
        .first_block = static_cast<Size>(t),
        .count_block = 1,
    });
    simulation.phase_array.push_back({
        .uid = Uid {t + 1},
        .first_stage = static_cast<Size>(t),
        .count_stage = 1,
    });
  }
  std::vector<std::vector<std::vector<double>>> discharge;
  for (std::size_t a = 0; a < 3; ++a) {
    const auto uid = Uid {static_cast<int>(a) + 1};
    simulation.scenario_array.push_back({
        .uid = uid,
        .probability_factor = probs[a],
    });
    discharge.push_back({{levels[a]}, {levels[a]}, {levels[a]}});
    if (with_apertures) {
      simulation.aperture_array.push_back({
          .uid = uid,
          .source_scenario = uid,
          .probability_factor = 1.0 / 3.0,
      });
    }
    simulation.scene_array.push_back({
        .uid = uid,
        .name = "path" + std::to_string(a),
        .active = {},
        .first_scenario = static_cast<Size>(a),
        .count_scenario = 1,
    });
  }

  using Vec = std::vector<double>;
  System system = {
      .name = "cut_oracle_one_phi",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d",
                  .bus = Uid {1},
                  .capacity = 7.5,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g_hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 50.0,
              },
              {
                  .uid = Uid {2},
                  .name = "g_thermal",
                  .bus = Uid {1},
                  .gcost = std::vector<Vec> {{1.0}, {2.0}, {3.0}},
                  .capacity = 100.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_top",
              },
              {
                  .uid = Uid {2},
                  .name = "j_mid",
                  .drain = true,
              },
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_turb",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 50.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_spill",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 10000.0,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .direction = 1,
                  .junction = Uid {1},
                  .discharge = std::move(discharge),
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv",
                  .junction = Uid {1},
                  .capacity = 15.0,
                  .emin = 5.0,
                  .emax = 15.0,
                  .eini = 10.0,
                  .flow_conversion_rate = 1.0,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "t",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

[[nodiscard]] SDDPOptions cut_oracle_one_phi_opts(CutSharingMode mode,
                                                  bool with_apertures)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 25;
  opts.convergence_tol = 1.0e-7;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.apertures =
      with_apertures ? std::optional<std::vector<Uid>> {} : std::vector<Uid> {};
  opts.cut_sharing = mode;
  return opts;
}

void cut_oracle_one_phi_report(const std::string& name,
                               const test::CutOracleOutcome& out)
{
  MESSAGE("ORACLE one_phi/"
          << name << " | records=" << out.report.records.size()
          << " viol_reach="
          << out.report.violation_count(CutOracleDomain::reachable)
          << " viol_box=" << out.report.violation_count(CutOracleDomain::box)
          << " max_viol[USD]=" << out.report.max_violation()
          << " lb_excess[USD]=" << out.max_lb_excess
          << " opt[USD]=" << out.true_optimum << " LB[USD]=" << out.final_lb
          << " UB[USD]=" << out.final_ub << " iters=" << out.iterations.size());
  std::string lbs;
  for (const auto& ir : out.iterations) {
    lbs += std::to_string(ir.lower_bound) + " ";
  }
  MESSAGE("  LB trajectory [USD]: " << lbs);
  if (out.report.violation_count() > 0) {
    MESSAGE(out.report.describe_violations(6));
  }
  for (const auto& s : out.report.skipped) {
    MESSAGE("  skipped: " << s);
  }
}

/// Iterations until the lower bound is within 1e-6 (relative) of the
/// true optimum; the run length when it never gets there.
[[nodiscard]] std::size_t cut_oracle_one_phi_iters_to_optimum(
    const test::CutOracleOutcome& out)
{
  for (std::size_t i = 0; i < out.iterations.size(); ++i) {
    if (out.iterations[i].lower_bound
        >= out.true_optimum - (1.0e-6 * (1.0 + std::abs(out.true_optimum))))
    {
      return i + 1;
    }
  }
  return out.iterations.size();
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("one_phi - scene exchangeability check")  // NOLINT
  {
    SUBCASE("common apertures: the scenes share the same future")
    {
      PlanningLP plp(cut_oracle_one_phi_planning({0.5, 0.3, 0.2},
                                                 /*with_apertures=*/true));
      const auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                                /*with_apertures=*/true);
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());
      const auto ex = SddpCutOracle::check_scene_exchangeability(plp, opts);
      INFO("first difference: "
           << (ex.differences.empty() ? "" : ex.differences.front()));
      CHECK(ex.exchangeable);
      CHECK(ex.matrix_checked);
    }
    SUBCASE("no apertures, different inflows: different futures")
    {
      PlanningLP plp(cut_oracle_one_phi_planning({0.5, 0.3, 0.2},
                                                 /*with_apertures=*/false));
      const auto opts = cut_oracle_one_phi_opts(CutSharingMode::none,
                                                /*with_apertures=*/false);
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());
      const auto ex = SddpCutOracle::check_scene_exchangeability(plp, opts);
      CHECK_FALSE(ex.exchangeable);
      REQUIRE_FALSE(ex.differences.empty());
      MESSAGE("difference: " << ex.differences.front());
    }
    SUBCASE("one_phi without apertures is refused")
    {
      PlanningLP plp(cut_oracle_one_phi_planning({0.5, 0.3, 0.2},
                                                 /*with_apertures=*/false));
      SDDPMethod sddp(plp,
                      cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                              /*with_apertures=*/false));
      const auto results = sddp.solve();
      REQUIRE_FALSE(results.has_value());
      CHECK(results.error().message.find("one_phi") != std::string::npos);
    }
  }

  TEST_CASE("one_phi - valid and faster on exchangeable scenes")  // NOLINT
  {
    for (const auto& probs : {std::array<double, 3> {1.0 / 3, 1.0 / 3, 1.0 / 3},
                              std::array<double, 3> {0.5, 0.3, 0.2}})
    {
      CAPTURE(probs[0]);
      const std::string tag = probs[0] > 0.4 ? "p50_30_20" : "uniform";

      PlanningLP plp_none(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
      const auto none = test::cut_oracle_run(
          plp_none,
          cut_oracle_one_phi_opts(CutSharingMode::none,
                                  /*with_apertures=*/true));
      cut_oracle_one_phi_report("none/" + tag, none);
      test::cut_oracle_require_valid(none);

      PlanningLP plp_one(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
      const auto one = test::cut_oracle_run(
          plp_one,
          cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                  /*with_apertures=*/true));
      cut_oracle_one_phi_report("one_phi/" + tag, one);
      test::cut_oracle_require_valid(one);

      // PLP's standard sharing (one column per source scene, averaged in
      // the objective) = `multicut`.
      PlanningLP plp_multi(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
      const auto multi = test::cut_oracle_run(
          plp_multi,
          cut_oracle_one_phi_opts(CutSharingMode::multicut,
                                  /*with_apertures=*/true));
      cut_oracle_one_phi_report("multicut/" + tag, multi);
      test::cut_oracle_require_valid(multi);
      MESSAGE("ORACLE one_phi/"
              << tag << ": iterations to the optimum: multicut="
              << cut_oracle_one_phi_iters_to_optimum(multi)
              << " (optimum[USD]=" << multi.true_optimum << ")");

      // Same model, same tree: the same optimum, and one_phi reaches it
      // in no more iterations than the unshared cuts.
      CHECK(one.true_optimum == doctest::Approx(none.true_optimum));
      const auto it_none = cut_oracle_one_phi_iters_to_optimum(none);
      const auto it_one = cut_oracle_one_phi_iters_to_optimum(one);
      MESSAGE("ORACLE one_phi/" << tag << ": iterations to the optimum: none="
                                << it_none << " one_phi=" << it_one);
      CHECK(it_one <= it_none);
      CHECK(one.final_lb == doctest::Approx(one.true_optimum).epsilon(1e-5));
    }
  }

  TEST_CASE(  // NOLINT
      "one_phi - unexchangeable scenes: no LP check, cuts shared by all")
  {
    // Common apertures, but a thermal cost of phase 3 that differs for
    // scene 3 (scenario data no aperture overwrites): the scenes do not
    // share the same future.  one_phi is the user's choice (PLP-like):
    // the costly LP comparison never runs under one_phi (a requested
    // `full` / `sample` / `both` is ignored with a WARNING), nothing is
    // refused, and every cut is shared across ALL scenes.
    const auto make_planning = []
    {
      auto planning = cut_oracle_one_phi_planning({0.4, 0.3, 0.3},
                                                  /*with_apertures=*/true);
      using Vec = std::vector<double>;
      planning.system.generator_array[1].gcost =
          TBSTBRealFieldSched {std::vector<std::vector<Vec>> {
              {{1.0}, {2.0}, {3.0}},
              {{1.0}, {2.0}, {3.0}},
              {{1.0}, {2.0}, {9.0}},
          }};
      return planning;
    };
    auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                        /*with_apertures=*/true);
    opts.max_iterations = 4;
    {
      // The futures do differ (the comparator, called directly).
      PlanningLP plp(make_planning());
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());
      const auto ex = SddpCutOracle::check_scene_exchangeability(plp, opts);
      CHECK_FALSE(ex.exchangeable);
    }
    for (const auto check : {ExchangeabilityCheck::input,
                             ExchangeabilityCheck::full,
                             ExchangeabilityCheck::sample,
                             ExchangeabilityCheck::both})
    {
      CAPTURE(enum_name(check));
      opts.exchangeability_check = check;
      PlanningLP plp(make_planning());
      const test::LogCapture logs;
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());
      // No LP comparison under one_phi.
      CHECK_FALSE(logs.contains("exchangeability LP check"));
      CHECK(logs.contains("ignored: the LP comparison of the scenes is not "
                          "run under one_phi")
            == (check != ExchangeabilityCheck::input));
    }
    opts.exchangeability_check = ExchangeabilityCheck::full;
    PlanningLP plp(make_planning());
    const auto out = test::cut_oracle_run(plp, opts);
    REQUIRE(out.solved);
    // Scene 3 (the odd one) received the cuts of scenes 1-2, and they its.
    for (const int uid : {1, 2, 3}) {
      CAPTURE(uid);
      CHECK(std::ranges::count_if(out.report.records,
                                  [uid](const CutOracleRecord& r)
                                  {
                                    return r.origin == "Sddp:share_cut"
                                        && r.scene_uid == make_uid<Scene>(uid);
                                  })
            > 0);
    }
  }

  TEST_CASE("one_phi - invalid on different sample paths (measured)")  // NOLINT
  {
    // No apertures: each scene's future is its own inflow path.  Forcing
    // one_phi past the start-up check installs cuts of the dry path on
    // the wet scenes: they overestimate the wet scenes' cost-to-go.
    PlanningLP plp(cut_oracle_one_phi_planning({1.0 / 3, 1.0 / 3, 1.0 / 3},
                                               /*with_apertures=*/false));
    auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                        /*with_apertures=*/false);
    opts.one_phi_allow_unexchangeable = true;
    opts.max_iterations = 8;
    const auto out = test::cut_oracle_run(plp, opts);
    cut_oracle_one_phi_report("forced_on_different_paths", out);
    REQUIRE(out.solved);
    CHECK(out.report.violation_count(CutOracleDomain::reachable) > 0);
    CHECK(out.report.max_violation() > 1.0);
    // The inflated cuts push the lower bound above the true optimum.
    CHECK(out.max_lb_excess > 1.0e-3);
  }

  TEST_CASE("exchangeable - shares inside proven groups only")  // NOLINT
  {
    SUBCASE("different sample paths: no sharing, cuts stay valid")
    {
      // The case where a forced one_phi overestimates (see above).
      PlanningLP plp(cut_oracle_one_phi_planning({1.0 / 3, 1.0 / 3, 1.0 / 3},
                                                 /*with_apertures=*/false));
      auto opts = cut_oracle_one_phi_opts(CutSharingMode::exchangeable,
                                          /*with_apertures=*/false);
      opts.max_iterations = 8;
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_one_phi_report("exchangeable/different_paths", out);
      test::cut_oracle_require_valid(out);
    }
    SUBCASE("two scenes on the same path, one apart: groups {0,1} {2}")
    {
      const std::array<double, 3> probs {0.3, 0.3, 0.4};
      const std::array<double, 3> levels {3.0, 3.0, 10.0};
      {
        PlanningLP plp(cut_oracle_one_phi_planning(
            probs, /*with_apertures=*/false, levels));
        const auto opts = cut_oracle_one_phi_opts(CutSharingMode::exchangeable,
                                                  /*with_apertures=*/false);
        SDDPMethod sddp(plp, opts);
        REQUIRE(sddp.ensure_initialized().has_value());
        const auto ex = SddpCutOracle::check_scene_exchangeability(plp, opts);
        CHECK_FALSE(ex.exchangeable);
        REQUIRE(ex.group.size() == 3);
        CHECK(ex.group[0] == ex.group[1]);
        CHECK(ex.group[2] != ex.group[0]);
      }
      PlanningLP plp(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/false, levels));
      auto opts = cut_oracle_one_phi_opts(CutSharingMode::exchangeable,
                                          /*with_apertures=*/false);
      opts.max_iterations = 8;
      const auto out = test::cut_oracle_run(plp, opts);
      cut_oracle_one_phi_report("exchangeable/two_groups", out);
      test::cut_oracle_require_valid(out);
      // Shared copies were installed (scene 1 holds scene 2's cuts).
      const auto shared =
          std::ranges::count_if(out.report.records,
                                [](const CutOracleRecord& r)
                                { return r.origin == "Sddp:share_cut"; });
      CHECK(shared > 0);
    }
    SUBCASE("common apertures: one group, same result as one_phi")
    {
      const std::array<double, 3> probs {0.5, 0.3, 0.2};
      PlanningLP plp(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
      const auto out = test::cut_oracle_run(
          plp,
          cut_oracle_one_phi_opts(CutSharingMode::exchangeable,
                                  /*with_apertures=*/true));
      cut_oracle_one_phi_report("exchangeable/one_group", out);
      test::cut_oracle_require_valid(out);
      CHECK(out.final_lb == doctest::Approx(out.true_optimum).epsilon(1e-5));
    }
  }

  TEST_CASE("one_phi - cuts reloaded from a file stay valid")  // NOLINT
  {
    const std::array<double, 3> probs {0.5, 0.3, 0.2};
    const auto dir = test::unique_test_dir("cut_oracle_one_phi_reload");
    {
      PlanningLP plp(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
      auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                          /*with_apertures=*/true);
      opts.max_iterations = 3;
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
    PlanningLP plp(cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
    auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                        /*with_apertures=*/true);
    opts.max_iterations = 2;
    opts.cuts_input_file = latest.string();
    opts.recovery_mode = RecoveryMode::cuts;
    const auto out = test::cut_oracle_run(plp, opts);
    cut_oracle_one_phi_report("one_phi/reload", out);
    MESSAGE("  duplicates after reload: " << out.report.duplicates.size());
    test::cut_oracle_require_valid(out);
  }

  TEST_CASE("cut_sharing_sync = lagged - valid, reproducible")  // NOLINT
  {
    const std::array<double, 3> probs {0.5, 0.3, 0.2};
    const auto run = [&](CutSharingMode mode, CutSharingSync sync)
    {
      PlanningLP plp(
          cut_oracle_one_phi_planning(probs, /*with_apertures=*/true));
      auto opts = cut_oracle_one_phi_opts(mode, /*with_apertures=*/true);
      opts.cut_sharing_sync = sync;
      return test::cut_oracle_run(plp, opts);
    };
    const auto barrier = run(CutSharingMode::one_phi, CutSharingSync::barrier);
    const auto lagged = run(CutSharingMode::one_phi, CutSharingSync::lagged);
    const auto again = run(CutSharingMode::one_phi, CutSharingSync::lagged);
    cut_oracle_one_phi_report("sync/barrier", barrier);
    cut_oracle_one_phi_report("sync/lagged", lagged);
    test::cut_oracle_require_valid(barrier);
    test::cut_oracle_require_valid(lagged);
    MESSAGE("ORACLE one_phi/sync: iterations to the optimum: barrier="
            << cut_oracle_one_phi_iters_to_optimum(barrier)
            << " lagged=" << cut_oracle_one_phi_iters_to_optimum(lagged));
    CHECK(lagged.final_lb
          == doctest::Approx(lagged.true_optimum).epsilon(1e-5));

    // Reproducible: two lagged runs give the same bounds, bit for bit.
    REQUIRE(again.iterations.size() == lagged.iterations.size());
    for (std::size_t k = 0; k < lagged.iterations.size(); ++k) {
      CAPTURE(k);
      CHECK(again.iterations[k].lower_bound
            == lagged.iterations[k].lower_bound);
      CHECK(again.iterations[k].upper_bound
            == lagged.iterations[k].upper_bound);
    }

    // Grouped sharing takes the same path.
    const auto grouped =
        run(CutSharingMode::exchangeable, CutSharingSync::lagged);
    cut_oracle_one_phi_report("sync/lagged_exchangeable", grouped);
    test::cut_oracle_require_valid(grouped);
  }
}

namespace
{

/// Solver reads (cache misses) summed over every (scene, phase) LP.
[[nodiscard]] std::size_t one_phi_solver_matrix_reads(PlanningLP& plp)
{
  std::size_t n = 0;
  const auto& sim = plp.simulation();
  for (Index s = 0; s < sim.scene_count(); ++s) {
    for (Index p = 0; p < sim.phase_count(); ++p) {
      const auto& li =
          plp.system(SceneIndex {s}, PhaseIndex {p}).linear_interface();
      n += li.backend_coeff_reads() + li.backend_row_reads();
    }
  }
  return n;
}

void one_phi_check_same(const SceneExchangeability& a,
                        const SceneExchangeability& b)
{
  CHECK(a.exchangeable == b.exchangeable);
  CHECK(a.matrix_checked == b.matrix_checked);
  CHECK(a.group == b.group);
  CHECK(a.differences == b.differences);
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE(  // NOLINT
      "exchangeability check - model data, parallel, sampled, stoppable")
  {
    struct Fixture
    {
      std::string name;
      std::array<double, 3> levels;
      bool apertures;
      CutSharingMode mode;
      bool exchangeable;
    };
    const std::vector<Fixture> fixtures {
        {
            .name = "common apertures",
            .levels = {0.0, 3.0, 10.0},
            .apertures = true,
            .mode = CutSharingMode::one_phi,
            .exchangeable = true,
        },
        {
            .name = "no apertures, different inflows",
            .levels = {0.0, 3.0, 10.0},
            .apertures = false,
            .mode = CutSharingMode::none,
            .exchangeable = false,
        },
        {
            .name = "no apertures, two scenes on one path",
            .levels = {3.0, 3.0, 10.0},
            .apertures = false,
            .mode = CutSharingMode::exchangeable,
            .exchangeable = false,
        },
    };
    for (const auto& fx : fixtures) {
      CAPTURE(fx.name);
      PlanningLP plp(cut_oracle_one_phi_planning(
          {0.3, 0.3, 0.4}, fx.apertures, fx.levels));
      const auto opts = cut_oracle_one_phi_opts(fx.mode, fx.apertures);
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());

      // Regression guard: the check reads no coefficient from the
      // solver (the 2026-12 Colombia case spent 6 h in CPXgetcoef).
      const auto reads_before = one_phi_solver_matrix_reads(plp);
      ExchangeabilityCheckOptions serial;
      const auto ex =
          SddpCutOracle::check_scene_exchangeability(plp, opts, serial);
      CHECK(one_phi_solver_matrix_reads(plp) == reads_before);
      CHECK(ex.exchangeable == fx.exchangeable);
      CHECK_FALSE(ex.stopped);
      CHECK(ex.comparisons > 0);
      if (!fx.exchangeable) {
        CHECK_FALSE(ex.differences.empty());
      }

      // The legacy entry point is the same check.
      one_phi_check_same(SddpCutOracle::check_scene_exchangeability(plp, opts),
                         ex);

      // Parallel phases: the same verdict, groups and difference lines.
      ExchangeabilityCheckOptions parallel;
      parallel.pool_cpu_factor = 1.0;
      one_phi_check_same(
          SddpCutOracle::check_scene_exchangeability(plp, opts, parallel), ex);

      // Sampled apertures: the same verdict on these fixtures (three
      // apertures: a sample of three is all of them).
      ExchangeabilityCheckOptions sampled;
      sampled.mode = ExchangeabilityCheck::sample;
      one_phi_check_same(
          SddpCutOracle::check_scene_exchangeability(plp, opts, sampled), ex);
      sampled.sample_apertures = 1;
      const auto one_ap =
          SddpCutOracle::check_scene_exchangeability(plp, opts, sampled);
      CHECK(one_ap.comparisons <= ex.comparisons);

      // A stop request ends the check early.
      ExchangeabilityCheckOptions stopping;
      int polls = 0;
      stopping.stop_requested = [&polls] { return ++polls > 1; };
      const auto stopped =
          SddpCutOracle::check_scene_exchangeability(plp, opts, stopping);
      CHECK(stopped.stopped);
      CHECK(polls > 1);
      ExchangeabilityCheckOptions stop_now;
      stop_now.pool_cpu_factor = 1.0;
      stop_now.stop_requested = [] { return true; };
      const auto stopped_par =
          SddpCutOracle::check_scene_exchangeability(plp, opts, stop_now);
      CHECK(stopped_par.stopped);
      CHECK(stopped_par.comparisons == 0);
    }
  }

  TEST_CASE("exchangeability check - option off")  // NOLINT
  {
    SUBCASE("one_phi with the check off runs, with a warning")
    {
      PlanningLP plp(cut_oracle_one_phi_planning({0.5, 0.3, 0.2},
                                                 /*with_apertures=*/true));
      auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                          /*with_apertures=*/true);
      opts.exchangeability_check = ExchangeabilityCheck::off;
      SDDPMethod sddp(plp, opts);
      CHECK(sddp.ensure_initialized().has_value());
    }
    SUBCASE("exchangeable refuses the check off (it needs the groups)")
    {
      PlanningLP plp(cut_oracle_one_phi_planning({0.5, 0.3, 0.2},
                                                 /*with_apertures=*/false));
      auto opts = cut_oracle_one_phi_opts(CutSharingMode::exchangeable,
                                          /*with_apertures=*/false);
      opts.exchangeability_check = ExchangeabilityCheck::off;
      SDDPMethod sddp(plp, opts);
      const auto init = sddp.ensure_initialized();
      REQUIRE_FALSE(init.has_value());
      CHECK(init.error().code == ErrorCode::InvalidInput);
      CHECK(init.error().message.find("exchangeability_check")
            != std::string::npos);
    }
  }

  TEST_CASE(  // NOLINT
      "exchangeability check - compressed cells stay released")
  {
    // low_memory = compress: the check reads the compressed snapshot
    // gtopt holds, so no released cell gets a solver backend back.
    for (const bool apertures : {true, false}) {
      CAPTURE(apertures);
      auto planning = cut_oracle_one_phi_planning({0.3, 0.3, 0.4}, apertures);
      planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
      PlanningLP plp(std::move(planning));
      const auto mode =
          apertures ? CutSharingMode::one_phi : CutSharingMode::none;
      const auto opts = cut_oracle_one_phi_opts(mode, apertures);
      SDDPMethod sddp(plp, opts);
      REQUIRE(sddp.ensure_initialized().has_value());

      const auto& sim = plp.simulation();
      std::vector<std::pair<Index, Index>> released;
      for (Index s = 0; s < sim.scene_count(); ++s) {
        for (Index p = 0; p < sim.phase_count(); ++p) {
          auto& sys = plp.system(SceneIndex {s}, PhaseIndex {p});
          sys.set_low_memory(LowMemoryMode::compress, CompressionCodec::zstd);
          sys.release_backend();
          if (sys.linear_interface().is_backend_released()) {
            released.emplace_back(s, p);
          }
        }
      }
      REQUIRE_FALSE(released.empty());
      for (const auto& [s, p] : released) {
        const auto& li =
            plp.system(SceneIndex {s}, PhaseIndex {p}).linear_interface();
        CAPTURE(s);
        CAPTURE(p);
        CAPTURE(li.matrix_cache_authoritative());
        CAPTURE(li.model_view_authoritative());
        CAPTURE(li.get_numrows());
        CAPTURE(li.get_numcols());
        CHECK(li.model_view(0).has_value());
      }
      const auto reads_before = one_phi_solver_matrix_reads(plp);
      const auto ex = SddpCutOracle::check_scene_exchangeability(
          plp, opts, ExchangeabilityCheckOptions {});
      CHECK(ex.exchangeable == apertures);
      CHECK(ex.comparisons > 0);
      CHECK(one_phi_solver_matrix_reads(plp) == reads_before);
      for (const auto& [s, p] : released) {
        CHECK(plp.system(SceneIndex {s}, PhaseIndex {p})
                  .linear_interface()
                  .is_backend_released());
      }
    }
  }

  TEST_CASE("matrix cache agrees with the solver after cuts")  // NOLINT
  {
    PlanningLP plp(cut_oracle_one_phi_planning({0.5, 0.3, 0.2},
                                               /*with_apertures=*/true));
    auto opts = cut_oracle_one_phi_opts(CutSharingMode::one_phi,
                                        /*with_apertures=*/true);
    opts.max_iterations = 3;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    const auto& sim = plp.simulation();
    for (Index s = 0; s < sim.scene_count(); ++s) {
      for (Index p = 0; p < sim.phase_count(); ++p) {
        CAPTURE(s);
        CAPTURE(p);
        auto& sys = plp.system(SceneIndex {s}, PhaseIndex {p});
        sys.ensure_lp_built();
        const auto& li = sys.linear_interface();
        const auto nrows = li.get_numrows();
        const auto from_model = li.get_rows_raw(0, nrows);
        // A native clone holds no snapshot: every row from the solver.
        const auto clone = li.clone();
        const auto from_solver = clone.get_rows_raw(0, nrows);
        CHECK(from_solver.cached_rows == 0);
        CHECK(from_model.cached_rows + from_model.solver_rows
              == static_cast<std::size_t>(nrows));
        CHECK(li.matrix_cache_authoritative());
        CHECK(from_model.cached_rows > 0);
        REQUIRE(from_model.beg == from_solver.beg);
        CHECK(from_model.ind == from_solver.ind);
        REQUIRE(from_model.val.size() == from_solver.val.size());
        for (std::size_t k = 0; k < from_model.val.size(); ++k) {
          CHECK(from_model.val[k] == doctest::Approx(from_solver.val[k]));
        }
      }
    }
  }
}
