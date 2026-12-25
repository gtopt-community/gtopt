// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_temp_registry.cpp
 * @brief: no file traces -- the temporary registry, the
 *            output-dir lock and the start-up sweep of dead runs
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <tuple>

#include <arrow/io/interfaces.h>
#include <doctest/doctest.h>
#include <fcntl.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/temp_registry.hpp>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

void treg_touch(const fs::path& p)
{
  fs::create_directories(p.parent_path());
  std::ofstream(p) << "x";
}

/// pid of a process that has exited and been reaped (dead).
[[nodiscard]] pid_t treg_dead_pid()
{
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::_exit(0);
  }
  int status = 0;
  std::ignore = ::waitpid(pid, &status, 0);
  return pid;
}

/// Tracked paths seen by the write seam (during an atomic write).
std::size_t& treg_seen_tracked()
{
  static std::size_t n = 0;
  return n;
}

ssize_t treg_write_peek(int fd, const void* buf, std::size_t n)
{
  treg_seen_tracked() = temp_registry::tracked_count();
  return ::write(fd, buf, n);
}

struct TregSeamGuard
{
  afd::Seams saved;
  explicit TregSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  TregSeamGuard(const TregSeamGuard&) = delete;
  TregSeamGuard& operator=(const TregSeamGuard&) = delete;
  TregSeamGuard(TregSeamGuard&&) = delete;
  TregSeamGuard& operator=(TregSeamGuard&&) = delete;
  ~TregSeamGuard() { std::ignore = afd::set_seams(saved); }
};

}  // namespace

namespace
{

/// The staged stream's close: arrow::OutputStream::Close() (Status) vs
/// the native OutputSink::close() (std::expected) — issue #1053.
[[nodiscard]] auto close_staged_stream(auto& stream) -> bool
{
#if GTOPT_USE_ARROW
  return stream.Close().ok();
#else
  return stream.close().has_value();
#endif
}

}  // namespace

TEST_CASE("temp_registry: track, untrack, cleanup_all")  // NOLINT
{
  const auto dir = test::unique_test_dir("treg_basic");
  const auto f = dir / ".a.tmp";
  const auto d = dir / "gtopt_cascade_1_x";
  treg_touch(f);
  treg_touch(d / "deep" / "file");
  const auto base = temp_registry::tracked_count();

  temp_registry::track(f);
  temp_registry::track(d, temp_registry::TempKind::directory);
  temp_registry::track({});  // ignored
  CHECK(temp_registry::tracked_count() == base + 2);
  CHECK(temp_registry::is_tracked(f));
  // relative and absolute spellings are the same entry
  CHECK(temp_registry::is_tracked(dir / "." / ".a.tmp"));

  SUBCASE("untrack: kept on disk, not removed by the cleanup")
  {
    temp_registry::untrack(f);
    temp_registry::untrack(d);
    CHECK_FALSE(temp_registry::is_tracked(f));
    std::ignore = temp_registry::cleanup_all();
    CHECK(fs::exists(f));
    CHECK(fs::exists(d / "deep" / "file"));
  }
  SUBCASE("cleanup_all removes files and directory trees, idempotent")
  {
    CHECK(temp_registry::cleanup_all() >= 2);
    CHECK_FALSE(fs::exists(f));
    CHECK_FALSE(fs::exists(d));
    CHECK(temp_registry::tracked_count() == 0);
    CHECK(temp_registry::cleanup_all(/*wait=*/false) == 0);
    temp_registry::cleanup_all_noexcept();
  }
  SUBCASE("a tracked path already gone is not an error")
  {
    fs::remove(f);
    std::ignore = temp_registry::cleanup_all();
    CHECK(temp_registry::tracked_count() == 0);
  }
  fs::remove_all(dir);
}

TEST_CASE("temp_registry: atomic and staged temporaries are tracked")  // NOLINT
{
  const auto dir = test::unique_test_dir("treg_tracked");
  const auto base = temp_registry::tracked_count();

  SUBCASE("atomic writer: tracked while open, untracked after commit")
  {
    treg_seen_tracked() = 0;
    {
      const TregSeamGuard seam {afd::Seams {.write_fn = treg_write_peek}};
      AtomicFileOptions opts;
      opts.try_o_tmpfile = false;  // the named temporary
      REQUIRE(write_file_atomic(dir / "f.json", "{}", opts).has_value());
    }
    CHECK(treg_seen_tracked() == base + 1);
    CHECK(temp_registry::tracked_count() == base);
    CHECK(test::fi_tmp_leftovers(dir) == 0);
  }
  SUBCASE("staged output: tracked until commit / abandon")
  {
    auto ok = open_staged_output_stream((dir / "a.parquet").string());
    REQUIRE(ok.has_value());
    CHECK(temp_registry::is_tracked(ok->staging));
    REQUIRE(close_staged_stream(*ok->stream));
    REQUIRE(commit_staged_output(*ok).has_value());
    CHECK_FALSE(temp_registry::is_tracked(ok->staging));

    auto bad = open_staged_output_stream((dir / "b.parquet").string());
    REQUIRE(bad.has_value());
    const auto staging = bad->staging;
    CHECK(temp_registry::is_tracked(staging));
    abandon_staged_output(*bad);
    CHECK_FALSE(temp_registry::is_tracked(staging));
    CHECK_FALSE(fs::exists(staging));
  }
  SUBCASE("an open staging file is removed by cleanup_all")
  {
    auto open = open_staged_output_stream((dir / "c.parquet").string());
    REQUIRE(open.has_value());
    REQUIRE(fs::exists(open->staging));
    std::ignore = temp_registry::cleanup_all();
    CHECK_FALSE(fs::exists(open->staging));
    std::ignore = close_staged_stream(*open->stream);
  }
  fs::remove_all(dir);
}

