// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_platform_windows_port.cpp
 * @brief     Platform-layer pieces added for the Windows port: posix_io,
 *            spawn, process liveness, executable path, signal numbers,
 *            thread names and the atomic writer on both platforms
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every test runs on Linux and on Windows (native or under Wine, see
 * tools/windows_wine_check.sh); the Windows-only parts are guarded.
 * Helpers are prefixed `pwp_` for unity builds.
 */

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/platform/signals.hpp>
#include <gtopt/platform/spawn.hpp>
#include <gtopt/signal_manager.hpp>

#include "tmp_dir_helpers.hpp"

#if GTOPT_PLATFORM_WINDOWS
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

using namespace gtopt;

namespace
{

[[nodiscard]] std::string pwp_read(const std::filesystem::path& p)
{
  std::ifstream in {p, std::ios::binary};
  return {std::istreambuf_iterator<char> {in},
          std::istreambuf_iterator<char> {}};
}

}  // namespace

TEST_CASE("platform::windows_quote_arg follows the MSVC rules")  // NOLINT
{
  using platform::windows_quote_arg;
  CHECK(windows_quote_arg("plain") == "plain");
  CHECK(windows_quote_arg("C:\\dir\\file.json") == "C:\\dir\\file.json");
  CHECK(windows_quote_arg("") == "\"\"");
  CHECK(windows_quote_arg("two words") == "\"two words\"");
  CHECK(windows_quote_arg("tab\there") == "\"tab\there\"");
  // An embedded quote: escaped, and its preceding backslashes doubled.
  CHECK(windows_quote_arg("say \"hi\"") == R"("say \"hi\"")");
  CHECK(windows_quote_arg(R"(a\"b)") == R"("a\\\"b")");
  // Trailing backslashes before the closing quote are doubled ...
  CHECK(windows_quote_arg("C:\\my dir\\") == R"("C:\my dir\\")");
  // ... backslashes elsewhere are literal.
  CHECK(windows_quote_arg("a b\\c") == R"("a b\c")");
  CHECK(platform::windows_command_line({"prog", "x y", "z"})
        == R"(prog "x y" z)");
}

TEST_CASE("platform::posix_io round trip")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("pwp_io");
  const auto file = dir / "data.bin";
  const std::string text = "line 1\nline 2\r\n\x01\x02 binary";

  const int wfd =
      platform::open_fd(file,
                        platform::o_wronly | platform::o_creat
                            | platform::o_excl | platform::o_cloexec,
                        0600);
  REQUIRE(wfd >= 0);
  CHECK(platform::write_fd(wfd, text.data(), text.size())
        == static_cast<platform::io_ssize_t>(text.size()));
  CHECK(platform::fsync_fd(wfd) == 0);
  CHECK(platform::fchmod_fd(wfd, 0600) == 0);
  CHECK(platform::fd_is_regular_file(wfd));
  CHECK(platform::fd_is_private_regular_file(wfd));
  CHECK(platform::close_fd(wfd) == 0);
  // Binary mode on Windows: no CRLF translation.
  CHECK(pwp_read(file) == text);

  SUBCASE("O_EXCL refuses an existing file")
  {
    const int fd = platform::open_fd(
        file, platform::o_wronly | platform::o_creat | platform::o_excl, 0600);
    CHECK(fd < 0);
    CHECK(errno == EEXIST);
  }

  SUBCASE("read back through a descriptor")
  {
    const int rfd = platform::open_fd(file, platform::o_rdonly);
    REQUIRE(rfd >= 0);
    std::array<char, 64> buf {};
    const auto n = platform::read_fd(rfd, buf.data(), buf.size());
    CHECK(n == static_cast<platform::io_ssize_t>(text.size()));
    CHECK(std::string {buf.data(), static_cast<std::size_t>(n)} == text);
    CHECK(platform::close_fd(rfd) == 0);
  }

  SUBCASE("rename_path replaces an existing target")
  {
    const auto other = dir / "other.bin";
    {
      std::ofstream out {other, std::ios::binary};
      out << "old";
    }
    CHECK(platform::rename_path(file, other) == 0);
    CHECK(pwp_read(other) == text);
    CHECK_FALSE(std::filesystem::exists(file));
  }

  SUBCASE("unlink_path")
  {
    CHECK(platform::unlink_path(file) == 0);
    CHECK_FALSE(std::filesystem::exists(file));
    CHECK(platform::unlink_path(file) != 0);
    CHECK(errno == ENOENT);
  }

  SUBCASE("a directory is not opened by o_directory on Windows")
  {
    const int fd = platform::open_fd(
        dir, platform::o_rdonly | platform::o_directory | platform::o_cloexec);
    if constexpr (platform::is_windows) {
      CHECK(fd < 0);
      CHECK(errno == EISDIR);
    } else {
      CHECK(fd >= 0);
      CHECK_FALSE(platform::fd_is_regular_file(fd));
      platform::close_fd(fd);
    }
  }

  SUBCASE("o_nofollow refuses a symlink")
  {
    const auto link = dir / "link.bin";
    std::error_code ec;
    std::filesystem::create_symlink(file, link, ec);
    if (ec) {
      // Windows without the symlink privilege / developer mode.
      MESSAGE("symlink not available here: " << ec.message());
      return;
    }
    const int fd =
        platform::open_fd(link, platform::o_rdonly | platform::o_nofollow);
    CHECK(fd < 0);
    CHECK(errno == ELOOP);
  }
}

