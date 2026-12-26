// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_recover_hotstart.cpp
 * @brief     Cascade restart: `--recover` reaches the cascade, and a
 *            resumed / hot-started level installs every cut once
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * the config-file layer (always attached, empty without a
 * `.gtopt.conf`) ran the `--recover` gate of `apply_cli_options` and
 * wrote `recovery_mode = none` into the planning; the real `--recover`
 * then kept that `none`, so a cascade restarted every level cold.
 *
 * a resumed level reinstalled the inherited cuts its own
 * checkpoint already held, and the directory hot start installed the
 * combined file and the per-scene files (same cuts) both: "Duplicate LP
 * row metadata" and a partial second copy of the cuts.
 *
 * `simulation_mode` cleared the cut output path the
 * directory hot start reads from, so `--hot-start` loaded no cut.
 *
 * `simulation_mode` per cascade level.
 *
 * a restart on a finished cascade skipped every level,
 * even the last one whose max_iterations / simulation_mode changed: no
 * simulation, no output.
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/std_compat.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool recover_hs_highs_available()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("highs");
}

[[nodiscard]] auto recover_hs_planning() -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  if (recover_hs_highs_available()) {
    planning.options.lp_matrix_options.solver_name = "highs";
  }
  return planning;
}

/// Two levels: L0 single bus, L1 (last, own LP) inheriting L0's cuts.
[[nodiscard]] auto recover_hs_cascade() -> CascadeOptions
{
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"coarse"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {3},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {1e-6},
              },
      },
      CascadeLevel {
          .name = OptName {"fine"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {false},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {3},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {1e-6},
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };
  return cascade;
}

[[nodiscard]] auto recover_hs_base_opts(const std::string& cuts_file,
                                        RecoveryMode recovery,
                                        HotStartMode hot) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.min_iterations = 1;
  opts.convergence_tol = 1e-6;
  opts.apertures = std::vector<Uid> {};
  opts.cuts_output_file = cuts_file;
  opts.recovery_mode = recovery;
  opts.cut_recovery_mode = hot;
  opts.save_per_iteration = true;
  return opts;
}

/// Row count of every (scene, phase) cell of the LP a cascade hands back.
[[nodiscard]] auto recover_hs_cell_rows(const PlanningLP& plp)
    -> std::map<std::pair<std::size_t, std::size_t>, Index>
{
  const auto* lp =
      plp.output_delegate() != nullptr ? plp.output_delegate() : &plp;
  std::map<std::pair<std::size_t, std::size_t>, Index> rows;
  for (const auto& [si, scene_systems] :
       gtopt::compat::enumerate(lp->systems()))
  {
    for (const auto& [pi, sys] : gtopt::compat::enumerate(scene_systems)) {
      rows[{static_cast<std::size_t>(si), static_cast<std::size_t>(pi)}] =
          sys.linear_interface().get_numrows();
    }
  }
  return rows;
}

[[nodiscard]] int recover_hs_count(const gtopt::test::LogCapture& logs,
                                   std::string_view needle)
{
  int n = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains(needle)) {
      ++n;
    }
  }
  return n;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Cascade recover - --recover survives the empty config-file layer")
{
  //. `configure_planning` applies the config-file layer
  // first (always present; empty without a .gtopt.conf), then the CLI.
  SUBCASE("--recover with no JSON recovery_mode resolves to the default")
  {
    Planning planning;
    apply_config_file_defaults(planning, MainOptions {});
    MainOptions cli;
    cli.recover = true;
    apply_cli_options(planning, cli);
    CHECK(
        planning.options.sddp_options.recovery_mode.value_or(RecoveryMode::full)
        == RecoveryMode::full);
    const PlanningOptionsLP resolved(planning.options);
    CHECK(resolved.sddp_recovery_mode_enum() == RecoveryMode::full);
  }

  SUBCASE("--recover keeps a JSON recovery_mode")
  {
    Planning planning;
    planning.options.sddp_options.recovery_mode = RecoveryMode::cuts;
    apply_config_file_defaults(planning, MainOptions {});
    MainOptions cli;
    cli.recover = true;
    apply_cli_options(planning, cli);
    CHECK(
        planning.options.sddp_options.recovery_mode.value_or(RecoveryMode::none)
        == RecoveryMode::cuts);
  }

  SUBCASE("no --recover still forces recovery off")
  {
    Planning planning;
    planning.options.sddp_options.recovery_mode = RecoveryMode::full;
    apply_config_file_defaults(planning, MainOptions {});
    apply_cli_options(planning, MainOptions {});
    CHECK(
        planning.options.sddp_options.recovery_mode.value_or(RecoveryMode::full)
        == RecoveryMode::none);
  }

  SUBCASE("the config layer alone does not touch recovery_mode")
  {
    Planning planning;
    apply_config_file_defaults(planning, MainOptions {});
    CHECK_FALSE(planning.options.sddp_options.recovery_mode.has_value());
  }
}

