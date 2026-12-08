// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_platform_layer.cpp
 * @brief     gtopt/platform/: dynlib, process and file_ops helpers
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The POSIX implementations are the calls gtopt made before the layer
 * existed; these tests pin that behaviour (docs/design/windows-port.md).
 * Helpers are prefixed `plat_` for unity builds.
 */

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/file_ops.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/process.hpp>

#include "tmp_dir_helpers.hpp"

#if GTOPT_PLATFORM_POSIX
#  include <unistd.h>
#  ifdef __linux__
#    include <pthread.h>
#  endif
#endif

using namespace gtopt;

namespace
{

[[nodiscard]] std::string plat_read_file(const std::filesystem::path& p)
{
  std::ifstream in {p, std::ios::binary};
  return {std::istreambuf_iterator<char> {in},
          std::istreambuf_iterator<char> {}};
}

void plat_write_file(const std::filesystem::path& p, const std::string& text)
{
  std::ofstream out {p, std::ios::binary | std::ios::trunc};
  out << text;
}

}  // namespace

TEST_CASE("platform constants match the build platform")  // NOLINT
{
#if GTOPT_PLATFORM_WINDOWS
  CHECK(platform::is_windows);
  CHECK(platform::shared_library_suffix == ".dll");
  CHECK(platform::path_list_separator == ';');
#else
  CHECK_FALSE(platform::is_windows);
  CHECK(platform::shared_library_suffix == ".so");
  CHECK(platform::path_list_separator == ':');
#endif
  CHECK(GTOPT_PLATFORM_WINDOWS + GTOPT_PLATFORM_POSIX == 1);
}

TEST_CASE("platform::dynlib_open reports a missing library")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("plat_dynlib_missing");
  const auto missing = dir / "libgtopt_does_not_exist.so";

  SUBCASE("absolute path")
  {
    auto* h = platform::dynlib_open(missing);
    CHECK(h == nullptr);
    const auto err = platform::dynlib_last_error();
    CHECK_FALSE(err.empty());
    // The error is consumed, as dlerror() is.
    CHECK(platform::dynlib_last_error().empty());
  }

  SUBCASE("bare name")
  {
    auto* h = platform::dynlib_open("libgtopt_does_not_exist_either.so");
    CHECK(h == nullptr);
    CHECK_FALSE(platform::dynlib_last_error().empty());
  }

  SUBCASE("close of nullptr is a no-op")
  {
    CHECK(platform::dynlib_close(nullptr));
  }
}

TEST_CASE("platform::dynlib_open loads the C runtime")  // NOLINT
{
#if GTOPT_PLATFORM_WINDOWS
  constexpr const char* crt = "ucrtbase.dll";
  constexpr const char* sym = "malloc";
#else
  constexpr const char* crt = "libc.so.6";
  constexpr const char* sym = "getpid";
#endif
  auto* h = platform::dynlib_open(crt);
  REQUIRE(h != nullptr);
  CHECK(platform::dynlib_symbol(h, sym) != nullptr);
  CHECK(platform::dynlib_symbol(h, "gtopt_no_such_symbol_xyz") == nullptr);

  SUBCASE("dynlib_function returns a typed, callable pointer")
  {
#if GTOPT_PLATFORM_POSIX
    using getpid_fn = pid_t (*)();
    auto* fn = platform::dynlib_function<getpid_fn>(h, sym);
    REQUIRE(fn != nullptr);
    CHECK(fn() == ::getpid());
#else
    using malloc_fn = void* (*)(std::size_t);
    CHECK(platform::dynlib_function<malloc_fn>(h, sym) != nullptr);
#endif
    using none_fn = void (*)();
    CHECK(platform::dynlib_function<none_fn>(h, "gtopt_no_such_symbol_xyz")
          == nullptr);
  }
  CHECK(platform::dynlib_close(h));
}

TEST_CASE("platform::restrict_dll_search_path")  // NOLINT
{
  // POSIX: a no-op that succeeds (the search order is the ELF RUNPATH).
  // Windows: SetDefaultDllDirectories + AddDllDirectory of an existing dir.
  const auto dir = gtopt::test::unique_test_dir("plat_dll_dir");
  CHECK(platform::restrict_dll_search_path(dir));
  CHECK(platform::restrict_dll_search_path());
}

TEST_CASE("platform::current_pid is the process id")  // NOLINT
{
  const auto pid = platform::current_pid();
  CHECK(pid > 0);
  CHECK(platform::current_pid() == pid);
#if GTOPT_PLATFORM_POSIX
  CHECK(pid == ::getpid());
#endif
}

TEST_CASE("platform terminal probes match isatty")  // NOLINT
{
#if GTOPT_PLATFORM_POSIX
  CHECK(platform::stdout_is_terminal() == (::isatty(STDOUT_FILENO) != 0));
  CHECK(platform::stderr_is_terminal() == (::isatty(STDERR_FILENO) != 0));
#else
  // Only the call itself is portable to check here.
  std::ignore = platform::stdout_is_terminal();
  std::ignore = platform::stderr_is_terminal();
#endif
}

