/**
 * @file      log_flush.cpp
 * @brief     Keep the gtopt log file on disk during long runs
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <gtopt/log_flush.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

namespace
{

/// Periodic flusher of one logger, on a gtopt-owned thread (see the
/// header for why not `spdlog::flush_every`).  The thread starts on the
/// first positive interval and stops when the interval drops to zero.
///
/// The flusher is a function-local static, so a run that never sets the
/// interval back to zero stops it from the static destructor, i.e. from
/// the CRT's exit handlers.  The stop protocol is therefore a plain flag
/// + `std::condition_variable` + `std::thread::join`, never
/// `std::jthread::request_stop` with a `stop_token` wait: libstdc++
/// implements the latter with `std::counting_semaphore` (stop-callback
/// removal), whose atomic wait/notify lazily builds a function-local
/// static waiter table.  On Windows (MinGW/UCRT) the exit handlers run
/// under the CRT's onexit lock; when that static is first touched at
/// exit, the flusher thread blocks registering its destructor
/// (`_register_onexit_function` needs the onexit lock) while the main
/// thread waits for that static's initialisation: a deadlock (gdb of the
/// Windows run 48509179894, `gtopt_main - strict bound check ...`).
class LogFlusher
{
public:
  LogFlusher() = default;
  LogFlusher(const LogFlusher&) = delete;
  LogFlusher(LogFlusher&&) = delete;
  LogFlusher& operator=(const LogFlusher&) = delete;
  LogFlusher& operator=(LogFlusher&&) = delete;
  ~LogFlusher() { stop(); }

  void configure(std::chrono::milliseconds interval,
                 std::weak_ptr<spdlog::logger> target)
  {
    if (interval <= std::chrono::milliseconds::zero()) {
      {
        const std::scoped_lock lock(m_mutex_);
        m_target_ = std::move(target);
        m_interval_ = std::chrono::milliseconds::zero();
        ++m_generation_;
      }
      stop();
      return;
    }
    {
      const std::scoped_lock lock(m_mutex_);
      m_target_ = std::move(target);
      m_interval_ = interval;
      ++m_generation_;
      if (!m_thread_.joinable()) {
        m_stop_ = false;
        m_thread_ = std::thread {[this] { run(); }};
        return;
      }
    }
    m_cv_.notify_all();  // re-time the running thread
  }

  void retarget(std::weak_ptr<spdlog::logger> target)
  {
    const std::scoped_lock lock(m_mutex_);
    m_target_ = std::move(target);
  }

private:
  void stop()
  {
    std::thread thread;
    {
      const std::scoped_lock lock(m_mutex_);
      thread = std::move(m_thread_);
      m_stop_ = true;
    }
    m_cv_.notify_all();
    if (thread.joinable()) {
      thread.join();
    }
  }

  void run()
  {
    std::unique_lock lock(m_mutex_);
    while (!m_stop_) {
      const auto interval = m_interval_;
      if (interval <= std::chrono::milliseconds::zero()) {
        return;
      }
      const auto generation = m_generation_;
      // Wakes early on stop or on a reconfigure (new generation).
      const bool woken =
          m_cv_.wait_for(lock,
                         interval,
                         [this, generation]
                         { return m_stop_ || m_generation_ != generation; });
      if (woken) {
        continue;
      }
      auto logger = m_target_.lock();
      lock.unlock();
      if (logger) {
        try {
          logger->flush();
        } catch (...) {
          // Best effort: a failed flush must never take the run down.
        }
      }
      logger.reset();
      lock.lock();
    }
  }

  std::mutex m_mutex_;
  std::condition_variable m_cv_;
  std::weak_ptr<spdlog::logger> m_target_;
  std::chrono::milliseconds m_interval_ {0};
  std::uint64_t m_generation_ {0};
  bool m_stop_ {false};
  std::thread m_thread_;
};

[[nodiscard]] LogFlusher& log_flusher()
{
  static LogFlusher flusher;
  return flusher;
}

// Active interval in milliseconds (0 = disabled); atomic so the
// phase-boundary helper reads it lock-free from any solver thread.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::int64_t> g_flush_interval_ms {0};

[[nodiscard]] std::chrono::milliseconds to_interval(double interval_s) noexcept
{
  if (!std::isfinite(interval_s) || interval_s <= 0.0) {
    return std::chrono::milliseconds::zero();
  }
  // Sub-millisecond intervals round up to 1 ms (never to "off").
  const auto ms = std::ceil(interval_s * 1000.0);
  constexpr double max_ms = 1.0e12;  // ~31 years: effectively "never"
  return std::chrono::milliseconds {
      static_cast<std::int64_t>(std::min(ms, max_ms)),
  };
}

}  // namespace

void configure_log_flush(double interval_s)
{
  const auto interval = to_interval(interval_s);
  const bool enabled = interval > std::chrono::milliseconds::zero();
  const auto logger = spdlog::default_logger();
  if (logger) {
    logger->flush_on(enabled ? spdlog::level::warn : spdlog::level::off);
  }
  g_flush_interval_ms.store(interval.count(), std::memory_order_release);
  log_flusher().configure(interval, logger);
}

double log_flush_interval() noexcept
{
  return static_cast<double>(
             g_flush_interval_ms.load(std::memory_order_acquire))
      / 1000.0;
}

bool log_flush_enabled() noexcept
{
  return g_flush_interval_ms.load(std::memory_order_acquire) > 0;
}

void log_flush_retarget(const std::shared_ptr<spdlog::logger>& logger)
{
  if (!logger || !log_flush_enabled()) {
    return;
  }
  logger->flush_on(spdlog::level::warn);
  log_flusher().retarget(logger);
}

void flush_log_phase_boundary() noexcept
{
  if (log_flush_enabled()) {
    flush_default_logger_best_effort();
  }
}

void flush_default_logger_best_effort() noexcept
{
  try {
    if (const auto logger = spdlog::default_logger()) {
      logger->flush();
    }
  } catch (...) {
  }
}

}  // namespace gtopt
