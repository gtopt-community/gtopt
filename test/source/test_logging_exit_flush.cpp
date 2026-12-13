// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_logging_exit_flush.cpp
 * @brief     The log file keeps its last line on every exit path
 *: normal / error exit, exception, forced
 *            SIGTERM, `os`-mode SIGTERM, abort, std::terminate
 * @date      2026-12-11
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every case runs in a fork()ed child that gets its own async queue and
 * worker (`restart_log_thread_pool_after_fork`), logs a few thousand
 * lines plus one marker into a stdio-buffered file sink and then leaves
 * by the exit path under test — always WITHOUT static destruction
 * (`_exit`, a signal's default action), so nothing but gtopt's own flush
 * can have written the tail.  The parent checks the file.
 *
 * POSIX only (fork, signals).  The children start threads after a
 * multi-threaded fork, which ThreadSanitizer refuses (exit 66): those
 * cases are skipped under TSan; the crash reporter is not installed
 * under any sanitizer, so the abort case is skipped there too.
 */

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/exit_code.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/signal_manager.hpp>
#include <spdlog/sinks/basic_file_sink.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

#ifdef __SANITIZE_THREAD__
constexpr bool k_log_exit_tsan = true;
#elifdef __has_feature
#  if __has_feature(thread_sanitizer)
constexpr bool k_log_exit_tsan = true;
#  else
constexpr bool k_log_exit_tsan = false;
#  endif
#else
constexpr bool k_log_exit_tsan = false;
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool k_log_exit_sanitizer = true;
#elifdef __has_feature
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool k_log_exit_sanitizer = true;
#  else
constexpr bool k_log_exit_sanitizer = false;
#  endif
#else
constexpr bool k_log_exit_sanitizer = false;
#endif

#ifdef __linux__
constexpr bool k_log_exit_linux = true;
#else
constexpr bool k_log_exit_linux = false;
#endif

/// Lines logged before the marker.
constexpr int k_log_exit_lines = 3000;

/// Run @p body in a fork()ed child; its exit status, or 128 + signal.
/// The child never returns to doctest.
template<typename F>
int log_exit_run_in_child(F&& body)
{
  const pid_t pid = ::fork();
  if (pid == 0) {
    int code = 99;
    try {
      code = std::forward<F>(body)();
    } catch (...) {
      code = 98;
    }
    ::_exit(code);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {}
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return WEXITSTATUS(status);
}

/// In the child: a fresh queue + worker and an async file logger as the
/// default logger.
void log_exit_child_logger(const std::filesystem::path& path,
                           LogAsyncPolicy policy = LogAsyncPolicy::nonblocking)
{
  if (!restart_log_thread_pool_after_fork()) {
    ::_exit(97);
  }
  install_default_logger(make_gtopt_logger(
      {std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.string(),
                                                           /*truncate=*/true)},
      policy,
      spdlog::level::info));
  // No flush_on(warn) (set by the flush retarget when the parent enabled
  // --log-flush-interval): only the exit path under test may flush.
  spdlog::default_logger_raw()->flush_on(spdlog::level::off);
}

/// In the child: no core file for the deliberate crashes.
void log_exit_no_core()
{
  struct rlimit no_core {};
  std::ignore = ::setrlimit(RLIMIT_CORE, &no_core);
}

/// In the child: the lines, then the marker.
void log_exit_child_lines(std::string_view marker)
{
  for (int i = 0; i < k_log_exit_lines; ++i) {
    SPDLOG_INFO("exit-flush line {}", i);
  }
  SPDLOG_ERROR("{}", marker);
}

[[nodiscard]] std::string log_exit_read(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] int log_exit_count_lines(std::string_view text)
{
  int n = 0;
  constexpr std::string_view needle = "exit-flush line ";
  for (auto pos = text.find(needle); pos != std::string_view::npos;
       pos = text.find(needle, pos + needle.size()))
  {
    ++n;
  }
  return n;
}

/// Poll @p pred for up to 5 s (child side).
template<typename P>
bool log_exit_wait_for(const P& pred)
{
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds {5};
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  return pred();
}

[[noreturn]] void log_exit_child_exit(int code)
{
  ::_exit(code);
}

void log_exit_default_abort(int sig)
{
  struct sigaction dfl {};
  dfl.sa_handler = SIG_DFL;
  std::ignore = ::sigemptyset(&dfl.sa_mask);
  std::ignore = ::sigaction(sig, &dfl, nullptr);
}

}  // namespace