TEST_CASE(  // NOLINT
    "Cascade recover - resumed level installs its inherited cuts once")
{
  //, resumed level. Run 1 completes both levels; the last
  // level is then demoted to in_progress (an interrupted run).  The
  // --recover run skips L0, resumes L1 from its checkpoint (which holds
  // L1's own AND its inherited cuts) and must not reinstall the
  // inherited ones from L0's cut file.
  const auto dir = gtopt::test::unique_test_dir("cascade_recover_resume");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  const auto progress_path = dir / "cascade_progress.json";

  std::map<std::pair<std::size_t, std::size_t>, Index> rows_full;
  {
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod first(
        recover_hs_base_opts(cuts_file, RecoveryMode::none, HotStartMode::none),
        recover_hs_cascade());
    REQUIRE(first.solve(plp, SolverOptions {}).has_value());
    REQUIRE(first.level_stats().size() == 2);
    rows_full = recover_hs_cell_rows(plp);
  }
  REQUIRE_FALSE(rows_full.empty());

  {
    auto checkpoint = load_cascade_progress(progress_path);
    REQUIRE(checkpoint.has_value());
    REQUIRE(checkpoint->levels.size() == 2);
    checkpoint->levels[1].status = CascadeLevelStatus::in_progress;
    REQUIRE(save_cascade_progress(*checkpoint, progress_path).has_value());
  }

  const gtopt::test::LogCapture logs(8192);
  PlanningLP plp(recover_hs_planning());
  CascadePlanningMethod resumed(
      recover_hs_base_opts(cuts_file, RecoveryMode::full, HotStartMode::none),
      recover_hs_cascade());
  REQUIRE(resumed.solve(plp, SolverOptions {}).has_value());

  // L0 skipped, L1 resumed from its checkpoint.
  REQUIRE(resumed.level_stats().size() == 1);
  CHECK(resumed.level_stats()[0].name == "fine");
  CHECK(recover_hs_count(logs, "hot-starting from intra-level checkpoint")
        == 1);
  CHECK(recover_hs_count(logs, "Duplicate LP row metadata") == 0);
  CHECK(recover_hs_count(logs, "cut load failed") == 0);
  // The checkpoint already holds the inherited cuts: L0's file is not
  // reloaded on top of it.
  CHECK(recover_hs_count(logs, "restored from the intra-level checkpoint")
        == 1);
  CHECK(recover_hs_count(logs, "12 inherited cut(s) restored") == 1);
  CHECK(recover_hs_count(logs, "Cascade [fine]: transferred") == 0);

  // Same cut rows as the uninterrupted run (the resumed level had no
  // iteration left, so its LP is exactly the checkpoint's).
  CHECK(recover_hs_cell_rows(plp) == rows_full);
}

