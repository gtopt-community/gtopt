// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_system_file_pampl.cpp
 * @brief     A System loaded from a file (cascade `system_file`, SDDP
 *            `aperture_system_file`) keeps its PAMPL user constraints.
 * @date      2026-12-06
 *
 * Regression of the production bug where a cascade level that swapped in its
 * own `CascadeLevel.system_file` silently dropped every rule of the file's
 * `system.user_constraint_files`: only the main case ran
 * `load_user_constraints`.  Every System is now finished by the shared
 * `finish_loading_system`.
 *
 * Case: 1 bus, 2 phases of 1 h, 50 MW load, g1 at 10 $/MWh, g2 at
 * 100 $/MWh, PAMPL `generator('g1').generation <= 10`.  With the rule a
 * phase costs 10*10 + 40*100 = 4100 $; without it 50*10 = 500 $.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/system_file_loader.hpp>
#include <gtopt/user_constraint_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

constexpr std::string_view kCapPampl =
    R"(constraint g1_cap "cheap unit capped at 10 MW":
  generator('g1').generation <= 10;
)";

constexpr double kPhaseCostWithRule = 4100.0;
constexpr double kPhaseCostWithoutRule = 500.0;

void write_text(const fs::path& path, std::string_view text)
{
  fs::create_directories(path.parent_path());
  std::ofstream out(path);
  out << text;
}

/// The `system` block of the case; @p uc_files is the JSON array body.
std::string system_json(std::string_view uc_files)
{
  return std::format(R"({{
    "name": "r",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "pmax": 100, "gcost": 10}},
      {{"uid": 2, "name": "g2", "bus": "b1", "pmax": 100, "gcost": 100}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}}],
    "user_constraint_files": [{}]
  }})",
                     uc_files);
}

/// A level / aperture system file: a Planning JSON with only `system`.
std::string level_file_json(std::string_view uc_files)
{
  return std::format(R"({{"options": {{}}, "system": {}}})",
                     system_json(uc_files));
}

/// The full planning JSON.  @p method_block is spliced into `options`.
std::string planning_json(const fs::path& input_dir,
                          const fs::path& output_dir,
                          std::string_view method_block,
                          std::string_view uc_files)
{
  return std::format(R"({{
  "options": {{
    "input_directory": "{}",
    "output_directory": "{}",
    "output_format": "csv",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000,
      "scale_objective": 1
    }},
    "sddp_options": {{"max_iterations": 3}},
    {}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 1}},
      {{"uid": 2, "first_block": 1, "count_block": 1}}
    ],
    "scenario_array": [{{"uid": 1}}],
    "phase_array": [
      {{"uid": 1, "first_stage": 0, "count_stage": 1}},
      {{"uid": 2, "first_stage": 1, "count_stage": 1}}
    ]
  }},
  "system": {}
}})",
                     input_dir.string(),
                     output_dir.string(),
                     method_block,
                     system_json(uc_files));
}

/// Parsed + finished planning, exactly as `gtopt_main` prepares it.
Planning load_planning(const fs::path& input_dir,
                       std::string_view method_block,
                       std::string_view uc_files = R"("cap.pampl")")
{
  auto planning = parse_planning_json(
      planning_json(input_dir, input_dir / "out", method_block, uc_files));
  const auto fin = finish_loading_system(planning);
  REQUIRE(fin.has_value());
  return planning;
}

/// UserConstraint elements of the System behind @p system_lp.  The LP
/// collection is disposable after `add_to_lp`, so revive it first.
std::size_t user_constraint_count(SystemLP& system_lp)
{
  system_lp.rebuild_collections_if_needed();
  return system_lp.elements<UserConstraintLP>().size();
}

/// Structural LP rows of @p system_lp (before any cut).
auto lp_rows(SystemLP& system_lp)
{
  return system_lp.linear_interface().get_numrows();
}

/// `obj_value` of @p phase_uid in `<out>/solution.csv`.
double solution_obj(const fs::path& out_dir, int phase_uid)
{
  auto table = read_csv_table_file(out_dir / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  const auto phase = tbl->GetColumnByName("phase");
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(phase != nullptr);
  REQUIRE(obj != nullptr);
  for (int64_t i = 0; i < tbl->num_rows(); ++i) {
    if (static_cast<int>(test_helpers::chunk_value_at(phase->chunk(0), i))
        == phase_uid)
    {
      return test_helpers::chunk_value_at(obj->chunk(0), i);
    }
  }
  FAIL("phase not found in solution.csv");
  return 0.0;
}

auto pampl_sysfile_sddp_opts() -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 5;
  opts.convergence_tol = 1e-6;
  opts.apertures = std::vector<Uid> {};
  return opts;
}

auto level_method() -> CascadeLevelMethod
{
  return CascadeLevelMethod {
      .max_iterations = OptInt {5},
      .apertures = Array<Uid> {},
      .convergence_tol = OptReal {1e-6},
  };
}

}  // namespace