TEST_CASE("log exit flush - normal and error exits")  // NOLINT
{
  if (k_log_exit_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  const auto dir = test::unique_test_dir("log_exit_flush_normal");
  const auto path = dir / "gtopt_1.log";

  SUBCASE("normal exit: the CLI's final flush, then _exit")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          log_exit_child_logger(path);
          log_exit_child_lines("LAST-normal-exit");
          flush_default_logger_best_effort();
          ::_exit(0);
          return 0;
        });
    CHECK(rc == 0);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-normal-exit"));
  }

  SUBCASE("every async policy keeps the tail")
  {
    for (const auto policy : {LogAsyncPolicy::nonblocking,
                              LogAsyncPolicy::block,
                              LogAsyncPolicy::overrun_oldest,
                              LogAsyncPolicy::sync})
    {
      const int rc = log_exit_run_in_child(
          [&]
          {
            log_exit_child_logger(path, policy);
            log_exit_child_lines("LAST-policy-exit");
            flush_default_logger_best_effort();
            ::_exit(0);
            return 0;
          });
      CHECK(rc == 0);
      const auto text = log_exit_read(path);
      CHECK(text.contains("LAST-policy-exit"));
    }
  }

  SUBCASE("exception out of the run: the catch block's flush")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          log_exit_child_logger(path);
          try {
            log_exit_child_lines("LAST-before-exception");
            throw std::runtime_error("log-exit boom");
          } catch (const std::exception& ex) {
            // what gtopt_cli_main's catch does
            SPDLOG_CRITICAL("Exception: {}", ex.what());
            flush_default_logger_best_effort();
          }
          ::_exit(3);
          return 0;
        });
    CHECK(rc == 3);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-before-exception"));
    CHECK(text.contains("Exception: log-exit boom"));
  }

  SUBCASE("without a flush the tail is lost (the test is meaningful)")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          log_exit_child_logger(path);
          log_exit_child_lines("LAST-never-flushed");
          ::_exit(0);
          return 0;
        });
    CHECK(rc == 0);
    CHECK_FALSE(log_exit_read(path).contains("LAST-never-flushed"));
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("log exit flush - forked child without its own worker")  // NOLINT
{
  // No thread in the child: runs under TSan too.  The pool (and its
  // worker) exist in the parent only.
  REQUIRE(ensure_log_thread_pool());
  const int rc = log_exit_run_in_child(
      []
      {
        // The factory sees the inherited pool has no worker here and
        // degrades to a synchronous logger.
        if (logger_async_policy(make_gtopt_logger({},
                                                  LogAsyncPolicy::nonblocking,
                                                  spdlog::level::info)
                                    .get())
            != LogAsyncPolicy::sync)
        {
          return 6;
        }
        // An async logger on the inherited pool: waiting would never
        // end, so the flush must refuse at once.
        const auto logger =
            std::make_shared<GtoptAsyncLogger>("log_exit_no_worker",
                                               std::vector<spdlog::sink_ptr> {},
                                               LogAsyncPolicy::nonblocking);
        // warn+ cannot be queued here: it goes to the fallback fd (none
        // in this child, so it is counted as lost) and never blocks.
        set_log_fallback_fd(-1);
        const auto lost_before = log_health().lost;
        logger->warn("posted into a queue nobody drains");
        if (log_health().lost != lost_before + 1) {
          return 7;
        }
        const auto t0 = std::chrono::steady_clock::now();
        if (flush_logger_and_wait(*logger, std::chrono::seconds {30})) {
          return 1;
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds {2}) {
          return 2;
        }
        // No crash flusher in this process: the signal-safe call returns
        // at once as well.
        if (log_crash_flush_installed()) {
          return 3;
        }
        if (log_crash_flush_signal_safe(std::chrono::seconds {30})) {
          return 4;
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds {4}) {
          return 5;
        }
        return 0;
      });
  CHECK(rc == 0);
}