TEST_CASE("platform::dup_fd and dup_fd_cloexec share the open file")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("pwp_dup");
  const auto file = dir / "dup.bin";
  const int fd = platform::open_fd(
      file, platform::o_wronly | platform::o_creat | platform::o_cloexec, 0600);
  REQUIRE(fd >= 0);
  const int a = platform::dup_fd(fd);
  const int b = platform::dup_fd_cloexec(fd);
  REQUIRE(a >= 0);
  REQUIRE(b >= 0);
  CHECK(a != fd);
  CHECK(b != fd);
  CHECK(a != b);
  // one file offset: the writes through the three descriptors append
  CHECK(platform::write_fd(fd, "x", 1) == 1);
  CHECK(platform::write_fd(a, "y", 1) == 1);
  CHECK(platform::write_fd(b, "z", 1) == 1);
  CHECK(platform::close_fd(a) == 0);
  CHECK(platform::close_fd(b) == 0);
  CHECK(platform::close_fd(fd) == 0);
  CHECK(pwp_read(file) == "xyz");
  CHECK(platform::dup_fd(-1) < 0);
  CHECK(platform::dup_fd_cloexec(-1) < 0);
}

TEST_CASE("platform::lock_directory_for_process is exclusive")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("pwp_lock");
  CHECK(platform::lock_directory_for_process(dir));
  // a second lock of the same directory fails, also within the process
  // (flock: per open file description; Windows: the named mutex exists)
  CHECK_FALSE(platform::lock_directory_for_process(dir));
  const auto other = dir / "sub";
  std::filesystem::create_directories(other);
  CHECK(platform::lock_directory_for_process(other));
  CHECK_FALSE(platform::lock_directory_for_process(dir / "missing"));
}

TEST_CASE("platform::process_may_be_alive")  // NOLINT
{
  CHECK(platform::process_may_be_alive(platform::current_pid()));
  CHECK_FALSE(platform::process_may_be_alive(0));
  CHECK_FALSE(platform::process_may_be_alive(-5));
  // A pid far above any pid_max / Windows pid in use.
  CHECK_FALSE(platform::process_may_be_alive(std::int64_t {0x7FFFFFF0}));
}

TEST_CASE("platform::executable_path names gtoptTests")  // NOLINT
{
  const auto exe = platform::executable_path();
  REQUIRE_FALSE(exe.empty());
  CHECK(exe.is_absolute());
  CHECK(std::filesystem::exists(exe));
  CHECK(exe.filename().string().starts_with("gtoptTests"));
  if constexpr (platform::is_windows) {
    CHECK(exe.extension() == ".exe");
  }
}

TEST_CASE("platform signal numbers")  // NOLINT
{
  CHECK(platform::is_native_signal(SIGINT));
  CHECK(platform::is_native_signal(SIGTERM));
  CHECK(platform::is_native_signal(SIGABRT));
  // The virtual signals never collide with a native one.
  for (const int sig : {SIGHUP, SIGUSR1, SIGUSR2, SIGTSTP, SIGCONT, SIGPIPE}) {
    CHECK(sig != SIGINT);
    CHECK(sig != SIGTERM);
    CHECK(platform::is_native_signal(sig) != platform::is_windows);
  }
  CHECK(signal_name(SIGUSR1) == "SIGUSR1");
  CHECK(signal_name(SIGTERM) == "SIGTERM");
}

TEST_CASE("atomic_file writes and replaces on every platform")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("pwp_atomic");
  const auto target = dir / "sub" / "out.json";

  REQUIRE(write_file_atomic(target, R"({"a": 1})").has_value());
  CHECK(pwp_read(target) == R"({"a": 1})");

  SUBCASE("overwrite an existing file, no temporaries left")
  {
    REQUIRE(write_file_atomic(target, "second").has_value());
    CHECK(pwp_read(target) == "second");
    std::size_t tmp = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir / "sub")) {
      tmp += e.path().extension() == ".tmp" ? 1U : 0U;
    }
    CHECK(tmp == 0);
  }

  SUBCASE("named temporary (with_atomic_file) writes by name")
  {
    const auto r = with_atomic_file(
        target,
        [](const AtomicTempFile& t) -> std::expected<void, std::string>
        {
          std::ofstream out {t.path, std::ios::binary | std::ios::trunc};
          out << "by-name";
          return {};
        });
    REQUIRE(r.has_value());
    CHECK(pwp_read(target) == "by-name");
  }

  SUBCASE("a failing producer keeps the old file")
  {
    const auto r =
        with_atomic_fd(target,
                       [](int /*fd*/) -> std::expected<void, std::string>
                       { return std::unexpected(std::string {"no"}); });
    CHECK_FALSE(r.has_value());
    CHECK(pwp_read(target) == R"({"a": 1})");
  }

  SUBCASE("a missing parent without create_parents is an error")
  {
    const auto r = write_file_atomic(dir / "missing" / "x.json",
                                     "x",
                                     AtomicFileOptions {
                                         .create_parents = false,
                                     });
    CHECK_FALSE(r.has_value());
  }

  SUBCASE("stale temporaries of a dead process are removed, ours kept")
  {
    const auto sub = dir / "sub";
    const auto ours =
        sub / std::format(".out.json.{}.AAAAAA.tmp", platform::current_pid());
    const auto dead = sub / ".out.json.2147483600.BBBBBB.tmp";
    {
      std::ofstream a {ours};
      std::ofstream b {dead};
    }
    const auto removed = remove_stale_temps(sub, "out.json");
    REQUIRE(removed.has_value());
    CHECK(removed.value_or(0) == 1);
    CHECK(std::filesystem::exists(ours));
    CHECK_FALSE(std::filesystem::exists(dead));
  }
}

