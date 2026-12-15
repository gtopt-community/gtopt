// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_logging_robust.cpp
 * @brief Logging can neither crash nor hang gtopt
 * @date      2026-12-11
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Failing sinks (/dev/full, a throwing sink, EPIPE, a pipe nobody reads,
 * a sink that never returns), unusable log paths, format errors,
 * bad_alloc, recursion and an injected thread-pool failure: every case
 * checks that the producer returns within a bound, that nothing escapes
 * and that the failure was counted.
 *
 * Cases that stall a sink for good run in a fork()ed child with its own
 * worker (`restart_log_thread_pool_after_fork`) and a parent-side
 * timeout; those start threads after a multi-threaded fork, which
 * ThreadSanitizer refuses (exit 66), so they are skipped under TSan.
 * POSIX only (fork, pipes, signals).
 */

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <fcntl.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/logging.hpp>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

#ifdef __SANITIZE_THREAD__
constexpr bool k_log_robust_tsan = true;
#elifdef __has_feature
#  if __has_feature(thread_sanitizer)
constexpr bool k_log_robust_tsan = true;
#  else
constexpr bool k_log_robust_tsan = false;
#  endif
#else
constexpr bool k_log_robust_tsan = false;
#endif

/// A value whose formatting throws (bad_alloc or a non-std exception).
struct LogRobustThrowingArg
{
  bool non_std {false};
};

}  // namespace

template<>
struct std::formatter<LogRobustThrowingArg>
{
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }

  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  auto format(const LogRobustThrowingArg& arg,
              std::format_context& /*ctx*/) const
      -> std::format_context::iterator
  {
    if (arg.non_std) {
      throw 42;  // NOLINT(bugprone-std-exception-baseclass)
    }
    throw std::bad_alloc {};
  }
};

namespace
{

/// Records lines; each sink call can be made to stall until `release`
/// (or forever when nobody releases it) or to throw.
class LogRobustSink final : public spdlog::sinks::base_sink<std::mutex>
{
public:
  enum class Mode : std::uint8_t
  {
    record,
    stall_log,
    stall_flush,
    throw_std,
    throw_other,
  };

  explicit LogRobustSink(Mode mode)
      : m_mode_(mode)
  {
  }

  void release()
  {
    {
      const std::scoped_lock lock(m_gate_mutex_);
      m_released_ = true;
    }
    m_gate_cv_.notify_all();
  }

  [[nodiscard]] std::vector<std::string> lines() const
  {
    const std::scoped_lock lock(m_record_mutex_);
    return m_lines_;
  }

protected:
  void sink_it_(const spdlog::details::log_msg& msg) override
  {
    switch (m_mode_) {
      case Mode::stall_log:
        wait_gate();
        break;
      case Mode::throw_std:
        throw std::runtime_error("log robust: sink write failed");
      case Mode::throw_other:
        throw 7;  // NOLINT(bugprone-std-exception-baseclass)
      case Mode::record:
      case Mode::stall_flush:
        break;
    }
    const std::scoped_lock lock(m_record_mutex_);
    m_lines_.emplace_back(msg.payload.data(), msg.payload.size());
  }

  void flush_() override
  {
    if (m_mode_ == Mode::stall_flush) {
      wait_gate();
    }
  }

private:
  void wait_gate()
  {
    std::unique_lock lock(m_gate_mutex_);
    m_gate_cv_.wait(lock, [this] { return m_released_; });
  }

  Mode m_mode_;
  std::mutex m_gate_mutex_;
  std::condition_variable m_gate_cv_;
  bool m_released_ {false};
  mutable std::mutex m_record_mutex_;
  std::vector<std::string> m_lines_;
};

/// A sink whose every write logs into the default logger it belongs to
/// and then throws an exception whose message logs again.
class LogRobustRecursiveSink final : public spdlog::sinks::sink
{
public:
  void log(const spdlog::details::log_msg& /*msg*/) override
  {
    calls.fetch_add(1);
    SPDLOG_ERROR("log robust: nested line from inside a sink");
    throw std::runtime_error("log robust: recursive sink");
  }
  void flush() override {}
  void set_pattern(const std::string& /*pattern*/) override {}
  void set_formatter(std::unique_ptr<spdlog::formatter> /*f*/) override {}

