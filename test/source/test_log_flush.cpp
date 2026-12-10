// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_log_flush.cpp
 * @brief     --log-flush-interval: the log file reaches disk
 * @date      2026-12-01
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Each test installs an async default logger with a file sink — the
 * production setup of `gtopt_N.log` — and checks what is on disk WITHOUT
 * an explicit flush.  The doctest listener in `main.cpp` restores the
 * test logger before the next test; every test turns the flusher off
 * again so no periodic thread outlives it.  Sleeps are ~1 s (the
 * interval is configurable, the default 5 s is not needed here).
 */

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/main_options.hpp>
#include <spdlog/async.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// The whole file as one string ("" when it cannot be read).
[[nodiscard]] std::string log_flush_read_file(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// Poll @p path until it contains @p needle or @p timeout elapses.
[[nodiscard]] bool wait_for_text(const std::filesystem::path& path,
                                 std::string_view needle,
                                 std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    if (log_flush_read_file(path).contains(needle)) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {25});
  }
}

/// Install an async default logger writing only to @p path, the way
/// `setup_file_logging` builds `gtopt_N.log` (stdio-buffered file sink,
/// spdlog thread pool, overrun_oldest).
std::shared_ptr<spdlog::logger> install_file_logger(
    const std::filesystem::path& path)
{
  install_async_default_logger();  // makes sure the thread pool exists
  auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
      path.string(), /*truncate=*/true);
  auto logger = std::make_shared<spdlog::async_logger>(
      "gtopt_log_flush_test",
      std::move(sink),
      spdlog::thread_pool(),
      spdlog::async_overflow_policy::overrun_oldest);
  logger->set_level(spdlog::level::info);
  spdlog::set_default_logger(logger);
  return logger;
}

/// Removes the test's log dir at scope exit, after the default logger is
/// back on a console sink.  Declared right after the dir (before any
/// logger handle), so it runs last: Windows cannot delete a log file
/// that a file sink still holds open, so the file loggers must be gone
/// first.  The async pool may hold the last reference for a moment, so
/// the removal retries briefly.  POSIX: same result, first try.
class LogFlushDirGuard
{
public:
  explicit LogFlushDirGuard(std::filesystem::path dir)
      : m_dir_(std::move(dir))
  {
  }
  LogFlushDirGuard(const LogFlushDirGuard&) = delete;
  LogFlushDirGuard(LogFlushDirGuard&&) = delete;
  LogFlushDirGuard& operator=(const LogFlushDirGuard&) = delete;
  LogFlushDirGuard& operator=(LogFlushDirGuard&&) = delete;
  ~LogFlushDirGuard()
  {
    spdlog::set_default_logger(std::make_shared<spdlog::logger>(
        "gtopt_log_flush_console",
        std::make_shared<spdlog::sinks::stderr_color_sink_mt>()));
    constexpr int attempts = 40;
    for (int i = 0; i < attempts; ++i) {
      std::error_code ec;
      std::filesystem::remove_all(m_dir_, ec);
      if (!ec) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {50});
    }
  }

private:
  std::filesystem::path m_dir_;
};

/// Parse @p args with the gtopt CLI description.
[[nodiscard]] MainOptions log_flush_parse_cli(
    const std::vector<std::string>& args)
{
  const auto desc = make_options_description();
  po::variables_map vm;
  po::store(po::command_line_parser(args).options(desc), vm);
  po::notify(vm);
  return parse_main_options(vm, {});
}

}  // namespace

TEST_CASE("log flush - interval accessors and option parsing")  // NOLINT
{
  SUBCASE("default constant is 5 s")
  {
    CHECK(default_log_flush_interval_s == doctest::Approx(5.0));
  }

  SUBCASE("positive interval enables, zero / negative / NaN disable")
  {
    configure_log_flush(1.5);
    CHECK(log_flush_enabled());
    CHECK(log_flush_interval() == doctest::Approx(1.5));

    configure_log_flush(0.0);
    CHECK_FALSE(log_flush_enabled());
    CHECK(log_flush_interval() == doctest::Approx(0.0));

    configure_log_flush(-3.0);
    CHECK_FALSE(log_flush_enabled());

    configure_log_flush(std::numeric_limits<double>::quiet_NaN());
    CHECK_FALSE(log_flush_enabled());
  }

  SUBCASE("--log-flush-interval reaches MainOptions")
  {
    const auto unset = log_flush_parse_cli({});
    CHECK_FALSE(unset.log_flush_interval.has_value());

    const auto two = log_flush_parse_cli({"--log-flush-interval", "2.5"});
    CHECK(two.log_flush_interval.value_or(-1.0) == doctest::Approx(2.5));

    const auto off = log_flush_parse_cli({"--log-flush-interval", "0"});
    CHECK(off.log_flush_interval.value_or(-1.0) == doctest::Approx(0.0));
  }

  configure_log_flush(0.0);
}

TEST_CASE("log flush - info line on disk after the interval")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_flush_periodic");
  const LogFlushDirGuard dir_guard {dir};
  const auto path = dir / "gtopt_1.log";
  const auto logger = install_file_logger(path);

  configure_log_flush(1.0);
  CHECK(logger->flush_level() == spdlog::level::warn);

  spdlog::info("periodic-flush-marker-756");
  // No flush call: only the periodic flusher (1 s) can put it on disk.
  CHECK(wait_for_text(
      path, "periodic-flush-marker-756", std::chrono::milliseconds {4000}));

  configure_log_flush(0.0);
}