TEST_CASE("finish_loading_system: expands PAMPL files and guards")  // NOLINT
{
  const auto dir = test::unique_test_dir("finish_sys_pampl");
  write_text(dir / "cap.pampl", kCapPampl);
  write_text(dir / "params_only.pampl", "param p = 5;\n");

  SUBCASE("PAMPL rule expanded, counts reported")
  {
    auto planning = parse_planning_json(planning_json(
        dir, dir / "out", R"("method": "sddp")", R"("cap.pampl")"));
    const auto fin = finish_loading_system(planning);
    REQUIRE(fin.has_value());
    CHECK(fin.value_or(SystemLoadSummary {}).constraint_files == 1);
    CHECK(fin.value_or(SystemLoadSummary {}).user_constraints == 1);
    REQUIRE(planning.system.user_constraint_array.size() == 1);
    CHECK(planning.system.user_constraint_array.front().name == "g1_cap");
  }

  SUBCASE("guard: constraint files expanding to zero constraints")
  {
    auto planning = parse_planning_json(planning_json(
        dir, dir / "out", R"("method": "sddp")", R"("params_only.pampl")"));
    const auto fin = finish_loading_system(planning);
    REQUIRE_FALSE(fin.has_value());
    CHECK(fin.error().contains("zero user constraints"));
    CHECK(fin.error().contains("params_only.pampl"));
  }

  SUBCASE("missing PAMPL file is an error")
  {
    auto planning = parse_planning_json(planning_json(
        dir, dir / "out", R"("method": "sddp")", R"("ghost.pampl")"));
    CHECK_FALSE(finish_loading_system(planning).has_value());
  }

  SUBCASE("no constraint files: nothing to do, no error")
  {
    auto planning = parse_planning_json(
        planning_json(dir, dir / "out", R"("method": "sddp")", ""));
    const auto fin = finish_loading_system(planning);
    REQUIRE(fin.has_value());
    CHECK(
        fin.value_or(SystemLoadSummary {.constraint_files = 9}).constraint_files
        == 0);
    CHECK(planning.system.user_constraint_array.empty());
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE("load_system_from_file: level-file PAMPL paths")  // NOLINT
{
  // Relative entries resolve against input_directory first (main-case
  // rule), then against the level file's own directory, then CWD.
  const auto dir = test::unique_test_dir("level_pampl_paths");
  const auto input_dir = dir / "input";
  const auto level_dir = dir / "levels";
  write_text(level_dir / "L0.json", level_file_json(R"("cap.pampl")"));

  SUBCASE("found next to the level file")
  {
    write_text(level_dir / "cap.pampl", kCapPampl);
    fs::create_directories(input_dir);
    const auto loaded = load_system_with_model_options(
        (level_dir / "L0.json").string(), input_dir.string(), {});
    REQUIRE(loaded.system.user_constraint_array.size() == 1);
    CHECK(loaded.system.user_constraint_array.front().name == "g1_cap");
    CHECK(loaded.summary.constraint_files == 1);
    CHECK(loaded.summary.user_constraints == 1);
  }

  SUBCASE("input_directory wins over the level file directory")
  {
    write_text(level_dir / "cap.pampl", kCapPampl);
    write_text(input_dir / "cap.pampl",
               "constraint from_input: generator('g1').generation <= 20;\n");
    const auto sys = load_system_from_file((level_dir / "L0.json").string(),
                                           input_dir.string());
    REQUIRE(sys.user_constraint_array.size() == 1);
    CHECK(sys.user_constraint_array.front().name == "from_input");
  }

  SUBCASE("missing PAMPL file in a level file is an error")
  {
    fs::create_directories(input_dir);
    CHECK_THROWS_AS(std::ignore = load_system_from_file(
                        (level_dir / "L0.json").string(), input_dir.string()),
                    std::runtime_error);
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "Cascade system_file swap keeps PAMPL rules (L0 swap, L_full not)")
{
  const auto dir = test::unique_test_dir("cascade_swap_pampl");
  write_text(dir / "cap.pampl", kCapPampl);
  write_text(dir / "L0.json", level_file_json(R"("cap.pampl")"));

  // Reference: the main system, no swap.
  double ref_ub = 0.0;
  {
    PlanningLP ref_lp(load_planning(dir, R"("method": "cascade")"));
    CHECK(user_constraint_count(ref_lp.system(SceneIndex {0}, PhaseIndex {0}))
          == 1);
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"full_only"},
            .sddp_options = level_method(),
        },
    };
    CascadePlanningMethod ref(pampl_sysfile_sddp_opts(), std::move(cascade));
    REQUIRE(ref.solve(ref_lp, SolverOptions {}).has_value());
    REQUIRE(ref.level_stats().size() == 1);
    ref_ub = ref.level_stats()[0].upper_bound;
  }
  CHECK(ref_ub == doctest::Approx(2.0 * kPhaseCostWithRule));

  SUBCASE("level system built from the level file has the same rules")
  {
    auto planning = load_planning(dir, R"("method": "cascade")");
    const auto main_count = planning.system.user_constraint_array.size();
    planning.system =
        load_system_from_file("L0.json", dir.string(), planning.options);
    CHECK(planning.system.user_constraint_array.size() == main_count);
    PlanningLP level_lp(std::move(planning));
    PlanningLP no_rule_lp(load_planning(dir, R"("method": "cascade")", ""));
    CHECK(lp_rows(level_lp.system(SceneIndex {0}, PhaseIndex {0}))
          == lp_rows(no_rule_lp.system(SceneIndex {0}, PhaseIndex {0})) + 1);
    CHECK(user_constraint_count(level_lp.system(SceneIndex {0}, PhaseIndex {0}))
          == main_count);
    CHECK(user_constraint_count(level_lp.system(SceneIndex {0}, PhaseIndex {1}))
          == main_count);
  }

  SUBCASE("L0 swaps system_file, L_full does not: both bound the rule cost")
  {
    PlanningLP planning_lp(load_planning(dir, R"("method": "cascade")"));
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0"},
            .system_file = OptName {"L0.json"},
            .sddp_options = level_method(),
        },
        CascadeLevel {
            .name = OptName {"L_full"},
            .sddp_options = level_method(),
        },
    };
    CascadePlanningMethod solver(pampl_sysfile_sddp_opts(), std::move(cascade));
    REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
    REQUIRE(solver.level_stats().size() == 2);
    for (const auto& ls : solver.level_stats()) {
      CAPTURE(ls.name);
      CHECK(ls.upper_bound == doctest::Approx(ref_ub));
      CHECK(ls.upper_bound > (2.0 * kPhaseCostWithoutRule) + 1.0);
    }
    // The final (non-swapped) level's LP carries the rule.
    CHECK(user_constraint_count(
              planning_lp.system(SceneIndex {0}, PhaseIndex {0}))
          == 1);
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE("Aperture reduced system keeps its PAMPL rules")  // NOLINT
{
  const auto dir = test::unique_test_dir("aperture_pampl");
  write_text(dir / "cap.pampl", kCapPampl);
  write_text(dir / "L0.json", level_file_json(R"("cap.pampl")"));

  auto planning = load_planning(dir, R"("method": "sddp")");
  planning.options.sddp_options.aperture_system_file = OptName {"L0.json"};
  PlanningLP planning_lp(std::move(planning));

  // Reference without any rule: the rule adds one row per (phase, block).
  PlanningLP no_rule_lp(load_planning(dir, R"("method": "sddp")", ""));

  for (const auto& pi : {PhaseIndex {0}, PhaseIndex {1}}) {
    auto* ap = planning_lp.aperture_system(SceneIndex {0}, pi);
    REQUIRE(ap != nullptr);
    auto& fwd = planning_lp.system(SceneIndex {0}, pi);
    auto& bare = no_rule_lp.system(SceneIndex {0}, pi);
    CHECK(lp_rows(fwd) == lp_rows(bare) + 1);
    CHECK(lp_rows(*ap) == lp_rows(fwd));
    CHECK(user_constraint_count(*ap) == 1);
    CHECK(user_constraint_count(fwd) == 1);
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "gtopt_main: cascade with a swapped system_file == SDDP (PAMPL kept)")
{
  // The production repro end to end: the cascade run used to report 500 $
  // per phase (rule dropped, no UserConstraint output).
  const auto dir = test::unique_test_dir("main_cascade_pampl");
  write_text(dir / "cap.pampl", kCapPampl);
  write_text(dir / "L0.json", level_file_json(R"("cap.pampl")"));

  const auto out_sddp = dir / "out_sddp";
  const auto out_casc = dir / "out_casc";
  write_text(
      dir / "sddp.json",
      planning_json(dir, out_sddp, R"("method": "sddp")", R"("cap.pampl")"));
  write_text(dir / "cascade.json",
             planning_json(dir,
                           out_casc,
                           R"("method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0", "system_file": "L0.json",
       "sddp_options": {"max_iterations": 3}}
    ]})",
                           R"("cap.pampl")"));

  for (const auto& [file, out] : {std::pair {dir / "sddp.json", out_sddp},
                                  std::pair {dir / "cascade.json", out_casc}})
  {
    CAPTURE(file.string());
    auto rc = gtopt_main(MainOptions {
        .planning_files = {file.string()},
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK(solution_obj(out, 2) == doctest::Approx(kPhaseCostWithRule));
    CHECK(fs::is_directory(out / "UserConstraint"));
  }
  CHECK(solution_obj(out_casc, 1)
        == doctest::Approx(solution_obj(out_sddp, 1)));

  std::error_code ec;
  fs::remove_all(dir, ec);
}