TEST_CASE("platform::set_env sets, keeps and overwrites")  // NOLINT
{
  const std::string name = "GTOPT_TEST_PLATFORM_SET_ENV";

  REQUIRE(platform::set_env(name, "first"));
  const char* v1 = std::getenv(name.c_str());  // NOLINT(concurrency-mt-unsafe)
  REQUIRE(v1 != nullptr);
  CHECK(std::string {v1} == "first");

  SUBCASE("overwrite = false keeps the value")
  {
    CHECK(platform::set_env(name, "second", false));
    const char* v2 =
        std::getenv(name.c_str());  // NOLINT(concurrency-mt-unsafe)
    REQUIRE(v2 != nullptr);
    CHECK(std::string {v2} == "first");
  }

  SUBCASE("overwrite = true replaces the value")
  {
    CHECK(platform::set_env(name, "third"));
    const char* v3 =
        std::getenv(name.c_str());  // NOLINT(concurrency-mt-unsafe)
    REQUIRE(v3 != nullptr);
    CHECK(std::string {v3} == "third");
  }

  SUBCASE("overwrite = false sets an unset variable")
  {
    const std::string fresh = "GTOPT_TEST_PLATFORM_SET_ENV_FRESH";
    CHECK(platform::set_env(fresh, "x", false));
    const char* v4 =
        std::getenv(fresh.c_str());  // NOLINT(concurrency-mt-unsafe)
    REQUIRE(v4 != nullptr);
    CHECK(std::string {v4} == "x");
  }
}

TEST_CASE("platform::unset_env removes a variable")  // NOLINT
{
  const std::string name = "GTOPT_TEST_PLATFORM_UNSET_ENV";
  const auto is_set = [&name]
  {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    return std::getenv(name.c_str()) != nullptr;
  };
  REQUIRE(platform::set_env(name, "x"));
  REQUIRE(is_set());
  CHECK(platform::unset_env(name));
  CHECK_FALSE(is_set());
  // Removing an unset variable succeeds.
  CHECK(platform::unset_env(name));
}

TEST_CASE("platform::set_current_thread_name names the thread")  // NOLINT
{
  platform::set_current_thread_name("plat-test");
#ifdef __linux__
  std::array<char, 16> buf {};
  REQUIRE(pthread_getname_np(pthread_self(), buf.data(), buf.size()) == 0);
  CHECK(std::string {buf.data()} == "plat-test");
#endif
}

TEST_CASE(
    "platform::set_current_thread_name cuts a long name to 15 chars")  // NOLINT
{
  // pthread_setname_np refuses (ERANGE) a name longer than 15 characters
  // and leaves the thread unnamed: "MonolithicMonitor" (17) and
  // "SDDPAsyncMonitor" (16) were never named.  The wrapper cuts it.
  CHECK(platform::max_thread_name_length == 15);
  const std::string long_name = "MonolithicMonitor-and-more";
  std::string seen;
  std::jthread worker {
      [&]
      {
        platform::set_current_thread_name(long_name.c_str());
#ifdef __linux__
        std::array<char, 16> buf {};
        if (pthread_getname_np(pthread_self(), buf.data(), buf.size()) == 0) {
          seen = buf.data();
        }
#endif
      },
  };
  worker.join();
#ifdef __linux__
  CHECK(seen == long_name.substr(0, platform::max_thread_name_length));
  CHECK(seen == "MonolithicMonit");
#endif

  SUBCASE("exactly 15 characters is kept whole")
  {
    const std::string name15 = "abcdefghijklmno";
    std::string got;
    std::jthread t {
        [&]
        {
          platform::set_current_thread_name(name15.c_str());
#ifdef __linux__
          std::array<char, 16> buf {};
          if (pthread_getname_np(pthread_self(), buf.data(), buf.size()) == 0) {
            got = buf.data();
          }
#endif
        },
    };
    t.join();
#ifdef __linux__
    CHECK(got == name15);
#endif
  }

  SUBCASE("nullptr is a no-op")
  {
    platform::set_current_thread_name(nullptr);
  }
}

TEST_CASE("platform::replace_file replaces an existing file")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("plat_replace");
  const auto from = dir / "new.tmp";
  const auto to = dir / "target.json";

  SUBCASE("target exists")
  {
    plat_write_file(to, "old");
    plat_write_file(from, "new");
    const auto ec = platform::replace_file(from, to);
    CHECK_FALSE(ec);
    CHECK(plat_read_file(to) == "new");
    CHECK_FALSE(std::filesystem::exists(from));
  }

  SUBCASE("target missing")
  {
    plat_write_file(from, "only");
    CHECK_FALSE(platform::replace_file(from, to));
    CHECK(plat_read_file(to) == "only");
  }

  SUBCASE("source missing is an error and leaves the target")
  {
    plat_write_file(to, "kept");
    const auto ec = platform::replace_file(dir / "absent.tmp", to);
    CHECK(ec.value() != 0);
    CHECK(plat_read_file(to) == "kept");
  }
}
