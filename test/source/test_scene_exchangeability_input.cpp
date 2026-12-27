// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_scene_exchangeability_input.cpp
 * @brief     SDDP scene exchangeability decided from the input data
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One case per kind of difference the input check must see: a scenario-indexed
 * value of phase >= 1 that no aperture overwrites (inline and file-backed), a
 * phase without effective apertures (list / weights), a dependent-hydrology
 * (deshielo) stage, in-scene probabilities, per-scene boundary cuts, a
 * user-constraint scenario domain, a declared group the data contradict, and
 * identical scenes (one group).  Then the SDDP side: the groups written to
 * `Scene.exchange_group` drive one_phi / exchangeable.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/scene_exchangeability_input.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "cut_oracle_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// 3 phases x 1 stage x 1 block, 3 scenes of one scenario each; one
/// reservoir fed by `inflow` (levels per scenario), a hydro and a thermal
/// unit.  With apertures every phase draws the three inflows.
[[nodiscard]] Planning exch_input_planning(
    bool with_apertures, const std::array<double, 3>& levels = {0.0, 3.0, 10.0})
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
        .probability_factor = 1.0 / 3.0,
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
        .name = "s" + std::to_string(a + 1),
        .active = {},
        .first_scenario = static_cast<Size>(a),
        .count_scenario = 1,
    });
  }

  using Vec = std::vector<double>;
  System system = {
      .name = "exch_input",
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
  options.method = MethodType::sddp;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.sddp_options.cut_sharing_mode = CutSharingMode::one_phi;
  if (!with_apertures) {
    options.sddp_options.apertures = Array<Uid> {};
  }

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

[[nodiscard]] std::string exch_input_reasons(const SceneExchangeInput& ex)
{
  std::string out;
  for (const auto& r : ex.reasons) {
    out += r + "\n";
  }
  return out;
}

[[nodiscard]] bool exch_input_any_contains(const std::vector<std::string>& v,
                                           std::string_view needle)
{
  return std::ranges::any_of(
      v, [&](const std::string& s) { return s.contains(needle); });
}

}  // namespace