TEST_CASE("log flush - warn line on disk immediately")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_flush_warn");
  const LogFlushDirGuard dir_guard {dir};
  const auto path = dir / "gtopt_1.log";
  install_file_logger(path);

  // A long interval: only flush_on(warn) can explain an early write.
  configure_log_flush(60.0);

  spdlog::info("info-before-warn-756");
  spdlog::warn("warn-flush-marker-756");
  // The async backend writes + flushes right after the warn; allow
  // only the queue hand-off time, far below the 60 s interval.
  CHECK(wait_for_text(
      path, "warn-flush-marker-756", std::chrono::milliseconds {2000}));
  // flush() writes every buffered line, not just the warn.
  CHECK(log_flush_read_file(path).contains("info-before-warn-756"));

  configure_log_flush(0.0);
}

TEST_CASE("log flush - phase boundary flush when enabled")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_flush_phase");
  const LogFlushDirGuard dir_guard {dir};
  const auto path = dir / "gtopt_1.log";
  install_file_logger(path);

  configure_log_flush(60.0);
  spdlog::info("phase-boundary-marker-756");
  flush_log_phase_boundary();
  CHECK(wait_for_text(
      path, "phase-boundary-marker-756", std::chrono::milliseconds {2000}));

  configure_log_flush(0.0);
}

TEST_CASE("log flush - interval 0 disables the periodic flush")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_flush_off");
  const LogFlushDirGuard dir_guard {dir};
  const auto path = dir / "gtopt_1.log";
  const auto logger = install_file_logger(path);

  configure_log_flush(0.0);
  CHECK_FALSE(log_flush_enabled());
  CHECK(logger->flush_level() == spdlog::level::off);

  spdlog::info("disabled-flush-marker-756");
  spdlog::warn("disabled-warn-marker-756");
  flush_log_phase_boundary();  // a no-op while disabled
  // Past a would-be 1 s interval: nothing flushed the short lines out of
  // the stdio buffer.
  std::this_thread::sleep_for(std::chrono::milliseconds {1500});
  const auto before = log_flush_read_file(path);
  CHECK_FALSE(before.contains("disabled-flush-marker-756"));
  CHECK_FALSE(before.contains("disabled-warn-marker-756"));

  // An explicit flush still works (the old behaviour).
  flush_default_logger_best_effort();
  CHECK(wait_for_text(
      path, "disabled-flush-marker-756", std::chrono::milliseconds {2000}));
}

TEST_CASE("log flush - retarget follows a replaced logger")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_flush_retarget");
  const LogFlushDirGuard dir_guard {dir};
  const auto path_a = dir / "a.log";
  const auto path_b = dir / "b.log";
  install_file_logger(path_a);

  SUBCASE("enabled: the new logger gets flush_on(warn) and the timer")
  {
    configure_log_flush(1.0);
    const auto logger_b = install_file_logger(path_b);
    CHECK(logger_b->flush_level() == spdlog::level::off);
    log_flush_retarget(logger_b);
    CHECK(logger_b->flush_level() == spdlog::level::warn);

    spdlog::info("retarget-marker-756");
    CHECK(wait_for_text(
        path_b, "retarget-marker-756", std::chrono::milliseconds {4000}));
  }

  SUBCASE("disabled: retarget leaves the logger alone")
  {
    configure_log_flush(0.0);
    const auto logger_b = install_file_logger(path_b);
    log_flush_retarget(logger_b);
    CHECK(logger_b->flush_level() == spdlog::level::off);
  }

  configure_log_flush(0.0);
}

TEST_CASE("log flush - stop wakes a long wait, restart flushes")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_flush_restart");
  const LogFlushDirGuard dir_guard {dir};
  const auto path = dir / "gtopt_1.log";
  install_file_logger(path);

  // The flusher thread sits in a 60 s wait: stopping it must wake it at
  // once (flag + notify), not after the interval.
  configure_log_flush(60.0);
  const auto t0 = std::chrono::steady_clock::now();
  configure_log_flush(0.0);
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds {5});
  CHECK_FALSE(log_flush_enabled());

  // A stopped flusher starts again on the next positive interval.
  configure_log_flush(1.0);
  spdlog::info("restart-flush-marker-756");
  CHECK(wait_for_text(
      path, "restart-flush-marker-756", std::chrono::milliseconds {4000}));
  configure_log_flush(0.0);
}

// Windows exit-hang regression (run 48509179894): the flusher is a
// function-local static, so a run that leaves it running is stopped by
// its destructor from the CRT exit handlers.  Its stop used to go through
// std::jthread / stop_token, whose libstdc++ semaphore lazily builds a
// static waiter table; first touched at exit on MinGW, that deadlocked
// against the CRT onexit lock and the process never ended.  This case
// deliberately leaves the flusher running (as gtopt_main does) so that
// under ctest (one process per test case) the exit path is exercised,
// with no other atomic wait before it.
TEST_CASE("log flush - left running for the exit-time destructor")  // NOLINT
{
  configure_log_flush(60.0);
  CHECK(log_flush_enabled());
}