  std::atomic<int> calls {0};
};

[[nodiscard]] std::string log_robust_read(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::size_t log_robust_count(std::string_view text,
                                           std::string_view needle)
{
  std::size_t n = 0;
  for (auto pos = text.find(needle); pos != std::string_view::npos;
       pos = text.find(needle, pos + needle.size()))
  {
    ++n;
  }
  return n;
}

/// The fallback fd redirected to a file for the scope of a test.
class LogRobustFallbackFile
{
public:
  explicit LogRobustFallbackFile(std::filesystem::path path)
      : m_path_(std::move(path))
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
      , m_fd_(::open(
            m_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600))
  {
    REQUIRE(m_fd_ >= 0);
    set_log_fallback_fd(m_fd_);
  }
  LogRobustFallbackFile(const LogRobustFallbackFile&) = delete;
  LogRobustFallbackFile(LogRobustFallbackFile&&) = delete;
  LogRobustFallbackFile& operator=(const LogRobustFallbackFile&) = delete;
  LogRobustFallbackFile& operator=(LogRobustFallbackFile&&) = delete;
  ~LogRobustFallbackFile()
  {
    set_log_fallback_fd(2);
    std::ignore = ::close(m_fd_);
  }

  [[nodiscard]] std::string text() const { return log_robust_read(m_path_); }

private:
  std::filesystem::path m_path_;
  int m_fd_;
};

/// Run @p body in a fork()ed child; its exit status, 128 + signal, or -1
/// when it did not end within @p limit (it is then SIGKILLed).
template<typename F>
int log_robust_run_in_child(F&& body, std::chrono::seconds limit)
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
  REQUIRE(pid > 0);
  const auto deadline = std::chrono::steady_clock::now() + limit;
  int status = 0;
  for (;;) {
    const auto r = ::waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      std::ignore = ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0) {}
      return -1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return WEXITSTATUS(status);
}

[[nodiscard]] double log_robust_seconds_since(
    std::chrono::steady_clock::time_point t0)
{
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
      .count();
}

/// In a child: a fresh worker, fallback to /dev/null, no core files.
[[nodiscard]] bool log_robust_child_setup()
{
  struct rlimit no_core {};
  std::ignore = ::setrlimit(RLIMIT_CORE, &no_core);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int devnull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
  set_log_fallback_fd(devnull);
  reset_log_flush_no_wait_mode();
  return restart_log_thread_pool_after_fork();
}

/// In a child: the default logger over @p sinks, flush_on(off).
void log_robust_child_logger(const std::vector<spdlog::sink_ptr>& sinks,
                             LogAsyncPolicy policy)
{
  install_default_logger(make_gtopt_logger(sinks, policy, spdlog::level::info));
  spdlog::default_logger_raw()->flush_on(spdlog::level::off);
}

/// In a child: a flood through the default logger (macros).
void log_robust_flood(int lines, int warn_stride)
{
  for (int i = 0; i < lines; ++i) {
    if (i % warn_stride == warn_stride - 1) {
      SPDLOG_WARN("robust-warn {}", i);
    } else {
      SPDLOG_INFO("robust-info {}", i);
    }
  }
  SPDLOG_ERROR("robust-error last");
}

}  // namespace

// ── never blocks ──────────────────────────────────────────────────────

