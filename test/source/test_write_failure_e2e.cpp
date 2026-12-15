// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_write_failure_e2e.cpp
 * @brief gtopt_main end to end: output pre-flight and
 *            exit code 7 for every failed output (#876, #880)
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/exit_code.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/output_write_status.hpp>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

/// One bus, one generator, one demand; @p options_extra is spliced into
/// "options" (leading comma included).
[[nodiscard]] std::string wfe_json(const fs::path& out_dir,
                                   std::string_view options_extra = {})
{
  return std::format(R"({{
  "options": {{
    "output_directory": "{}",
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {{"demand_fail_cost": 1000}}{}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "wfe",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}}]
  }}
}})",
                     out_dir.generic_string(),
                     options_extra);
}

/// Write the case JSON and return its stem (gtopt_main appends `.json`).
[[nodiscard]] fs::path wfe_case(const fs::path& dir,
                                const fs::path& out_dir,
                                std::string_view options_extra = {})
{
  const auto file = dir / "case.json";
  std::ofstream(file) << wfe_json(out_dir, options_extra);
  return dir / "case";
}

struct WfeChmodGuard
{
  fs::path dir;
  WfeChmodGuard(fs::path d, mode_t mode)
      : dir(std::move(d))
  {
    ::chmod(dir.c_str(), mode);
  }
  WfeChmodGuard(const WfeChmodGuard&) = delete;
  WfeChmodGuard& operator=(const WfeChmodGuard&) = delete;
  WfeChmodGuard(WfeChmodGuard&&) = delete;
  WfeChmodGuard& operator=(WfeChmodGuard&&) = delete;
  ~WfeChmodGuard() { ::chmod(dir.c_str(), 0755); }
};

struct WfeStreamFault
{
  WfeStreamFault(int nth, int err)
  {
    fio::fio_detail::set_stream_fault(nth, err);
  }
  WfeStreamFault(const WfeStreamFault&) = delete;
  WfeStreamFault& operator=(const WfeStreamFault&) = delete;
  WfeStreamFault(WfeStreamFault&&) = delete;
  WfeStreamFault& operator=(WfeStreamFault&&) = delete;
  ~WfeStreamFault() { fio::fio_detail::set_stream_fault(-1, 0); }
};

/// Writes still to fail (the first N atomic writes get ENOSPC).
[[nodiscard]] std::atomic<int>& wfe_fail_left()
{
  static std::atomic<int> left {0};
  return left;
}

ssize_t wfe_write_first_enospc(int fd, const void* buf, std::size_t n)
{
  if (wfe_fail_left().fetch_sub(1) > 0) {
    errno = ENOSPC;
    return -1;
  }
  return ::write(fd, buf, n);
}

struct WfeSeamGuard
{
  afd::Seams saved;
  explicit WfeSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  WfeSeamGuard(const WfeSeamGuard&) = delete;
  WfeSeamGuard& operator=(const WfeSeamGuard&) = delete;
  WfeSeamGuard(WfeSeamGuard&&) = delete;
  WfeSeamGuard& operator=(WfeSeamGuard&&) = delete;
  ~WfeSeamGuard() { std::ignore = afd::set_seams(saved); }
};

}  // namespace

TEST_CASE(
    "output pre-flight: an unwritable output dir stops before solve")  // NOLINT
{
  if (test::fi_permissions_bypassed()) {
    MESSAGE("running as root: permission bits are not enforced, skipped");
    return;
  }
  const auto dir = test::unique_test_dir("wfe_preflight");
  const auto ro = dir / "ro";
  fs::create_directories(ro);
  const auto out = ro / "out";
  {
    const auto stem = wfe_case(dir, out);
    const WfeChmodGuard lock {ro, 0500};
    const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("output pre-flight"));
    CHECK(r.error().contains("out"));
    CHECK(classify_error_exit_code(r.error()) == exit_code::input_error);
  }
  CHECK_FALSE(fs::exists(out));

  SUBCASE("output_preflight = false: the old behaviour, exit 7 at the end")
  {
    const auto stem = wfe_case(dir, out, R"(, "output_preflight": false)");
    const WfeChmodGuard lock {ro, 0500};
    const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
    REQUIRE(r.has_value());
    CHECK(r.value_or(-1) == exit_code::output_failure);
  }
  fs::remove_all(dir);
}