TEST_CASE("platform::set_current_thread_name is visible to the OS")  // NOLINT
{
  std::string seen;
  std::jthread worker {
      [&seen]
      {
        platform::set_current_thread_name("gtopt-pwp-name");
#if GTOPT_PLATFORM_WINDOWS
        PWSTR desc = nullptr;
        if (SUCCEEDED(::GetThreadDescription(::GetCurrentThread(), &desc))
            && desc != nullptr)
        {
          for (const wchar_t* p = desc; *p != L'\0'; ++p) {
            seen.push_back(static_cast<char>(*p));
          }
          ::LocalFree(desc);
        }
#else
        seen = "gtopt-pwp-name";  // pinned by test_platform_layer.cpp
#endif
      },
  };
  worker.join();
  CHECK(seen == "gtopt-pwp-name");
}

#if GTOPT_PLATFORM_WINDOWS

TEST_CASE("platform::spawn_and_wait runs a program (Windows)")  // NOLINT
{
  std::array<wchar_t, MAX_PATH> sysdir {};
  REQUIRE(::GetSystemDirectoryW(sysdir.data(), MAX_PATH) > 0);
  const auto cmd = std::filesystem::path {sysdir.data()} / "cmd.exe";
  REQUIRE(std::filesystem::exists(cmd));

  SUBCASE("exit code")
  {
    const auto out = platform::spawn_and_wait(
        cmd, {"/c", "exit 7"}, platform::SpawnStdio::null);
    CHECK(out.started);
    CHECK(out.exit_code == 7);
  }

  SUBCASE("captured output")
  {
    const auto out = platform::spawn_and_wait(
        cmd, {"/c", "echo gtopt-spawn-ok"}, platform::SpawnStdio::capture);
    CHECK(out.started);
    CHECK(out.exit_code == 0);
    CHECK(out.output.contains("gtopt-spawn-ok"));
  }

  SUBCASE("a relative program path is refused")
  {
    const auto out = platform::spawn_and_wait(
        "cmd.exe", {"/c", "exit 0"}, platform::SpawnStdio::null);
    CHECK_FALSE(out.started);
    CHECK_FALSE(out.error.empty());
  }

  SUBCASE("a missing program reports why")
  {
    const auto out = platform::spawn_and_wait(
        cmd.parent_path() / "gtopt-no-such-program.exe",
        {},
        platform::SpawnStdio::null);
    CHECK_FALSE(out.started);
    CHECK(out.error.contains("CreateProcessW"));
  }
}

TEST_CASE("SignalManager: named events deliver the virtual signals")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  SignalManager::start(SignalManager::Config {
      .mode = SignalHandling::graceful,
      .crash_reporters = false,
      .exit_fn = +[](int) {},
      .poll = std::chrono::milliseconds {20},
  });
  REQUIRE(SignalManager::active());

  const auto set_event = [](std::string_view what)
  {
    const auto name =
        std::format("Local\\gtopt-{}-{}", what, platform::current_pid());
    const std::wstring wide(name.begin(), name.end());
    HANDLE h = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, wide.c_str());
    REQUIRE(h != nullptr);
    CHECK(::SetEvent(h) != 0);
    ::CloseHandle(h);
  };
  const auto wait_for = [](auto&& pred)
  {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds {10};
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds {10});
    }
    return pred();
  };

  const auto gen = pc.checkpoint_generation();
  set_event("checkpoint");
  CHECK(wait_for([&] { return pc.checkpoint_generation() > gen; }));

  set_event("stop");
  CHECK(wait_for([&] { return pc.stop_level() == StopLevel::graceful; }));
  CHECK(pc.stop_source() == "SIGTERM");

  SignalManager::shutdown();
  CHECK_FALSE(SignalManager::active());
  pc.reset_for_testing();
}

#endif  // GTOPT_PLATFORM_WINDOWS