TEST_CASE("fio::sweep_stale removes only dead runs' temporaries")  // NOLINT
{
  const auto dir = test::unique_test_dir("treg_sweep");
  const auto dead = treg_dead_pid();
  const auto live = ::getppid();  // alive: the test runner's parent
  const auto dead_tmp = dir / std::format(".f.json.{}.Ab12Cd.tmp", dead);
  const auto live_tmp = dir / std::format(".f.json.{}.Ab12Cd.tmp", live);
  const auto own_tmp = dir / std::format(".g.json.{}.Ab12Cd.tmp", ::getpid());
  const auto staging = dir / "Generator" / ".part.parquet.tmp";
  const auto deep_dead = dir / "Generator" / std::format(".h.{}.zz.tmp", dead);
  const auto cascade_dead = dir / std::format("gtopt_cascade_{}_Qw3Er4", dead);
  const auto cascade_live = dir / std::format("gtopt_cascade_{}_Qw3Er4", live);
  const auto user_file = dir / "notes.tmp";  // not hidden: never ours
  const auto user_hidden = dir / ".hidden";
  for (const auto& p : {dead_tmp,
                        live_tmp,
                        own_tmp,
                        staging,
                        deep_dead,
                        user_file,
                        user_hidden})
  {
    treg_touch(p);
  }
  treg_touch(cascade_dead / "cuts.parquet");
  treg_touch(cascade_live / "cuts.parquet");

  SUBCASE("top level, no staging files, no cascade dirs")
  {
    auto r = fio::sweep_stale(dir, {});
    REQUIRE(r.has_value());
    CHECK(r->size() == 1);
    CHECK_FALSE(fs::exists(dead_tmp));
    CHECK(fs::exists(deep_dead));
    CHECK(fs::exists(staging));
    CHECK(fs::exists(cascade_dead));
  }
  SUBCASE("recursive, staging files, cascade dirs")
  {
    auto r = fio::sweep_stale(dir,
                              {
                                  .recursive = true,
                                  .staging_files = true,
                                  .cascade_dirs = true,
                              });
    REQUIRE(r.has_value());
    CHECK(r->size() == 4);
    CHECK_FALSE(fs::exists(dead_tmp));
    CHECK_FALSE(fs::exists(deep_dead));
    CHECK_FALSE(fs::exists(staging));
    CHECK_FALSE(fs::exists(cascade_dead));
  }
  SUBCASE("a tracked (live, ours) staging file is never swept")
  {
    temp_registry::track(staging);
    auto r = fio::sweep_stale(dir,
                              {
                                  .recursive = true,
                                  .staging_files = true,
                              });
    REQUIRE(r.has_value());
    CHECK(fs::exists(staging));
    temp_registry::untrack(staging);
  }
  // never touched: live pids, this process, user files
  CHECK(fs::exists(live_tmp));
  CHECK(fs::exists(own_tmp));
  CHECK(fs::exists(cascade_live / "cuts.parquet"));
  CHECK(fs::exists(user_file));
  CHECK(fs::exists(user_hidden));

  // a missing directory sweeps nothing
  auto none = fio::sweep_stale(dir / "missing", {.recursive = true});
  REQUIRE(none.has_value());
  CHECK(none->empty());
  fs::remove_all(dir);
}

TEST_CASE("fio::lock_output_dir is exclusive across processes")  // NOLINT
{
  const auto dir = test::unique_test_dir("treg_lock");
  REQUIRE(fio::lock_output_dir(dir));
  CHECK(fio::lock_output_dir(dir));  // held: idempotent
  // no lock file is created
  CHECK(fs::is_empty(dir));

  // another process cannot take it (and gets false, not a hang)
  const pid_t pid = ::fork();
  if (pid == 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool taken = fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0;
    const bool busy = !taken && errno == EWOULDBLOCK;
    ::_exit(busy ? 0 : 1);
  }
  int status = 0;
  REQUIRE(::waitpid(pid, &status, 0) == pid);
  CHECK(test::fi_exited_ok(status));

  CHECK_FALSE(fio::lock_output_dir(dir / "missing"));
  fs::remove_all(dir);
}