// NOLINTNEXTLINE
TEST_CASE("log robust - nonblocking flood never waits for a stalled sink")
{
  const auto dir = test::unique_test_dir("log_robust_flood");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  const auto sink =
      std::make_shared<LogRobustSink>(LogRobustSink::Mode::stall_log);
  auto logger =
      std::make_shared<GtoptAsyncLogger>("log_robust_flood",
                                         std::vector<spdlog::sink_ptr> {sink},
                                         LogAsyncPolicy::nonblocking);
  logger->set_level(spdlog::level::trace);
  const auto before = log_health();

  constexpr int total = 100000;
  constexpr int stride = 1000;
  constexpr int warnings = total / stride;
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < total; ++i) {
    if (i % stride == stride - 1) {
      logger->warn("robust-flood-warn {}", i);
    } else {
      logger->info("robust-flood-info {}", i);
    }
  }
  // The sink never wrote a line yet: the producer did not wait for it.
  CHECK(log_robust_seconds_since(t0) < 20.0);
  CHECK(sink->lines().empty());

  const auto after = log_health();
  CHECK(after.dropped > before.dropped);
  CHECK(after.fallback > before.fallback);
  CHECK(after.lost == before.lost);

  sink->release();
  reset_log_flush_no_wait_mode();
  REQUIRE(flush_logger_and_wait(*logger, std::chrono::seconds {60}));

  // Every warning is in the sink or on the fallback fd, in order.
  const auto in_sink = sink->lines();
  const auto stderr_text = fallback.text();
  int expected = stride - 1;
  for (int w = 0; w < warnings; ++w, expected += stride) {
    const auto line = std::format("robust-flood-warn {}", expected);
    const bool queued = std::ranges::find(in_sink, line) != in_sink.end();
    const bool redirected =
        stderr_text.contains(std::format("gtopt: [warning] {}\n", line));
    CHECK((queued || redirected));
  }
  CHECK(log_robust_count(stderr_text, "gtopt: [warning] robust-flood-warn ")
        == after.fallback - before.fallback);
}

// NOLINTNEXTLINE
TEST_CASE("log robust - concurrent nonblocking producers keep warnings")
{
  const auto dir = test::unique_test_dir("log_robust_concurrent");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  const auto sink =
      std::make_shared<LogRobustSink>(LogRobustSink::Mode::stall_log);
  auto logger =
      std::make_shared<GtoptAsyncLogger>("log_robust_concurrent",
                                         std::vector<spdlog::sink_ptr> {sink},
                                         LogAsyncPolicy::nonblocking);
  constexpr int producers = 4;
  constexpr int total = 40000;
  constexpr int stride = 500;

  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::thread> threads;
  threads.reserve(producers);
  for (int p = 0; p < producers; ++p) {
    threads.emplace_back(
        [&, p]
        {
          for (int i = 0; i < total; ++i) {
            if (i % stride == stride - 1) {
              logger->warn("robust-cc-warn p{} i{}", p, i);
            } else {
              logger->info("robust-cc-info p{} i{}", p, i);
            }
          }
        });
  }
  for (auto& t : threads) {
    t.join();
  }
  CHECK(log_robust_seconds_since(t0) < 30.0);
  sink->release();
  reset_log_flush_no_wait_mode();
  REQUIRE(flush_logger_and_wait(*logger, std::chrono::seconds {60}));

  const auto in_sink = sink->lines();
  const auto stderr_text = fallback.text();
  for (int p = 0; p < producers; ++p) {
    for (int i = stride - 1; i < total; i += stride) {
      const auto line = std::format("robust-cc-warn p{} i{}", p, i);
      const bool kept = std::ranges::find(in_sink, line) != in_sink.end()
          || stderr_text.contains(line + "\n");
      CHECK(kept);
    }
  }
}

// NOLINTNEXTLINE
TEST_CASE("log robust - contended fallback writes wait instead of dropping")
{
  // Regression for bb6e723d23: log_fallback_write used to give up after a
  // 2 ms try_lock deadline, so contended writers dropped lines.  Many
  // threads writing near-maximal lines at once must all succeed, and every
  // line must land whole (the lock keeps writes from interleaving).
  const auto dir = test::unique_test_dir("log_robust_fallback_contention");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  constexpr int writers = 16;
  constexpr int per_writer = 200;
  constexpr std::size_t pad = 3800;

  std::atomic<int> refused {0};
  std::vector<std::thread> threads;
  threads.reserve(writers);
  for (int w = 0; w < writers; ++w) {
    threads.emplace_back(
        [&, w]
        {
          for (int i = 0; i < per_writer; ++i) {
            const auto line = std::format(
                "fb-contend w{} i{} {}\n", w, i, std::string(pad, 'x'));
            if (!log_fallback_write(line)) {
              refused.fetch_add(1, std::memory_order_relaxed);
            }
          }
        });
  }
  for (auto& t : threads) {
    t.join();
  }
  CHECK(refused.load() == 0);

  const auto text = fallback.text();
  int whole = 0;
  for (int w = 0; w < writers; ++w) {
    for (int i = 0; i < per_writer; ++i) {
      const auto line =
          std::format("fb-contend w{} i{} {}\n", w, i, std::string(pad, 'x'));
      if (text.contains(line)) {
        ++whole;
      }
    }
  }
  CHECK(whole == writers * per_writer);
}