TEST_CASE(  // NOLINT
    "Cascade hot-start - directory hot start installs each cut once")
{
  //, directory hot start. The cut directory holds the
  // combined sddp_cuts.parquet AND the per-scene scene_*.parquet files
  // (same cuts).  `--hot-start` (cut_recovery_mode = replace,
  // recovery_mode = cuts) used to install the first file and fail every
  // other one on a duplicate row label.
  const auto dir = gtopt::test::unique_test_dir("cascade_hotstart_dir");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  // A single-level cascade writes its cuts straight into `dir`.
  auto one_level = []
  {
    auto cascade = recover_hs_cascade();
    cascade.level_array.erase(cascade.level_array.begin());
    cascade.level_array.front().transition.reset();
    return cascade;
  };

  std::map<std::pair<std::size_t, std::size_t>, Index> rows_first;
  {
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod first(
        recover_hs_base_opts(cuts_file, RecoveryMode::none, HotStartMode::none),
        one_level());
    REQUIRE(first.solve(plp, SolverOptions {}).has_value());
    rows_first = recover_hs_cell_rows(plp);
  }
  int scene_files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().filename().string().starts_with("scene_")) {
      ++scene_files;
    }
  }
  REQUIRE(std::filesystem::exists(cuts_file));
  REQUIRE(scene_files >= 1);
  // A plain hot start, not a cascade resume: drop the level checkpoint
  // (with it the done level would be skipped).
  std::filesystem::remove(dir / "cascade_progress.json");

  const gtopt::test::LogCapture logs(8192);
  auto opts = recover_hs_base_opts(
      cuts_file, RecoveryMode::cuts, HotStartMode::replace);
  // Load only: no new iteration, so the LP holds exactly the loaded cuts.
  opts.max_iterations = 0;
  auto cascade = one_level();
  auto& level_sddp = cascade.level_array.front().sddp_options;
  REQUIRE(level_sddp.has_value());
  if (level_sddp) {
    level_sddp->max_iterations = OptInt {0};
  }
  PlanningLP plp(recover_hs_planning());
  CascadePlanningMethod hot(std::move(opts), std::move(cascade));
  REQUIRE(hot.solve(plp, SolverOptions {}).has_value());

  CHECK(recover_hs_count(logs, "Duplicate LP row metadata") == 0);
  CHECK(recover_hs_count(logs, "could not load") == 0);
  // The hot-started LP holds the first run's cuts exactly once.
  CHECK(recover_hs_cell_rows(plp) == rows_first);
}

TEST_CASE(  // NOLINT
    "Cascade hot-start - an inheriting level takes no directory hot start")
{
  //, later levels. `--hot-start` on a fresh cascade: L0
  // hot-starts from its cut directory; L1 gets L0's cuts through its
  // transition and must not also load its own directory (the previous
  // run's L1 cuts, which already include the inherited ones).
  const auto dir = gtopt::test::unique_test_dir("cascade_hotstart_levels");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  {
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod first(
        recover_hs_base_opts(cuts_file, RecoveryMode::none, HotStartMode::none),
        recover_hs_cascade());
    REQUIRE(first.solve(plp, SolverOptions {}).has_value());
    REQUIRE(first.level_stats().size() == 2);
  }
  // A new hot-started run, not a resume.
  std::filesystem::remove(dir / "cascade_progress.json");

  const gtopt::test::LogCapture logs(8192);
  PlanningLP plp(recover_hs_planning());
  CascadePlanningMethod hot(
      recover_hs_base_opts(
          cuts_file, RecoveryMode::cuts, HotStartMode::replace),
      recover_hs_cascade());
  REQUIRE(hot.solve(plp, SolverOptions {}).has_value());
  REQUIRE(hot.level_stats().size() == 2);

  CHECK(recover_hs_count(logs, "Cascade [fine]: no directory hot start") == 1);
  CHECK(recover_hs_count(logs, "Cascade [coarse]: no directory hot start")
        == 0);
  CHECK(recover_hs_count(logs, "Duplicate LP row metadata") == 0);
  CHECK(recover_hs_count(logs, "cut load failed") == 0);
  CHECK(recover_hs_count(logs, "could not load") == 0);
}

