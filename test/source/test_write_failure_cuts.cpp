// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_write_failure_cuts.cpp
 * @brief: a failed cut save never truncates the previous
 *            cut file
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <tuple>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>

#include "fault_injection.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

int cutw_fsync_eio(int /*fd*/)
{
  errno = EIO;
  return -1;
}

int cutw_rename_enospc(const char* /*from*/, const char* /*to*/)
{
  // a directory entry that cannot be added (full directory blocks)
  errno = ENOSPC;
  return -1;
}

struct CutwSeamGuard
{
  afd::Seams saved;
  explicit CutwSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  CutwSeamGuard(const CutwSeamGuard&) = delete;
  CutwSeamGuard& operator=(const CutwSeamGuard&) = delete;
  CutwSeamGuard(CutwSeamGuard&&) = delete;
  CutwSeamGuard& operator=(CutwSeamGuard&&) = delete;
  ~CutwSeamGuard() { std::ignore = afd::set_seams(saved); }
};

/// Every regular file of @p dir with its bytes.
[[nodiscard]] std::map<std::string, std::string> cutw_snapshot(
    const fs::path& dir)
{
  std::map<std::string, std::string> files;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    if (e.is_regular_file()) {
      files.emplace(e.path().lexically_relative(dir).string(),
                    test::fi_slurp(e.path()));
    }
  }
  return files;
}

constexpr const char* cutw_env = "GTOPT_TEST_CUTW_FSIZE_DIR";
constexpr const char* cutw_body = "cut save under a file-size cap (spawned)";

}  // namespace

TEST_CASE("cut save: fsync / rename failures keep the previous file")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;
  SDDPMethod sddp(planning_lp, sddp_opts);
  REQUIRE(sddp.solve().has_value());
  const auto& stored = sddp.stored_cuts();
  REQUIRE_FALSE(stored.empty());

  const auto dir = test::unique_test_dir("cutw_seams");
  const auto file = (dir / "sddp_cuts.parquet").string();
  REQUIRE(save_cuts_parquet(stored, planning_lp, file));
  REQUIRE(save_scene_cuts_parquet(stored,
                                  first_scene_index(),
                                  make_uid<Scene>(1),
                                  planning_lp,
                                  dir.string()));
  const auto before = cutw_snapshot(dir);

  {
    // the final combined save is critical: fsync'ed, so EIO there fails
    const CutwSeamGuard seam {afd::Seams {.fsync_fn = cutw_fsync_eio}};
    const auto r = save_cuts_parquet(stored,
                                     planning_lp,
                                     file,
                                     /*append_mode=*/false,
                                     {.file_class = fio::FileClass::critical});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("sddp_cuts.parquet"));
  }
  {
    const CutwSeamGuard seam {afd::Seams {.rename_fn = cutw_rename_enospc}};
    CHECK_FALSE(save_cuts_parquet(stored, planning_lp, file).has_value());
    CHECK_FALSE(save_scene_cuts_parquet(stored,
                                        first_scene_index(),
                                        make_uid<Scene>(1),
                                        planning_lp,
                                        dir.string())
                    .has_value());
  }
  CHECK(cutw_snapshot(dir) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);

  // the kept file still loads
  LabelMaker lm {LpNamesLevel::all};
  auto planning_b = make_3phase_hydro_planning();
  PlanningLP lp_b(std::move(planning_b));
  const auto loaded = load_cuts_parquet(lp_b, file, /*scale_alpha=*/1.0, lm);
  REQUIRE(loaded.has_value());
  CHECK(std::cmp_equal(loaded->count, stored.size()));
  fs::remove_all(dir);
}

TEST_CASE("cut save under a file-size cap (spawned)")  // NOLINT
{
  const char* const where = std::getenv(cutw_env);
  if (where == nullptr || *where == '\0') {
    return;
  }
  const fs::path dir {where};
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;
  SDDPMethod sddp(planning_lp, sddp_opts);
  REQUIRE(sddp.solve().has_value());
  // the data pages or the footer cross the cap: EFBIG
  REQUIRE(test::fi_limit_file_size(256));
  unsigned code = 0U;
  if (save_cuts_parquet(
          sddp.stored_cuts(), planning_lp, (dir / "sddp_cuts.parquet").string())
          .has_value())
  {
    code |= 1U;
  }
  if (save_scene_cuts_parquet(sddp.stored_cuts(),
                              first_scene_index(),
                              make_uid<Scene>(1),
                              planning_lp,
                              dir.string())
          .has_value())
  {
    code |= 2U;
  }
  std::ofstream(dir / "result") << code;
}

TEST_CASE("cut save: real EFBIG keeps the previous cut files")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;
  SDDPMethod sddp(planning_lp, sddp_opts);
  REQUIRE(sddp.solve().has_value());

  const auto dir = test::unique_test_dir("cutw_fsize");
  REQUIRE(save_cuts_parquet(
      sddp.stored_cuts(), planning_lp, (dir / "sddp_cuts.parquet").string()));
  REQUIRE(save_scene_cuts_parquet(sddp.stored_cuts(),
                                  first_scene_index(),
                                  make_uid<Scene>(1),
                                  planning_lp,
                                  dir.string()));
  const auto before = cutw_snapshot(dir);
  const auto status = test::spawn_test_body(
      cutw_body, cutw_env, dir.string(), dir.parent_path() / "cutw_log");
  CAPTURE(test::fi_slurp(dir.parent_path() / "cutw_log"));
  REQUIRE(test::fi_exited_ok(status));
  CHECK(test::fi_slurp(dir / "result") == "0");
  fs::remove(dir / "result");
  CHECK(cutw_snapshot(dir) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
  fs::remove(dir.parent_path() / "cutw_log");
}
