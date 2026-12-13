// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_anonymous_staging.cpp
 * @brief / #894: anonymous (O_TMPFILE) staging of the
 *            result streams -- nothing named before the commit, nothing
 *            left by a SIGKILL
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <csignal>
#include <filesystem>
#include <memory>
#include <string>
#include <tuple>

#include <arrow/io/interfaces.h>
#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/file_io.hpp>
#include <sys/wait.h>
#include <unistd.h>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

struct AnonStagingGuard
{
  explicit AnonStagingGuard(bool on) { set_output_anonymous_staging(on); }
  AnonStagingGuard(const AnonStagingGuard&) = delete;
  AnonStagingGuard& operator=(const AnonStagingGuard&) = delete;
  AnonStagingGuard(AnonStagingGuard&&) = delete;
  AnonStagingGuard& operator=(AnonStagingGuard&&) = delete;
  ~AnonStagingGuard() { set_output_anonymous_staging(/*on=*/false); }
};

int anon_tmpfile_unsupported(const char* /*dir*/, int /*f*/, mode_t /*m*/)
{
  errno = EOPNOTSUPP;
  return -1;
}

struct AnonSeamGuard
{
  afd::Seams saved;
  explicit AnonSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  AnonSeamGuard(const AnonSeamGuard&) = delete;
  AnonSeamGuard& operator=(const AnonSeamGuard&) = delete;
  AnonSeamGuard(AnonSeamGuard&&) = delete;
  AnonSeamGuard& operator=(AnonSeamGuard&&) = delete;
  ~AnonSeamGuard() { std::ignore = afd::set_seams(saved); }
};

[[nodiscard]] std::size_t anon_entries(const fs::path& dir)
{
  std::size_t n = 0;
  for (const auto& e : fs::directory_iterator(dir)) {
    std::ignore = e;
    ++n;
  }
  return n;
}

/// Probe: does this file system give O_TMPFILE?
[[nodiscard]] bool anon_supported(const fs::path& dir)
{
  const int fd = open_anonymous_temp(dir);
  if (fd < 0) {
    return false;
  }
  std::ignore = ::close(fd);
  return true;
}

}  // namespace

TEST_CASE("anonymous staging: no name until the commit")  // NOLINT
{
  const auto dir = test::unique_test_dir("anon_commit");
  if (!anon_supported(dir)) {
    MESSAGE("O_TMPFILE not supported on " << dir.string() << ", skipped");
    fs::remove_all(dir);
    return;
  }
  const AnonStagingGuard on {/*on=*/true};
  CHECK(output_anonymous_staging_effective());
  const auto file = dir / "gen.csv";

  SUBCASE("commit: the final name appears, nothing else ever")
  {
    auto st = open_staged_output_stream(file.string());
    REQUIRE(st.has_value());
    REQUIRE(st->anonymous != nullptr);
    CHECK_FALSE(fs::exists(st->staging));
    REQUIRE(st->stream->Write("a,b\n1,2\n").ok());
    CHECK(anon_entries(dir) == 0);  // not even a hidden name
    REQUIRE(st->stream->Close().ok());
    REQUIRE(fio::commit_staged(*st, fio::FileClass::critical).has_value());
    CHECK(test::fi_slurp(file) == "a,b\n1,2\n");
    CHECK(anon_entries(dir) == 1);
  }
  SUBCASE("commit replaces an older file atomically")
  {
    {
      auto first = open_staged_output_stream(file.string());
      REQUIRE(first.has_value());
      REQUIRE(first->stream->Write("old").ok());
      REQUIRE(first->stream->Close().ok());
      REQUIRE(commit_staged_output(*first).has_value());
    }
    auto st = open_staged_output_stream(file.string());
    REQUIRE(st.has_value());
    REQUIRE(st->stream->Write("new").ok());
    REQUIRE(st->stream->Close().ok());
    REQUIRE(commit_staged_output(*st).has_value());
    CHECK(test::fi_slurp(file) == "new");
    CHECK(test::fi_tmp_leftovers(dir) == 0);
  }
  SUBCASE("abandon: nothing left")
  {
    auto st = open_staged_output_stream(file.string());
    REQUIRE(st.has_value());
    REQUIRE(st->stream->Write("partial").ok());
    abandon_staged_output(*st);
    CHECK(anon_entries(dir) == 0);
  }
  SUBCASE("keep_staged_output names it under the staging name")
  {
    auto st = open_staged_output_stream(file.string());
    REQUIRE(st.has_value());
    REQUIRE(st->stream->Write("partial").ok());
    REQUIRE(st->stream->Close().ok());
    REQUIRE(keep_staged_output(*st).has_value());
    CHECK(test::fi_slurp(st->staging) == "partial");
    CHECK_FALSE(fs::exists(file));
  }
  SUBCASE("a failed stream through fio leaves nothing")
  {
    fio::fio_detail::set_stream_fault(1, ENOSPC);
    auto r = fio::write_output_atomic(
        file, [](arrow::io::OutputStream& out) { return out.Write("x"); });
    fio::fio_detail::set_stream_fault(-1, 0);
    CHECK_FALSE(r.has_value());
    CHECK(anon_entries(dir) == 0);
  }
  fs::remove_all(dir);
}

TEST_CASE("anonymous staging: named fallback where O_TMPFILE fails")  // NOLINT
{
  const auto dir = test::unique_test_dir("anon_fallback");
  const AnonStagingGuard on {/*on=*/true};
  const AnonSeamGuard seam {
      afd::Seams {.open_tmpfile_fn = anon_tmpfile_unsupported}};
  const auto file = dir / "gen.csv";
  auto st = open_staged_output_stream(file.string());
  REQUIRE(st.has_value());
  CHECK(st->anonymous == nullptr);
  CHECK(fs::exists(st->staging));  // the hidden named staging file
  REQUIRE(st->stream->Write("x").ok());
  REQUIRE(st->stream->Close().ok());
  REQUIRE(commit_staged_output(*st).has_value());
  CHECK(test::fi_slurp(file) == "x");
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE(
    "SIGKILL mid-write: anonymous leaves nothing, named is swept")  // NOLINT
{
  const auto dir = test::unique_test_dir("anon_sigkill");
  const bool anon = anon_supported(dir);
  for (const bool use_anon : {true, false}) {
    if (use_anon && !anon) {
      MESSAGE("O_TMPFILE not supported, anonymous half skipped");
      continue;
    }
    CAPTURE(use_anon);
    const auto sub = dir / (use_anon ? "anon" : "named");
    fs::create_directories(sub);
    const pid_t pid = ::fork();
    if (pid == 0) {
      set_output_anonymous_staging(use_anon);
      auto st = open_staged_output_stream((sub / "gen.parquet").string());
      if (st.has_value()) {
        std::ignore = st->stream->Write("half a file");
        std::ignore = st->stream->Flush();
      }
      std::ignore = ::kill(::getpid(), SIGKILL);
      ::_exit(3);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGKILL);
    if (use_anon) {
      CHECK(anon_entries(sub) == 0);  // nothing to clean, ever
    } else {
      CHECK(anon_entries(sub) == 1);  // .gen.parquet.tmp
      // the next run's start-up sweep (holding the dir lock)
      auto swept = fio::sweep_stale(sub, {.staging_files = true});
      REQUIRE(swept.has_value());
      CHECK(swept->size() == 1);
      CHECK(anon_entries(sub) == 0);
    }
  }
  fs::remove_all(dir);
}