TEST_CASE(  // NOLINT
    "Cascade hot-start - simulation_mode loads cuts")
{
  //. Training run through the planning factory, then a
  // simulation_mode run with `--hot-start` (cut_recovery_mode = replace,
  // recovery_mode = cuts) and NO cuts_input_file: it must load the cuts
  // of the output cut directory, like a training hot start.
  const auto dir = gtopt::test::unique_test_dir("cascade_hotstart_sim");
  enum class Run : std::uint8_t
  {
    train,
    hot_start,
    simulation,
  };
  auto make_planning = [&](Run run)
  {
    auto planning = recover_hs_planning();
    planning.options.method = MethodType::cascade;
    planning.options.output_directory = dir.string();
    auto& sddp = planning.options.sddp_options;
    sddp.max_iterations = OptInt {run == Run::train ? 3 : 0};
    sddp.min_iterations = OptInt {run == Run::train ? 1 : 0};
    sddp.convergence_tol = OptReal {1e-6};
    sddp.apertures = Array<Uid> {};
    if (run != Run::train) {
      sddp.cut_recovery_mode = HotStartMode::replace;
      sddp.recovery_mode = RecoveryMode::cuts;
    }
    if (run == Run::simulation) {
      sddp.simulation_mode = OptBool {true};
    }
    auto cascade = recover_hs_cascade();
    cascade.level_array.erase(cascade.level_array.begin());
    cascade.level_array.front().transition.reset();
    if (auto& level = cascade.level_array.front().sddp_options; level) {
      level->max_iterations.reset();
    }
    planning.options.cascade_options = std::move(cascade);
    return planning;
  };
  auto run_case = [&](Run run)
  {
    // A plain (hot) start, not a cascade resume.
    std::filesystem::remove(dir / "cuts" / "cascade_progress.json");
    auto planning = make_planning(run);
    const PlanningOptionsLP options_lp(planning.options);
    auto method = make_planning_method(options_lp, /*num_phases=*/3);
    REQUIRE(method != nullptr);
    PlanningLP plp(std::move(planning));
    REQUIRE(method->solve(plp, SolverOptions {}).has_value());
    return recover_hs_cell_rows(plp);
  };

  const auto rows_cold = [&]
  {
    PlanningLP plp(make_planning(Run::train));
    return recover_hs_cell_rows(plp);
  }();
  std::ignore = run_case(Run::train);
  REQUIRE(std::filesystem::exists(dir / "cuts" / "sddp_cuts.parquet"));
  // A training hot start with no new iteration: the loaded cuts only.
  const auto rows_hot = run_case(Run::hot_start);
  REQUIRE(rows_hot != rows_cold);

  const gtopt::test::LogCapture logs(8192);
  const auto rows_sim = run_case(Run::simulation);
  // The simulation hot start installs exactly what the training one does.
  CHECK(rows_sim == rows_hot);
  CHECK(rows_sim != rows_cold);
  CHECK(recover_hs_count(logs, "Duplicate LP row metadata") == 0);
  CHECK(recover_hs_count(logs, "could not load") == 0);
}