TEST_SUITE("sddp_validity")
{
  TEST_CASE("exchangeability input - group helpers")  // NOLINT
  {
    CHECK(normalize_exchange_groups(std::vector<int> {7, 7, 3, 7, 9})
          == std::vector<int> {0, 0, 1, 0, 2});
    CHECK(intersect_exchange_groups(std::vector<int> {0, 0, 0, 1},
                                    std::vector<int> {0, 1, 0, 1})
          == std::vector<int> {0, 1, 0, 2});
    CHECK(normalize_exchange_groups(std::vector<int> {}).empty());
  }

  TEST_CASE("exchangeability input - identical futures: one group")  // NOLINT
  {
    // Different inflows, but every phase >= 1 draws the common apertures:
    // the phase-0 inflow is the only scene difference, and it is not part
    // of the future.
    const auto planning = exch_input_planning(/*with_apertures=*/true);
    const auto ex = compute_scene_exchange_groups(planning);
    INFO(exch_input_reasons(ex));
    CHECK(ex.num_groups() == 1);
    CHECK(ex.group == std::vector<int> {0, 0, 0});
    CHECK(ex.reasons.empty());
    CHECK(ex.dependent_phases.empty());
  }

  TEST_CASE(  // NOLINT
      "exchangeability input - inflow of phase >= 1 not overwritten")
  {
    SUBCASE("no apertures: every scene its own group")
    {
      const auto planning = exch_input_planning(/*with_apertures=*/false);
      const auto ex = compute_scene_exchange_groups(planning);
      CHECK(ex.num_groups() == 3);
      REQUIRE(ex.reasons.size() == 2);
      CHECK(ex.reasons[0].find("Flow 'inflow' (uid 1).discharge")
            != std::string::npos);
      CHECK(ex.reasons[0].find("phases 2-3") != std::string::npos);
      CHECK(ex.reasons[0].find("scene 2 vs scene 1") != std::string::npos);
    }
    SUBCASE("no aperture_array and no list: no apertures either")
    {
      // The SDDP builds one aperture per scenario only for an explicit list.
      auto planning = exch_input_planning(/*with_apertures=*/false);
      planning.options.sddp_options.apertures.reset();
      CHECK(compute_scene_exchange_groups(planning).num_groups() == 3);
      planning.options.sddp_options.apertures = Array<Uid> {
          Uid {1},
          Uid {2},
          Uid {3},
      };
      CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);
    }

    SUBCASE("no apertures, scenes 1 and 2 on the same path")
    {
      const auto planning =
          exch_input_planning(/*with_apertures=*/false, {3.0, 3.0, 10.0});
      const auto ex = compute_scene_exchange_groups(planning);
      CHECK(ex.group == std::vector<int> {0, 0, 1});
    }
    SUBCASE("a scenario-indexed cost differs in phase 2 (not an aperture)")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      // [scenario][stage][block]: scenario 3 pays more in stage 2.
      planning.system.generator_array[1].gcost =
          std::vector<std::vector<std::vector<double>>> {
              {{1.0}, {2.0}, {3.0}},
              {{1.0}, {2.0}, {3.0}},
              {{1.0}, {2.5}, {3.0}},
          };
      const auto ex = compute_scene_exchange_groups(planning);
      CHECK(ex.group == std::vector<int> {0, 0, 1});
      REQUIRE(ex.reasons.size() == 1);
      CHECK(ex.reasons[0].find("Generator 'g_thermal' (uid 2).gcost")
            != std::string::npos);
      CHECK(ex.reasons[0].find("phase 2 stage 2") != std::string::npos);
    }
    SUBCASE("the same cost difference only in phase 1 (index 0) is ignored")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.system.generator_array[1].gcost =
          std::vector<std::vector<std::vector<double>>> {
              {{1.0}, {2.0}, {3.0}},
              {{1.5}, {2.0}, {3.0}},
              {{9.0}, {2.0}, {3.0}},
          };
      CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);
    }
  }

  TEST_CASE(  // NOLINT
      "exchangeability input - phase without effective apertures")
  {
    SUBCASE("phase 3 lists an aperture that does not exist")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.simulation.phase_array[2].apertures = {Uid {99}};
      const auto ex = compute_scene_exchange_groups(planning);
      CHECK(ex.num_groups() == 3);
      REQUIRE_FALSE(ex.reasons.empty());
      CHECK(ex.reasons[0].find("phase 3") != std::string::npos);
    }
    SUBCASE("phase 3 gives every listed aperture weight 0")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.simulation.phase_array[2].apertures = {
          Uid {1},
          Uid {2},
      };
      planning.simulation.phase_array[2].aperture_probabilities = {
          0.0,
          0.0,
      };
      CHECK(compute_scene_exchange_groups(planning).num_groups() == 3);
    }
    SUBCASE("per-phase lists and weights are common to every scene")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.simulation.phase_array[1].apertures = {
          Uid {3},
          Uid {1},
      };
      planning.simulation.phase_array[1].aperture_probabilities = {
          0.75,
          0.25,
      };
      CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);
    }
  }

  TEST_CASE(  // NOLINT
      "exchangeability input - deshielo (dependent hydrology) phases")
  {
    SUBCASE("hydro_dependent phase: each scene keeps its inflow")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.simulation.phase_array[1].hydro_dependent = true;
      const auto ex = compute_scene_exchange_groups(planning);
      CHECK(ex.dependent_phases == std::vector<Uid> {Uid {2}});
      CHECK(ex.num_groups() == 3);
      REQUIRE_FALSE(ex.reasons.empty());
      CHECK(ex.reasons[0].find("deshielo") != std::string::npos);
      CHECK(ex.reasons[0].find("phase 2") != std::string::npos);

      ValidationResult result;
      planning.options.sddp_options.cut_sharing_mode =
          CutSharingMode::exchangeable;
      CHECK(check_scene_exchangeability_input(result, planning) == 3);
      CHECK(result.ok());
      CHECK(exch_input_any_contains(result.warnings, "deshielo"));
      CHECK(exch_input_any_contains(result.warnings, "phases 2"));
    }
    SUBCASE("an independent_hydrology flow is still re-drawn")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.simulation.phase_array[1].hydro_dependent = true;
      planning.system.flow_array[0].independent_hydrology = true;
      CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);
    }
    SUBCASE("dependent_hydrology_mode = off ignores the flag")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.simulation.stage_array[1].dependent_hydrology = true;
      planning.options.sddp_options.dependent_hydrology_mode = "off";
      const auto ex = compute_scene_exchange_groups(planning);
      CHECK(ex.dependent_phases.empty());
      CHECK(ex.num_groups() == 1);
    }
  }

  TEST_CASE("exchangeability input - in-scene probabilities")  // NOLINT
  {
    // Two scenes of two scenarios each, same data: the in-scene ratios
    // decide.
    auto planning = exch_input_planning(/*with_apertures=*/true);
    auto& sim = planning.simulation;
    sim.scenario_array.push_back({
        .uid = Uid {4},
        .probability_factor = 1.0 / 3.0,
    });
    auto& flow_discharge = planning.system.flow_array[0].discharge;
    REQUIRE(flow_discharge.has_value());
    auto grid = std::get<std::vector<std::vector<std::vector<double>>>>(
        flow_discharge.value_or(STBRealFieldSched {}));
    grid.push_back({{1.0}, {1.0}, {1.0}});
    flow_discharge = std::move(grid);
    sim.scene_array = {
        {
            .uid = Uid {1},
            .name = {},
            .active = {},
            .first_scenario = 0,
            .count_scenario = 2,
        },
        {
            .uid = Uid {2},
            .name = {},
            .active = {},
            .first_scenario = 2,
            .count_scenario = 2,
        },
    };
    CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);
    sim.scenario_array[3].probability_factor = 0.1;
    const auto ex = compute_scene_exchange_groups(planning);
    CHECK(ex.num_groups() == 2);
    REQUIRE_FALSE(ex.reasons.empty());
    CHECK(ex.reasons[0].find("in-scene probability") != std::string::npos);
  }

  TEST_CASE(
      "exchangeability input - user constraint scenario domain")  // NOLINT
  {
    auto planning = exch_input_planning(/*with_apertures=*/true);
    planning.system.user_constraint_array.push_back({
        .uid = Uid {1},
        .name = "cap_dry",
        .expression = R"(generator("g_thermal").generation <= 90, )"
                      R"(for(scenario in {1}))",
    });
    const auto ex = compute_scene_exchange_groups(planning);
    CHECK(ex.group == std::vector<int> {0, 1, 1});
    REQUIRE_FALSE(ex.reasons.empty());
    CHECK(ex.reasons[0].find("UserConstraint 'cap_dry'") != std::string::npos);
  }

  TEST_CASE("exchangeability input - file-backed inflow")  // NOLINT
  {
    const auto dir = gtopt::test::unique_test_dir("exch_input_file");
    std::filesystem::create_directories(dir / "Flow");
    CsvRows rows({
        {"scenario", CsvRows::Kind::integer},
        {"stage", CsvRows::Kind::integer},
        {"block", CsvRows::Kind::integer},
        {"uid", CsvRows::Kind::integer},
        {"value", CsvRows::Kind::real},
    });
    for (int s = 1; s <= 3; ++s) {
      for (int t = 1; t <= 3; ++t) {
        // Scenario 3 differs in stage 3 only.
        const double v = (s == 3 && t == 3) ? 8.0 : 4.0;
        rows.integer(s).integer(t).integer(t).integer(1).real(v);
      }
    }
    REQUIRE(rows.write(dir / "Flow" / "discharge.csv").has_value());

    auto planning = exch_input_planning(/*with_apertures=*/false);
    planning.options.input_directory = dir.string();
    planning.options.input_format = DataFormat::csv;
    planning.system.flow_array[0].discharge = FileSched {"discharge"};
    const auto ex = compute_scene_exchange_groups(planning);
    CHECK(ex.tables_read == 1);
    CHECK(ex.group == std::vector<int> {0, 0, 1});
    REQUIRE(ex.reasons.size() == 1);
    CHECK(ex.reasons[0].find("file Flow/discharge") != std::string::npos);
    CHECK(ex.reasons[0].find("phase 3 stage 3 block 3") != std::string::npos);
    CHECK(ex.reasons[0].find("8 vs 4") != std::string::npos);

    SceneExchangeInputOptions no_files;
    no_files.read_files = false;
    CHECK(compute_scene_exchange_groups(planning, no_files).num_groups() == 1);
    std::filesystem::remove_all(dir);
  }

  TEST_CASE("exchangeability input - per-scene boundary cuts")  // NOLINT
  {
    const auto dir = gtopt::test::unique_test_dir("exch_input_cuts");
    std::filesystem::create_directories(dir);
    const auto write_cuts = [&](double scene3_rhs)
    {
      CsvRows rows({
          {"name", CsvRows::Kind::text},
          {"iteration", CsvRows::Kind::integer},
          {"scene", CsvRows::Kind::integer},
          {"rhs", CsvRows::Kind::real},
          {"rsv", CsvRows::Kind::real},
      });
      for (int s = 1; s <= 3; ++s) {
        rows.text(std::format("c{}", s))
            .integer(1)
            .integer(s)
            .real(s == 3 ? scene3_rhs : 100.0)
            .real(-2.0);
      }
      REQUIRE(rows.write(dir / "boundary_cuts.csv").has_value());
    };
    auto planning = exch_input_planning(/*with_apertures=*/true);
    planning.options.input_directory = dir.string();
    planning.system.future_cost_array.push_back({
        .uid = Uid {1},
        .name = "fcf",
        .cuts_file = "boundary_cuts.csv",
    });

    write_cuts(100.0);
    CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);

    write_cuts(250.0);
    const auto ex = compute_scene_exchange_groups(planning);
    CHECK(ex.group == std::vector<int> {0, 0, 1});
    REQUIRE(ex.reasons.size() == 1);
    CHECK(ex.reasons[0].find("FutureCost 'fcf' per-scene boundary cuts")
          != std::string::npos);

    // Broadcast cuts are common to every scene.
    planning.system.future_cost_array[0].mode = BoundaryCutsMode::combined;
    CHECK(compute_scene_exchange_groups(planning).num_groups() == 1);
    std::filesystem::remove_all(dir);
  }

  TEST_CASE("exchangeability input - validation entry point")  // NOLINT
  {
    SUBCASE("one_phi on different futures: warning naming the field")
    {
      // The user's choice (PLP-like): a warning, never a refusal.
      auto planning = exch_input_planning(/*with_apertures=*/false);
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 3);
      CHECK(result.ok());
      CHECK(result.errors.empty());
      CHECK(exch_input_any_contains(result.warnings, "one_phi"));
      CHECK(exch_input_any_contains(result.warnings, "Flow 'inflow'"));
      CHECK(exch_input_any_contains(result.warnings, "phases 2-3"));
      CHECK(exch_input_any_contains(result.warnings,
                                    "an approximation (PLP-like)"));
      CHECK(planning.options.sddp_options.cut_sharing_mode
            == CutSharingMode::one_phi);
    }
    SUBCASE("exchangeable: groups written to Scene.exchange_group")
    {
      auto planning =
          exch_input_planning(/*with_apertures=*/false, {3.0, 3.0, 10.0});
      planning.options.sddp_options.cut_sharing_mode =
          CutSharingMode::exchangeable;
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 2);
      CHECK(result.ok());
      const auto& scenes = planning.simulation.scene_array;
      CHECK(scenes[0].exchange_group.value_or(-1) == 0);
      CHECK(scenes[1].exchange_group.value_or(-1) == 0);
      CHECK(scenes[2].exchange_group.value_or(-1) == 1);
    }
    SUBCASE("one_phi on identical futures: one group, no error")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 1);
      CHECK(result.ok());
      CHECK(result.warnings.empty());
    }
    SUBCASE("a declared group contradicted by the data: error")
    {
      auto planning =
          exch_input_planning(/*with_apertures=*/false, {3.0, 3.0, 10.0});
      planning.options.sddp_options.cut_sharing_mode =
          CutSharingMode::exchangeable;
      for (auto& scene : planning.simulation.scene_array) {
        scene.exchange_group = 5;  // all declared exchangeable
      }
      ValidationResult result;
      static_cast<void>(check_scene_exchangeability_input(result, planning));
      REQUIRE_FALSE(result.ok());
      CHECK(exch_input_any_contains(result.errors, "Scene.exchange_group"));
      CHECK(exch_input_any_contains(result.errors, "scenes 1 and 3"));
      CHECK(exch_input_any_contains(result.errors, "Flow 'inflow'"));
    }
    SUBCASE("a declared group finer than the data: kept")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.options.sddp_options.cut_sharing_mode =
          CutSharingMode::exchangeable;
      planning.simulation.scene_array[0].exchange_group = 1;
      planning.simulation.scene_array[1].exchange_group = 2;
      planning.simulation.scene_array[2].exchange_group = 1;
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 2);
      CHECK(result.ok());
    }
    SUBCASE("exchangeability_check = full: the input check does not run")
    {
      auto planning = exch_input_planning(/*with_apertures=*/false);
      planning.options.sddp_options.exchangeability_check =
          ExchangeabilityCheck::full;
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 0);
      CHECK(result.ok());
    }
    SUBCASE("monolithic: nothing to check")
    {
      auto planning = exch_input_planning(/*with_apertures=*/false);
      planning.options.method = MethodType::monolithic;
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 0);
    }
  }

  TEST_CASE(  // NOLINT
      "exchangeability input - state-dependent coefficients (#1006)")
  {
    // Identical futures from the input (common apertures): one group.  A
    // volume-dependent curve is re-linearised by update_lp at each scene's
    // own trial state, so the scenes' LPs still drift apart during the
    // run (CL-BO: one_phi accepted, 1 428 of 20 283 shared cuts invalid).
    const auto with_pf = [](Planning& planning)
    {
      ReservoirProductionFactor pf;
      pf.uid = Uid {1};
      pf.name = "rpf";
      pf.turbine = Uid {1};
      pf.reservoir = Uid {1};
      pf.segments = {
          {
              .volume = 5.0,
              .slope = 0.05,
              .constant = 1.0,
          },
      };
      planning.system.reservoir_production_factor_array.push_back(
          std::move(pf));
    };
    const auto with_ddl = [](Planning& planning, std::size_t segments)
    {
      ReservoirDischargeLimit ddl;
      ddl.uid = Uid {1};
      ddl.name = "ddl";
      ddl.waterway = Uid {1};
      ddl.reservoir = Uid {1};
      for (std::size_t k = 0; k < segments; ++k) {
        ddl.segments.push_back({
            .volume = 5.0 * static_cast<double>(k),
            .slope = 1.0,
            .intercept = 10.0,
        });
      }
      planning.system.reservoir_discharge_limit_array.push_back(std::move(ddl));
    };

    SUBCASE("one_phi with a volume-dependent production factor: warning")
    {
      // Not refused (#1006 owner decision): the shared cuts are an
      // approximation, as in PLP; the input groups stay those of the data.
      auto planning = exch_input_planning(/*with_apertures=*/true);
      with_pf(planning);
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 1);
      CHECK(result.ok());
      CHECK(result.errors.empty());
      CHECK(exch_input_any_contains(result.warnings, "one_phi"));
      CHECK(exch_input_any_contains(result.warnings,
                                    "ReservoirProductionFactor 'rpf'"));
      CHECK(exch_input_any_contains(result.warnings, "#1006"));
      CHECK(exch_input_any_contains(result.warnings,
                                    "an approximation (PLP-like)"));
      for (const auto& scene : planning.simulation.scene_array) {
        CHECK(scene.exchange_group.value_or(-1) == 0);
      }
    }
    SUBCASE("one_phi with a multi-segment discharge limit: warning")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      with_ddl(planning, 2);
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 1);
      CHECK(result.ok());
      CHECK(exch_input_any_contains(result.warnings,
                                    "ReservoirDischargeLimit 'ddl'"));
      CHECK(exch_input_any_contains(result.warnings, "one_phi is kept"));
    }
    SUBCASE("production_factor_mode = fixed: nothing is re-linearised")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      with_pf(planning);
      planning.options.model_options.production_factor_mode = "fixed";
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 1);
      CHECK(result.ok());
    }
    SUBCASE("exchangeable: one group per scene, with a warning")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      planning.options.sddp_options.cut_sharing_mode =
          CutSharingMode::exchangeable;
      with_ddl(planning, 2);
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 3);
      CHECK(result.ok());
      CHECK(exch_input_any_contains(result.warnings,
                                    "ReservoirDischargeLimit 'ddl'"));
      const auto& scenes = planning.simulation.scene_array;
      CHECK(scenes[0].exchange_group.value_or(-1) == 0);
      CHECK(scenes[1].exchange_group.value_or(-1) == 1);
      CHECK(scenes[2].exchange_group.value_or(-1) == 2);
    }
    SUBCASE("a single-segment discharge limit is not state-dependent")
    {
      auto planning = exch_input_planning(/*with_apertures=*/true);
      with_ddl(planning, 1);
      ValidationResult result;
      CHECK(check_scene_exchangeability_input(result, planning) == 1);
      CHECK(result.ok());
    }
  }

  TEST_CASE("exchangeability input - SDDP uses Scene.exchange_group")  // NOLINT
  {
    SUBCASE("one_phi with two input groups: warning, cuts shared by all")
    {
      // The user's choice: one_phi is not refused, it warns and shares
      // every cut across ALL scenes (an approximation, PLP-like).
      auto planning =
          exch_input_planning(/*with_apertures=*/true, {3.0, 3.0, 10.0});
      planning.simulation.scene_array[0].exchange_group = 0;
      planning.simulation.scene_array[1].exchange_group = 0;
      planning.simulation.scene_array[2].exchange_group = 1;
      PlanningLP plp(std::move(planning));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 3;
      opts.enable_api = false;
      opts.cut_sharing = CutSharingMode::one_phi;
      {
        const test::LogCapture logs(std::size_t {1} << 16U,
                                    spdlog::level::warn);
        SDDPMethod sddp(plp, opts);
        REQUIRE(sddp.ensure_initialized().has_value());
        CHECK(
            logs.contains("cut_sharing_mode = one_phi: the input "
                          "exchangeability check puts the scenes in 2 "
                          "exchange groups (group of each scene: 0 0 1"));
        CHECK(logs.contains("Continuing with one_phi as requested"));
        CHECK(logs.contains("an approximation (PLP-like)"));
      }
      const auto out = test::cut_oracle_run(plp, opts);
      REQUIRE(out.solved);
      // Cuts were copied across the two input groups: scene 3 (group 1)
      // received cuts of scenes 1-2 (group 0) and vice versa.
      const auto shared_on = [&](int scene_uid)
      {
        return std::ranges::count_if(out.report.records,
                                     [scene_uid](const CutOracleRecord& r)
                                     {
                                       return r.origin == "Sddp:share_cut"
                                           && r.scene_uid
                                           == make_uid<Scene>(scene_uid);
                                     });
      };
      CHECK(shared_on(1) > 0);
      CHECK(shared_on(3) > 0);
    }
    SUBCASE("exchangeable on the input groups: the cuts stay valid")
    {
      auto planning =
          exch_input_planning(/*with_apertures=*/false, {3.0, 3.0, 10.0});
      ValidationResult result;
      planning.options.sddp_options.cut_sharing_mode =
          CutSharingMode::exchangeable;
      REQUIRE(check_scene_exchangeability_input(result, planning) == 2);
      PlanningLP plp(std::move(planning));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 8;
      opts.convergence_tol = 1.0e-7;
      opts.stationary_tol = 0.0;
      opts.enable_api = false;
      opts.apertures = std::vector<Uid> {};
      opts.cut_sharing = CutSharingMode::exchangeable;
      const auto out = test::cut_oracle_run(plp, opts);
      test::cut_oracle_require_valid(out);
      const auto shared =
          std::ranges::count_if(out.report.records,
                                [](const CutOracleRecord& r)
                                { return r.origin == "Sddp:share_cut"; });
      CHECK(shared > 0);
    }
  }
}
