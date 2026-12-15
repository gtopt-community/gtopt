// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_file_solve_e2e.cpp
 * @brief     `--lp-file` without `--lp-only` writes the LP files and then
 *            solves to the same objective as a run without the dump.
 * @date      2026-12-13
 *
 * Regression of the 1.4.0 SIGSEGV: every SDDP / cascade run with
 * `--lp-file` that went on to solve crashed (rc 139) before the first
 * iteration.  Under the default `low_memory = compress` the cells are built
 * with a deferred backend (`defer_initial_load`), and `PlanningLP::write_lp`
 * handed those null backends to `LinearInterface::write_lp`.  Only
 * `--lp-only` built them first (`build_all_lps_eagerly`).
 */

#include <filesystem>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_main.hpp>

#include "test_csv_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace fs = std::filesystem;

/// `obj_value` of every row of `<out>/solution.csv`, in file order.
std::vector<double> solution_objs(const fs::path& out_dir)
{
  auto table = read_csv_table_file(out_dir / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(obj != nullptr);
  std::vector<double> out;
  for (const auto& chunk : obj->chunks()) {
    for (int64_t i = 0; i < chunk->length(); ++i) {
      out.push_back(test_helpers::chunk_value_at(chunk, i));
    }
  }
  return out;
}

/// Model files `<dir>/<stem>*` left by the run (any codec / format).
std::size_t count_model_files(const fs::path& dir, const std::string& stem)
{
  std::size_t n = 0;
  if (!fs::exists(dir)) {
    return 0;
  }
  for (const auto& e : fs::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name.starts_with(stem)
        && (name.contains(".lp") || name.contains(".mps")))
    {
      ++n;
    }
  }
  return n;
}

struct LpFileRun
{
  int rc {-1};
  std::vector<double> objs;
  std::size_t model_files {0};
};

LpFileRun run_case(const fs::path& case_json,
                   const fs::path& dir,
                   bool with_lp_file,
                   std::vector<std::string> set_options = {})
{
  const auto out = dir / "out";
  MainOptions opts {
      .planning_files = {case_json.string()},
      .output_directory = out.string(),
  };
  opts.log_directory = (dir / "log").string();
  opts.set_options = std::move(set_options);
  if (with_lp_file) {
    opts.lp_file = (dir / "model").string();
  }
  const auto result = gtopt_main(opts);
  REQUIRE(result.has_value());
  LpFileRun run;
  run.rc = result.value_or(-1);
  if (run.rc == 0) {
    run.objs = solution_objs(out);
  }
  run.model_files = count_model_files(dir, "model");
  return run;
}

/// Run @p case_json without and with `--lp-file` (no `--lp-only`): both
/// succeed, the dump leaves at least @p min_files model files, and every
/// (scene, phase) objective is the same.
void check_lp_file_then_solve(const fs::path& case_json,
                              std::string_view tag,
                              std::size_t min_files,
                              const std::vector<std::string>& set_options = {})
{
  REQUIRE(fs::exists(case_json));
  const auto base_dir = gtopt::test::unique_test_dir(std::string(tag) + "_ref");
  const auto dump_dir =
      gtopt::test::unique_test_dir(std::string(tag) + "_lpfile");

  const auto ref =
      run_case(case_json, base_dir, /*with_lp_file=*/false, set_options);
  REQUIRE(ref.rc == 0);
  REQUIRE_FALSE(ref.objs.empty());
  CHECK(ref.model_files == 0);

  const auto dump =
      run_case(case_json, dump_dir, /*with_lp_file=*/true, set_options);
  REQUIRE(dump.rc == 0);
  CHECK(dump.model_files >= min_files);
  REQUIRE(dump.objs.size() == ref.objs.size());
  for (std::size_t i = 0; i < ref.objs.size(); ++i) {
    INFO("solution.csv row " << i);
    CHECK(dump.objs[i] == doctest::Approx(ref.objs[i]).epsilon(1e-9));
  }

  gtopt::test::remove_test_path(base_dir);
  gtopt::test::remove_test_path(dump_dir);
}

}  // namespace

TEST_CASE("--lp-file then solve: SDDP writes every cell, same objective")
{
  // 1 scene x 3 phases: one `model_scene_*_phase_*` file per cell.
  check_lp_file_then_solve(fs::path {GTOPT_TEST_CASES_DIR} / "sddp_hydro_3phase"
                               / "sddp_hydro_3phase.json",
                           "lpfile_sddp",
                           3,
                           {"sddp_options.max_iterations=3"});
}

TEST_CASE("--lp-file then solve: SDDP ecost case")
{
  check_lp_file_then_solve(fs::path {GTOPT_TEST_CASES_DIR}
                               / "reservoir_water_value" / "ecost_sddp.json",
                           "lpfile_ecost",
                           3);
}

TEST_CASE("--lp-file then solve: cascade")
{
  check_lp_file_then_solve(fs::path {GTOPT_TEST_CASES_DIR}
                               / "reserve_cascade_hydro"
                               / "reserve_cascade_hydro.json",
                           "lpfile_cascade",
                           1);
}

TEST_CASE("--lp-file then solve: monolithic")
{
  check_lp_file_then_solve(
      fs::path {GTOPT_TEST_CASES_DIR} / "ieee_9b" / "ieee_9b.json",
      "lpfile_mono",
      1);
}