// NOLINTNEXTLINE
TEST_CASE("log robust - a sink that never returns cannot hang the run")
{
  if (k_log_robust_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  // The whole exit sequence of a run, with the only sink stuck for good:
  // every producer and every flush returns within its bound.
  const int rc = log_robust_run_in_child(
      []
      {
        if (!log_robust_child_setup()) {
          return 10;
        }
        const auto sink =
            std::make_shared<LogRobustSink>(LogRobustSink::Mode::stall_log);
        log_robust_child_logger({sink}, LogAsyncPolicy::nonblocking);
        configure_log_flush(0.05);  // periodic flusher + flush_on(warn)
        install_log_crash_flush();

        const auto t0 = std::chrono::steady_clock::now();
        log_robust_flood(150000, 1000);
        if (log_robust_seconds_since(t0) > 20.0) {
          return 11;
        }
        // phase boundary: bounded, then no-wait mode
        const auto t1 = std::chrono::steady_clock::now();
        flush_log_phase_boundary();
        if (log_robust_seconds_since(t1)
            > (log_phase_flush_timeout.count() / 1000.0) + 3.0)
        {
          return 12;
        }
        if (!log_flush_no_wait_mode()) {
          return 13;
        }
        // exit flush: no wait at all now
        const auto t2 = std::chrono::steady_clock::now();
        flush_default_logger_best_effort();
        if (log_robust_seconds_since(t2) > 2.0) {
          return 14;
        }
        // the crash flush is bounded too
        const auto t3 = std::chrono::steady_clock::now();
        std::ignore = log_crash_flush_signal_safe(log_crash_flush_timeout);
        if (log_robust_seconds_since(t3) > 4.0) {
          return 15;
        }
        // stop the periodic flusher: bounded
        const auto t4 = std::chrono::steady_clock::now();
        configure_log_flush(0.0);
        if (log_robust_seconds_since(t4) > 5.0) {
          return 16;
        }
        const auto health = report_log_health();
        if (health.dropped == 0 || health.flush_timeouts == 0) {
          return 17;
        }
        if (health.fallback + health.lost == 0) {
          return 18;
        }
        // dropping the logger never joins the stuck worker
        const auto t5 = std::chrono::steady_clock::now();
        spdlog::set_default_logger(
            std::make_shared<spdlog::logger>("log_robust_after"));
        release_retired_loggers();
        if (log_robust_seconds_since(t5) > 2.0) {
          return 19;
        }
        ::_exit(0);
        return 0;
      },
      std::chrono::seconds {90});
  CHECK(rc == 0);
}

TEST_CASE("log robust - stdout is a pipe nobody reads")  // NOLINT
{
  if (k_log_robust_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  const int rc = log_robust_run_in_child(
      []
      {
        std::array<int, 2> fds {-1, -1};
        if (::pipe(fds.data()) != 0) {
          return 20;
        }
        // stdout and stderr: the write end; the read end stays open and
        // is never read, so the pipe fills and writes block.
        std::ignore = ::dup2(fds[1], 1);
        std::ignore = ::dup2(fds[1], 2);
        if (!log_robust_child_setup()) {
          return 21;
        }
        set_log_fallback_fd(2);  // the full pipe too
        log_robust_child_logger(
            {std::make_shared<spdlog::sinks::stdout_sink_mt>()},
            LogAsyncPolicy::nonblocking);
        const auto t0 = std::chrono::steady_clock::now();
        log_robust_flood(200000, 500);
        if (log_robust_seconds_since(t0) > 20.0) {
          return 22;
        }
        flush_default_logger_best_effort(std::chrono::milliseconds {500});
        flush_default_logger_best_effort();
        if (log_robust_seconds_since(t0) > 30.0) {
          return 23;
        }
        const auto health = log_health();
        if (health.dropped == 0) {
          return 24;
        }
        // stderr is full as well: warnings counted as lost, not hung
        if (health.lost == 0) {
          return 25;
        }
        ::_exit(0);
        return 0;
      },
      std::chrono::seconds {90});
  CHECK(rc == 0);
}

TEST_CASE("log robust - closed stdout (EPIPE) does not kill the run")  // NOLINT
{
  if (k_log_robust_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  for (const auto policy : {LogAsyncPolicy::nonblocking, LogAsyncPolicy::sync})
  {
    const int rc = log_robust_run_in_child(
        [policy]
        {
          // Default SIGPIPE: install_log_error_handler must ignore it.
          std::ignore = ::signal(SIGPIPE, SIG_DFL);
          install_log_error_handler();
          std::array<int, 2> fds {-1, -1};
          if (::pipe(fds.data()) != 0) {
            return 30;
          }
          std::ignore = ::close(fds[0]);  // nobody will ever read
          std::ignore = ::dup2(fds[1], 1);
          std::ignore = ::dup2(fds[1], 2);
          if (!log_robust_child_setup()) {
            return 31;
          }
          set_log_fallback_fd(2);
          log_robust_child_logger(
              {std::make_shared<spdlog::sinks::stdout_sink_mt>()}, policy);
          log_robust_flood(20000, 100);
          flush_default_logger_best_effort(std::chrono::seconds {2});
          SPDLOG_CRITICAL("still alive after EPIPE");
          ::_exit(0);
          return 0;
        },
        std::chrono::seconds {60});
    CHECK(rc == 0);
  }
}

TEST_CASE("log robust - crash flush with a stalled sink is bounded")  // NOLINT
{
  if (k_log_robust_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  const auto t0 = std::chrono::steady_clock::now();
  const int rc = log_robust_run_in_child(
      []
      {
        if (!log_robust_child_setup()) {
          return 40;
        }
        struct sigaction dfl {};
        dfl.sa_handler =
            SIG_DFL;  // NOLINT(cppcoreguidelines-pro-type-union-access)
        std::ignore = ::sigemptyset(&dfl.sa_mask);
        std::ignore = ::sigaction(SIGABRT, &dfl, nullptr);
        std::set_terminate([] { std::abort(); });
        const auto sink =
            std::make_shared<LogRobustSink>(LogRobustSink::Mode::stall_log);
        log_robust_child_logger({sink}, LogAsyncPolicy::nonblocking);
        install_log_crash_flush();
        log_robust_flood(5000, 100);
        std::terminate();  // the terminate handler flushes, bounded
        return 41;
      },
      std::chrono::seconds {60});
  CHECK(rc == 128 + SIGABRT);
  // two bounded waits at most (flusher + handler), far below the limit
  CHECK(log_robust_seconds_since(t0) < 30.0);
}

// NOLINTNEXTLINE
TEST_CASE("log robust - sync policy: a stuck periodic flush stops bounded")
{
  if (k_log_robust_tsan) {
    MESSAGE("skipped under ThreadSanitizer (threads after fork)");
    return;
  }
  const int rc = log_robust_run_in_child(
      []
      {
        if (!log_robust_child_setup()) {
          return 50;
        }
        const auto sink =
            std::make_shared<LogRobustSink>(LogRobustSink::Mode::stall_flush);
        log_robust_child_logger({sink}, LogAsyncPolicy::sync);
        SPDLOG_INFO("before the stuck flush");
        const auto errors_before = log_health().errors;
        configure_log_flush(0.02);
        // the flusher thread is now stuck in sink->flush()
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        const auto t0 = std::chrono::steady_clock::now();
        configure_log_flush(0.0);
        if (log_robust_seconds_since(t0) > 6.0) {
          return 51;
        }
        if (log_health().errors <= errors_before) {
          return 52;  // the "left behind" notice is counted
        }
        ::_exit(0);
        return 0;
      },
      std::chrono::seconds {60});
  CHECK(rc == 0);
}

// ── never crashes ─────────────────────────────────────────────────────

TEST_CASE("log robust - /dev/full: ENOSPC is counted, never thrown")  // NOLINT
{
#ifndef __linux__
  MESSAGE("/dev/full is Linux only");
#else
  const auto dir = test::unique_test_dir("log_robust_devfull");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  for (const auto policy : {LogAsyncPolicy::sync, LogAsyncPolicy::nonblocking})
  {
    const auto before = log_health().errors;
    std::shared_ptr<spdlog::logger> logger;
    REQUIRE_NOTHROW(
        logger = make_gtopt_logger(
            {std::make_shared<spdlog::sinks::basic_file_sink_mt>("/dev/full")},
            policy,
            spdlog::level::info));
    CHECK_NOTHROW(
        [&]
        {
          for (int i = 0; i < 20000; ++i) {
            logger->info("robust-devfull line {} {}", i, std::string(64, 'x'));
          }
          logger->error("robust-devfull last");
          logger->flush();
        }());
    std::ignore = flush_logger_and_wait(*logger, std::chrono::seconds {30});
    CHECK(log_health().errors > before);
  }
#endif
}

TEST_CASE("log robust - a throwing sink never takes the run down")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_robust_throwing");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  for (const auto mode :
       {LogRobustSink::Mode::throw_std, LogRobustSink::Mode::throw_other})
  {
    for (const auto policy :
         {LogAsyncPolicy::sync, LogAsyncPolicy::nonblocking})
    {
      const auto bad = std::make_shared<LogRobustSink>(mode);
      const auto good =
          std::make_shared<LogRobustSink>(LogRobustSink::Mode::record);
      install_default_logger(
          make_gtopt_logger({bad, good}, policy, spdlog::level::info));
      const auto before = log_health().errors;
      CHECK_NOTHROW(
          [&]
          {
            for (int i = 0; i < 100; ++i) {
              SPDLOG_WARN("robust-throwing {}", i);
            }
            spdlog::default_logger_raw()->flush();
          }());
      REQUIRE(flush_default_logger_and_wait(std::chrono::seconds {30}));
      // the failing sink does not starve the next one
      CHECK(good->lines().size() == 100);
      CHECK(log_health().errors >= before + 100);
    }
  }
}

// NOLINTNEXTLINE
TEST_CASE("log robust - error handler and sink recursion are bounded")
{
  const auto dir = test::unique_test_dir("log_robust_recursion");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  const auto sink = std::make_shared<LogRobustRecursiveSink>();
  install_default_logger(
      make_gtopt_logger({sink}, LogAsyncPolicy::sync, spdlog::level::info));
  const auto before = log_health().errors;
  CHECK_NOTHROW(SPDLOG_ERROR("robust-recursion start"));
  // bounded: the depth limit stops the sink logging into itself
  CHECK(sink->calls.load() >= 2);
  CHECK(sink->calls.load() <= 64);
  CHECK(log_health().errors > before);

  // note_log_error never recurses into logging, from any depth
  for (int i = 0; i < 1000; ++i) {
    note_log_error("robust-recursion direct note");
  }
  CHECK(log_health().errors >= before + 1000);
  // and the notices are rate-limited (one per 10 s at most)
  CHECK(log_robust_count(fallback.text(), "robust-recursion direct note") <= 1);
}

// NOLINTNEXTLINE
TEST_CASE("log robust - format errors, braces, bad UTF-8, huge lines")
{
  const auto dir = test::unique_test_dir("log_robust_format");
  const auto path = dir / "gtopt_1.log";
  install_default_logger(make_gtopt_logger(
      {std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.string(),
                                                           /*truncate=*/true)},
      LogAsyncPolicy::sync,
      spdlog::level::info));

  SUBCASE("user names with braces are data, not a format")
  {
    const std::string name = "gen{0}{:x}{}{{";
    CHECK_NOTHROW(SPDLOG_WARN("element '{}' ok", name));
    CHECK_NOTHROW(GTOPT_LOG(spdlog::level::warn, "element '{}' ok", name));
    CHECK_NOTHROW(SPDLOG_WARN(name));  // a plain string: logged verbatim
    spdlog::default_logger_raw()->flush();
    const auto text = log_robust_read(path);
    CHECK(log_robust_count(text, "gen{0}{:x}{}{{") == 3);
  }

#if defined(__cpp_lib_format) && __cpp_lib_format >= 202311L
  SUBCASE("a runtime format string with too few arguments")
  {
    const auto before = log_health();
    CHECK_NOTHROW(SPDLOG_WARN(std::runtime_format("bad {} {} {}"), 1));
    CHECK_NOTHROW(
        GTOPT_LOG(spdlog::level::err, std::runtime_format("bad {:Q}"), 1));
    const auto after = log_health();
    CHECK(after.errors + after.dropped_calls
          >= before.errors + before.dropped_calls + 2);
  }
#endif

  SUBCASE("invalid UTF-8 is written as bytes")
  {
    const std::string bad = "robust-utf8 \xff\xfe\xc3(\xa0";
    CHECK_NOTHROW(SPDLOG_ERROR("{}", bad));
    spdlog::default_logger_raw()->flush();
    CHECK(log_robust_read(path).contains("robust-utf8"));
  }

  SUBCASE("a huge line")
  {
    const std::string huge(std::size_t {8} * 1024 * 1024, 'h');
    CHECK_NOTHROW(SPDLOG_INFO("robust-huge {}", huge));
    spdlog::default_logger_raw()->flush();
    CHECK(log_robust_read(path).size() > huge.size());
    // the stderr fallback truncates, never allocates
    const LogRobustFallbackFile fallback {dir / "stderr.txt"};
    CHECK(log_fallback_write(huge));
    CHECK(fallback.text().size() <= 4000);
  }

  spdlog::set_default_logger(std::make_shared<spdlog::logger>("log_robust_x"));
  release_retired_loggers();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

namespace
{
/// noexcept caller: a throwing log call would std::terminate here.
[[nodiscard]] bool log_robust_noexcept_logs(bool non_std) noexcept
{
  SPDLOG_ERROR("robust-noexcept {}", LogRobustThrowingArg {.non_std = non_std});
  SPDLOG_WARN("robust-noexcept arg {}",
              [] -> int { throw std::bad_alloc {}; }());
  return true;
}
}  // namespace

TEST_CASE("log robust - bad_alloc and non-std throws in a log call")  // NOLINT
{
  install_default_logger(make_gtopt_logger(
      {std::make_shared<LogRobustSink>(LogRobustSink::Mode::record)},
      LogAsyncPolicy::sync,
      spdlog::level::info));
  const auto before = log_health();
  // formatter bad_alloc: spdlog's catch -> our handler (counted error)
  // argument bad_alloc: log_guarded (counted dropped call)
  CHECK(log_robust_noexcept_logs(/*non_std=*/false));
  // a non-std throw from the formatter: spdlog rethrows, log_guarded
  // drops it
  CHECK(log_robust_noexcept_logs(/*non_std=*/true));
  const auto after = log_health();
  CHECK(after.dropped_calls >= before.dropped_calls + 3);
  CHECK(after.errors + after.dropped_calls
        >= before.errors + before.dropped_calls + 4);
}

// ── unusable log paths ────────────────────────────────────────────────

// NOLINTNEXTLINE
TEST_CASE("log robust - log file that cannot be created falls back")
{
  const auto dir = test::unique_test_dir("log_robust_paths");

  SUBCASE("the log directory is a regular file")
  {
    const auto not_a_dir = dir / "plain_file";
    std::ofstream {not_a_dir} << "x";
    MainOptions opts;
    opts.log_directory = (not_a_dir / "logs").string();
    CHECK_NOTHROW(setup_file_logging(opts, /*suppress_stdout=*/true));
    // logging goes on (to stderr)
    CHECK_NOTHROW(SPDLOG_WARN("robust-paths after a failed log file"));
    CHECK(spdlog::default_logger_raw() != nullptr);
  }

  SUBCASE("the log directory is not writable")
  {
    if (::geteuid() == 0) {
      MESSAGE("skipped as root: permissions are not enforced");
      return;
    }
    const auto ro = dir / "read_only";
    std::filesystem::create_directories(ro);
    std::filesystem::permissions(ro,
                                 std::filesystem::perms::owner_read
                                     | std::filesystem::perms::owner_exec);
    MainOptions opts;
    opts.log_directory = ro.string();
    CHECK_NOTHROW(setup_file_logging(opts, /*suppress_stdout=*/false));
    CHECK_NOTHROW(SPDLOG_WARN("robust-paths read-only dir"));
    CHECK(std::filesystem::is_empty(ro));
    std::filesystem::permissions(ro, std::filesystem::perms::owner_all);
  }

  SUBCASE("the trace log path is a directory")
  {
    const auto trace_dir = dir / "trace_is_a_dir";
    std::filesystem::create_directories(trace_dir);
    MainOptions opts;
    opts.trace_log = trace_dir.string();
    const auto level = spdlog::default_logger_raw()->level();
    CHECK_NOTHROW(setup_trace_log_file(opts));
    CHECK(std::filesystem::is_directory(trace_dir));
    // tracing stayed off
    CHECK(spdlog::default_logger_raw()->level() == level);
  }

  SUBCASE("the trace log directory is missing and cannot be created")
  {
    const auto blocker = dir / "blocker";
    std::ofstream {blocker} << "x";
    MainOptions opts;
    opts.trace_log = (blocker / "sub" / "trace.log").string();
    CHECK_NOTHROW(setup_trace_log_file(opts));
  }

  spdlog::set_default_logger(std::make_shared<spdlog::logger>("log_robust_y"));
  release_retired_loggers();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// ── degraded set-up ───────────────────────────────────────────────────

TEST_CASE("log robust - thread pool failure falls back to sync")  // NOLINT
{
  const auto dir = test::unique_test_dir("log_robust_pool");
  const LogRobustFallbackFile fallback {dir / "stderr.txt"};
  set_log_thread_pool_failure_for_testing(/*fail=*/true);
  const auto before = log_health().errors;
  CHECK_FALSE(ensure_log_thread_pool());
  const auto sink =
      std::make_shared<LogRobustSink>(LogRobustSink::Mode::record);
  std::shared_ptr<spdlog::logger> logger;
  REQUIRE_NOTHROW(logger = make_gtopt_logger({sink},
                                             LogAsyncPolicy::nonblocking,
                                             spdlog::level::info));
  CHECK(logger_async_policy(logger.get()) == LogAsyncPolicy::sync);
  CHECK(logger->name() == log_sync_logger_name);
  logger->warn("robust-pool still logging");
  CHECK(sink->lines().size() == 1);
  CHECK(log_health().errors > before);

  // apply_log_async_policy degrades the default logger the same way
  CHECK_NOTHROW(apply_log_async_policy(LogAsyncPolicy::nonblocking));
  CHECK(spdlog::default_logger_raw() != nullptr);
  CHECK_NOTHROW(SPDLOG_WARN("robust-pool default logger"));

  set_log_thread_pool_failure_for_testing(/*fail=*/false);
  CHECK(ensure_log_thread_pool());
}

TEST_CASE("log robust - fallback writes never block")  // NOLINT
{
  SUBCASE("a full non-blocking pipe: refused at once")
  {
    std::array<int, 2> fds {-1, -1};
    REQUIRE(::pipe(fds.data()) == 0);
    // fill it
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    std::ignore = ::fcntl(fds[1], F_SETFL, O_NONBLOCK);
    const std::string chunk(4096, 'p');
    while (::write(fds[1], chunk.data(), chunk.size()) > 0) {}
    set_log_fallback_fd(fds[1]);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(log_fallback_write("gtopt: [warning] robust full pipe\n"));
    CHECK(log_robust_seconds_since(t0) < 1.0);
    set_log_fallback_fd(2);
    std::ignore = ::close(fds[0]);
    std::ignore = ::close(fds[1]);
  }

  SUBCASE("no fallback fd: counted, never written")
  {
    set_log_fallback_fd(-1);
    CHECK_FALSE(log_fallback_write("gtopt: [warning] nowhere\n"));
    set_log_fallback_fd(2);
  }
}