TEST_CASE("log exit flush - crash flusher, signals and terminate")  // NOLINT
{
  if (k_log_exit_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  if (!k_log_exit_linux) {
    MESSAGE("the crash flusher is Linux only");
    return;
  }
  const auto dir = test::unique_test_dir("log_exit_flush_crash");
  const auto path = dir / "gtopt_1.log";

  SUBCASE("log_crash_flush_signal_safe flushes through the flusher")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          log_exit_child_logger(path);
          install_log_crash_flush();
          if (!log_crash_flush_installed()) {
            return 10;
          }
          log_exit_child_lines("LAST-direct-crash-flush");
          if (!log_crash_flush_signal_safe(std::chrono::seconds {10})) {
            return 11;
          }
          ::_exit(0);
          return 0;
        });
    CHECK(rc == 0);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-direct-crash-flush"));
  }

  SUBCASE("SIGTERM x3 (forced exit) leaves the last line")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          ProcessControl::instance().reset_for_testing();
          // First: blocks the handled signals before any thread exists.
          SignalManager::start(SignalManager::Config {
              .mode = SignalHandling::graceful,
              .crash_reporters = false,
              .exit_fn = &log_exit_child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          log_exit_child_logger(path);
          install_log_crash_flush();
          log_exit_child_lines("LAST-before-sigterm");
          auto& pc = ProcessControl::instance();
          std::ignore = ::kill(::getpid(), SIGTERM);
          if (!log_exit_wait_for(
                  [&] { return pc.stop_level() == StopLevel::graceful; }))
          {
            return 20;
          }
          std::ignore = ::kill(::getpid(), SIGTERM);
          if (!log_exit_wait_for([&] { return pc.fast_stop_requested(); })) {
            return 21;
          }
          std::ignore = ::kill(::getpid(), SIGTERM);
          // The dispatcher flushes and calls exit_fn (_exit) itself.
          std::this_thread::sleep_for(std::chrono::seconds {20});
          return 22;
        });
    CHECK(rc == exit_code::forced_exit);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-before-sigterm"));
    // the dispatcher's own warning lines made it too
    CHECK(text.contains("SIGTERM received"));
  }

  SUBCASE("SIGTERM under signal_handling = os leaves the last line")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .mode = SignalHandling::os,
              .crash_reporters = false,
              .exit_fn = &log_exit_child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          log_exit_child_logger(path);
          install_log_crash_flush();
          log_exit_child_lines("LAST-before-os-sigterm");
          std::ignore = ::kill(::getpid(), SIGTERM);
          std::this_thread::sleep_for(std::chrono::seconds {20});
          return 30;
        });
    CHECK(rc == 128 + SIGTERM);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-before-os-sigterm"));
  }

  SUBCASE("abort: the crash reporter flushes before the core dump")
  {
    if (k_log_exit_sanitizer) {
      MESSAGE("skipped: the sanitizer runtime owns the crash handlers");
      return;
    }
    const int rc = log_exit_run_in_child(
        [&]
        {
          // doctest's own SIGABRT handler would keep the reporter out.
          log_exit_default_abort(SIGABRT);
          log_exit_no_core();
          ProcessControl::instance().reset_for_testing();
          SignalManager::start(SignalManager::Config {
              .mode = SignalHandling::graceful,
              .crash_reporters = true,
              .exit_fn = &log_exit_child_exit,
              .poll = std::chrono::milliseconds {20},
          });
          log_exit_child_logger(path);
          install_log_crash_flush();
          log_exit_child_lines("LAST-before-abort");
          std::abort();
          return 40;
        });
    CHECK(rc == 128 + SIGABRT);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-before-abort"));
  }

  SUBCASE("std::terminate: the terminate handler flushes")
  {
    const int rc = log_exit_run_in_child(
        [&]
        {
          log_exit_default_abort(SIGABRT);
          log_exit_no_core();
          // A plain previous handler, so nothing else of the parent's
          // runs in the child.
          std::set_terminate([] { std::abort(); });
          log_exit_child_logger(path);
          install_log_crash_flush();
          log_exit_child_lines("LAST-before-terminate");
          std::terminate();
          return 50;
        });
    CHECK(rc == 128 + SIGABRT);
    const auto text = log_exit_read(path);
    CHECK(log_exit_count_lines(text) == k_log_exit_lines);
    CHECK(text.contains("LAST-before-terminate"));
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