TEST_CASE(  // NOLINT
    "Cascade - per-level simulation_mode")
{
  //. JSON, merge and --set all reach the level field.
  SUBCASE("JSON round trip, merge and --set")
  {
    const auto level = daw::json::from_json<CascadeLevelMethod>(
        R"({"max_iterations": 4, "simulation_mode": true})");
    CHECK(level.simulation_mode.value_or(false));
    CHECK(daw::json::to_json(level).contains(R"("simulation_mode":true)"));

    CascadeLevelMethod base {
        .max_iterations = OptInt {7},
    };
    base.merge(level);
    CHECK(base.simulation_mode.value_or(false));
    CascadeLevelMethod unset {};
    base.merge(unset);
    CHECK(base.simulation_mode.value_or(false));

    auto planning = recover_hs_planning();
    planning.options.cascade_options = recover_hs_cascade();
    REQUIRE(apply_set_options(
        planning,
        {
            "cascade_options.level_array.1.sddp_options.simulation_mode=true",
        }));
    const auto& levels = planning.options.cascade_options.level_array;
    REQUIRE(levels.size() == 2);
    CHECK_FALSE(levels[0]
                    .sddp_options.value_or(CascadeLevelMethod {})
                    .simulation_mode.has_value());
    CHECK(levels[1]
              .sddp_options.value_or(CascadeLevelMethod {})
              .simulation_mode.value_or(false));
  }

  SUBCASE("a simulation level trains no iteration and writes output")
  {
    const auto dir = gtopt::test::unique_test_dir("cascade_level_sim");
    const auto cuts_file = (dir / "sddp_cuts.parquet").string();
    auto cascade = recover_hs_cascade();
    auto& fine = cascade.level_array.back().sddp_options;
    REQUIRE(fine.has_value());
    if (fine) {
      fine->simulation_mode = OptBool {true};
    }
    const gtopt::test::LogCapture logs(8192);
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod method(
        recover_hs_base_opts(cuts_file, RecoveryMode::none, HotStartMode::none),
        std::move(cascade));
    REQUIRE(method.solve(plp, SolverOptions {}).has_value());
    const auto& stats = method.level_stats();
    REQUIRE(stats.size() == 2);
    CHECK(stats[0].iterations > 0);
    CHECK(stats[1].iterations == 0);
    CHECK(stats[1].cuts_added == 0);
    // The level ran on L0's inherited cuts (its LP holds them).
    CHECK(recover_hs_count(logs, "Cascade [fine]: new solver (max_iters=0")
          == 1);
    CHECK(recover_hs_count(logs, "=== simulation pass ===") >= 1);
  }
}