TEST_CASE("output pre-flight: a file where the output dir should be")  // NOLINT
{
  const auto dir = test::unique_test_dir("wfe_preflight_file");
  std::ofstream(dir / "out") << "not a directory";
  const auto stem = wfe_case(dir, dir / "out");
  const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("output pre-flight"));
  fs::remove_all(dir);
}

TEST_CASE(
    "output pre-flight: low free space is a warning, not an error")  // NOLINT
{
  const auto dir = test::unique_test_dir("wfe_preflight_space");
  // more MiB than any disk has: the warning fires, the run succeeds
  const auto stem =
      wfe_case(dir, dir / "out", R"(, "output_min_free_mb": 2000000000)");
  const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
  REQUIRE(r.has_value());
  CHECK(r.value_or(-1) == exit_code::success);
  CHECK(fs::exists(dir / "out" / "solution.csv"));
  fs::remove_all(dir);
}

TEST_CASE(
    "exit 7: a failed solution.csv leaves no file and fails the run")  // NOLINT
{
  const auto dir = test::unique_test_dir("wfe_solution");
  const auto stem = wfe_case(dir, dir / "out");
  {
    // every staged fio output fails (solution.csv); the result streams
    // and the atomic sidecars are unaffected
    const WfeStreamFault fault {1, ENOSPC};
    const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
    REQUIRE(r.has_value());
    CHECK(r.value_or(-1) == exit_code::output_failure);
  }
  CHECK_FALSE(fs::exists(dir / "out" / "solution.csv"));
  CHECK(test::fi_tmp_leftovers(dir / "out") == 0);
  CHECK(fs::exists(dir / "out" / "planning.json"));
  fs::remove_all(dir);
}

TEST_CASE("exit 7: a failed pre-solve gtopt_state.json counts")  // NOLINT
{
  const auto dir = test::unique_test_dir("wfe_state");
  // the pre-flight probe is an atomic write too: keep it out of the count
  const auto stem =
      wfe_case(dir, dir / "out", R"(, "output_preflight": false)");
  {
    wfe_fail_left() = 2;  // gtopt_state.json, README.md
    const WfeSeamGuard seam {afd::Seams {.write_fn = wfe_write_first_enospc}};
    const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
    REQUIRE(r.has_value());
    CHECK(r.value_or(-1) == exit_code::output_failure);
  }
  wfe_fail_left() = 0;
  CHECK_FALSE(fs::exists(dir / "out" / "gtopt_state.json"));
  CHECK(fs::exists(dir / "out" / "solution.csv"));
  CHECK(test::fi_tmp_leftovers(dir / "out") == 0);
  fs::remove_all(dir);
}

TEST_CASE("start-up sweep: a killed run's temporaries are removed")  // NOLINT
{
  // What a SIGKILL'ed run leaves (no exit code ran): a named staging file
  // of a result stream, a named atomic temporary with its (dead) pid, a
  // cascade hand-off directory.  The next run on the same output
  // directory removes them; user files stay.
  const auto dir = test::unique_test_dir("wfe_sweep");
  const auto out = dir / "out";
  pid_t dead = ::fork();
  if (dead == 0) {
    ::_exit(0);
  }
  int status = 0;
  std::ignore = ::waitpid(dead, &status, 0);
  const auto staging = out / "Generator" / ".generation_sol.csv.tmp";
  const auto atomic_tmp =
      out / std::format(".gtopt_state.json.{}.Xy12Zw.tmp", dead);
  const auto cascade = out / std::format("gtopt_cascade_{}_Ab34Cd", dead);
  const auto user = out / "my_notes.txt";
  for (const auto& p : {staging, atomic_tmp, cascade / "cuts.parquet", user}) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "x";
  }
  const auto stem = wfe_case(dir, out);
  const auto r = gtopt_main(MainOptions {.planning_files = {stem.string()}});
  REQUIRE(r.has_value());
  CHECK(r.value_or(-1) == exit_code::success);
  CHECK_FALSE(fs::exists(staging));
  CHECK_FALSE(fs::exists(atomic_tmp));
  CHECK_FALSE(fs::exists(cascade));
  CHECK(fs::exists(user));
  CHECK(test::fi_tmp_leftovers(out) == 0);
  fs::remove_all(dir);
}