TEST_CASE(  // NOLINT
    "Cascade hot-start - completed checkpoint re-enters last level on "
    "changed options")
{
  //. A finished cascade restarted with `--hot-start` and
  // the last level's max_iterations set to 0 must simulate that level
  // again on its own cuts (the precio-nudo case: every level logged
  // "skipping (already complete in checkpoint)", write_out 0 files).
  const auto dir = gtopt::test::unique_test_dir("cascade_reenter");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  const auto progress_path = dir / "cascade_progress.json";

  std::map<std::pair<std::size_t, std::size_t>, Index> rows_first;
  {
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod first(
        recover_hs_base_opts(cuts_file, RecoveryMode::none, HotStartMode::none),
        recover_hs_cascade());
    REQUIRE(first.solve(plp, SolverOptions {}).has_value());
    REQUIRE(first.level_stats().size() == 2);
    rows_first = recover_hs_cell_rows(plp);
  }
  {
    auto checkpoint = load_cascade_progress(progress_path);
    REQUIRE(checkpoint.has_value());
    REQUIRE(checkpoint->levels.size() == 2);
    CHECK(checkpoint->levels[1].status == CascadeLevelStatus::done);
    REQUIRE(checkpoint->levels[1].options.has_value());
    CHECK(checkpoint->levels[1]
              .options.value_or(CascadeLevelFingerprint {})
              .max_iterations
          == 3);
  }

  auto zero_last = []
  {
    auto cascade = recover_hs_cascade();
    auto& fine = cascade.level_array.back().sddp_options;
    if (fine) {
      fine->max_iterations = OptInt {0};
    }
    return cascade;
  };
  auto hot_opts = [&]
  {
    return recover_hs_base_opts(
        cuts_file, RecoveryMode::cuts, HotStartMode::replace);
  };

  SUBCASE("changed max_iterations re-enters the last level")
  {
    const gtopt::test::LogCapture logs(8192);
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod hot(hot_opts(), zero_last());
    REQUIRE(hot.solve(plp, SolverOptions {}).has_value());

    CHECK(recover_hs_count(logs,
                           "Cascade [fine]: options changed since the "
                           "checkpoint (max_iterations 3 -> 0)")
          == 1);
    CHECK(recover_hs_count(logs, "Cascade [coarse]: skipping") == 1);
    REQUIRE(hot.level_stats().size() == 1);
    CHECK(hot.level_stats().front().name == "fine");
    CHECK(hot.level_stats().front().cuts_added == 0);
    CHECK(recover_hs_count(logs, "=== simulation pass ===") >= 1);
    CHECK(recover_hs_count(logs, "Duplicate LP row metadata") == 0);
    // The level is back with exactly its own cuts.
    CHECK(recover_hs_cell_rows(plp) == rows_first);

    // The checkpoint now carries the new options: an identical restart
    // skips every level again (with the warning).
    auto checkpoint = load_cascade_progress(progress_path);
    REQUIRE(checkpoint.has_value());
    CHECK(checkpoint->levels[1]
              .options.value_or(CascadeLevelFingerprint {})
              .max_iterations
          == 0);
    const gtopt::test::LogCapture again_logs(8192);
    PlanningLP plp2(recover_hs_planning());
    CascadePlanningMethod again(hot_opts(), zero_last());
    REQUIRE(again.solve(plp2, SolverOptions {}).has_value());
    CHECK(again.level_stats().empty());
    CHECK(recover_hs_count(again_logs, "NO output is written") == 1);
  }

  SUBCASE("reenter_changed_levels = false keeps the skip, with a warning")
  {
    const gtopt::test::LogCapture logs(8192);
    auto cascade = zero_last();
    cascade.reenter_changed_levels = OptBool {false};
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod hot(hot_opts(), std::move(cascade));
    REQUIRE(hot.solve(plp, SolverOptions {}).has_value());
    CHECK(hot.level_stats().empty());
    CHECK(recover_hs_count(logs, "reenter_changed_levels = false") == 1);
  }

  SUBCASE("a legacy checkpoint keeps the skip, with a warning")
  {
    auto checkpoint = load_cascade_progress(progress_path);
    REQUIRE(checkpoint.has_value());
    for (auto& level : checkpoint->levels) {
      level.options.reset();
    }
    REQUIRE(save_cascade_progress(*checkpoint, progress_path).has_value());

    const gtopt::test::LogCapture logs(8192);
    PlanningLP plp(recover_hs_planning());
    CascadePlanningMethod hot(hot_opts(), zero_last());
    REQUIRE(hot.solve(plp, SolverOptions {}).has_value());
    CHECK(hot.level_stats().empty());
    CHECK(recover_hs_count(logs, "has no level options") == 1);
  }
}

TEST_CASE("Cascade progress - level options round trip")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cascade_progress_fp");
  const auto path = dir / "cascade_progress.json";
  CascadeProgress progress;
  progress.levels.resize(2);
  progress.levels[0].name = "a";
  progress.levels[0].options = CascadeLevelFingerprint {
      .max_iterations = 4,
      .min_iterations = 2,
      .convergence_tol = 0.015,
      .stationary_tol = 0.003,
      .stationary_window = 5,
      .stationary_lb_tol = 0.04,
      .stationary_stop_with_fcuts = false,
      .simulation_mode = true,
  };
  progress.levels[1].name = "b";
  REQUIRE(save_cascade_progress(progress, path).has_value());
  auto loaded = load_cascade_progress(path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->levels.size() == 2);
  CHECK(loaded->levels[0].options == progress.levels[0].options);
  CHECK_FALSE(loaded->levels[1].options.has_value());

  const CascadeLevelFingerprint before {
      .max_iterations = 4,
  };
  const CascadeLevelFingerprint now {
      .max_iterations = 0,
      .simulation_mode = true,
  };
  CHECK(describe_fingerprint_change(before, now)
        == "max_iterations 4 -> 0, simulation_mode false -> true");
  CHECK(describe_fingerprint_change(now, now).empty());
}
