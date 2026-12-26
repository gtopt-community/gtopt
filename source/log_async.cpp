/**
 * @file      log_async.cpp
 * @brief Logging that can neither crash nor hang gtopt
 * @date      2026-12-11
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/process.hpp>
#include <spdlog/async.h>
#include <spdlog/details/thread_pool.h>

#if GTOPT_PLATFORM_POSIX
#  include <csignal>

#  include <poll.h>
#  include <pthread.h>
#  include <unistd.h>
#else
#  include <io.h>
#endif

// The crash flusher needs unnamed POSIX semaphores and gettid: Linux only
// (macOS has no working sem_init; Windows has neither).
#ifdef __linux__
#  define GTOPT_LOG_CRASH_FLUSHER 1
#  include <cerrno>
#  include <ctime>

#  include <semaphore.h>
#  include <sys/syscall.h>
#else
#  define GTOPT_LOG_CRASH_FLUSHER 0
#endif

namespace gtopt
{

namespace
{

// ── policy ────────────────────────────────────────────────────────────

struct LogAsyncPolicyEntry
{
  std::string_view name;
  LogAsyncPolicy policy;
};

constexpr std::array<LogAsyncPolicyEntry, 4> k_log_async_policies {{
    {.name = "nonblocking", .policy = LogAsyncPolicy::nonblocking},
    {.name = "block", .policy = LogAsyncPolicy::block},
    {.name = "overrun_oldest", .policy = LogAsyncPolicy::overrun_oldest},
    {.name = "sync", .policy = LogAsyncPolicy::sync},
}};

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<LogAsyncPolicy> g_log_async_policy {default_log_async_policy};

/// Process that created the async worker: a forked child inherits the
/// queue but not the worker, so it must never wait for one.
std::atomic<long> g_log_pool_pid {0};
/// Capacity of the queue gtopt created (0 = created by someone else).
std::atomic<std::size_t> g_log_pool_capacity {0};
std::atomic<bool> g_log_pool_fail_inject {false};

std::atomic<int> g_log_fallback_fd {2};
std::atomic<std::uint64_t> g_log_errors {0};
std::atomic<std::uint64_t> g_log_fallback {0};
std::atomic<std::uint64_t> g_log_lost {0};
std::atomic<std::uint64_t> g_log_flush_timeouts {0};
/// steady-clock ns of the last error notice (rate limit)
std::atomic<std::int64_t> g_log_notice_ns {0};
/// steady-clock ns of the last warn room-wait that timed out
std::atomic<std::int64_t> g_log_room_timeout_ns {0};
std::atomic<bool> g_log_no_wait {false};

thread_local bool t_log_in_error_handler = false;
/// Nesting of guarded sink calls on this thread: a sink (or an exception
/// message) that logs into its own logger would recurse without end.
thread_local int t_log_sink_depth = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

constexpr std::int64_t k_log_notice_interval_ns = 10'000'000'000;
constexpr std::int64_t k_log_stalled_window_ns = 1'000'000'000;
constexpr std::size_t k_log_fallback_max = 4000;
constexpr int k_log_sink_max_depth = 8;

/// RAII depth of guarded sink calls; `ok()` is false past the limit.
class LogSinkDepth
{
public:
  LogSinkDepth() noexcept
      : m_ok_(t_log_sink_depth < k_log_sink_max_depth)
  {
    ++t_log_sink_depth;
  }
  LogSinkDepth(const LogSinkDepth&) = delete;
  LogSinkDepth(LogSinkDepth&&) = delete;
  LogSinkDepth& operator=(const LogSinkDepth&) = delete;
  LogSinkDepth& operator=(LogSinkDepth&&) = delete;
  ~LogSinkDepth() { --t_log_sink_depth; }

  [[nodiscard]] bool ok() const noexcept { return m_ok_; }

private:
  bool m_ok_;
};

[[nodiscard]] std::int64_t log_steady_ns() noexcept
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

[[nodiscard]] long log_async_current_pid() noexcept
{
#if GTOPT_PLATFORM_POSIX
  return static_cast<long>(::getpid());
#else
  return 1;
#endif
}

void log_error_handler_fn(const std::string& msg)
{
  note_log_error(msg);
}

// ── fallback line ─────────────────────────────────────────────────────

[[nodiscard]] std::mutex& log_fallback_mutex()
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* const mutex = new std::mutex;  // leaked: used at exit
  return *mutex;
}

/// `gtopt: [warning] <payload>\n`, truncated, without allocating.
bool log_fallback_write_msg(const spdlog::details::log_msg& msg) noexcept
{
  try {
    std::array<char, k_log_fallback_max> buf {};
    const auto level = spdlog::level::to_string_view(msg.level);
    const auto res = std::format_to_n(
        buf.data(),
        static_cast<std::ptrdiff_t>(buf.size() - 1),
        "gtopt: [{}] {}",
        std::string_view {level.data(), level.size()},
        std::string_view {msg.payload.data(), msg.payload.size()});
    const auto size =
        std::min(static_cast<std::size_t>(res.size), buf.size() - 1);
    buf.at(size) = '\n';
    return log_fallback_write({buf.data(), size + 1});
  } catch (...) {
    return false;
  }
}

// ── thread pool ───────────────────────────────────────────────────────

/// The pools gtopt keeps alive forever: destroying one posts terminate
/// messages and JOINS its worker, which may be stuck in a write on a
/// stalled sink (or, in a forked child, not exist).
[[nodiscard]] std::vector<std::shared_ptr<spdlog::details::thread_pool>>&
log_kept_pools()
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* const kept =
      new std::vector<std::shared_ptr<spdlog::details::thread_pool>>;
  return *kept;
}

/// First thing on the worker: a closed pipe (SIGPIPE), a background
/// terminal with `tostop` (SIGTTOU) or the file-size limit (SIGXFSZ)
/// become failed writes, never a kill or a stop of the process.
void log_worker_thread_start() noexcept
{
  platform::set_current_thread_name("gtopt-log");
#if GTOPT_PLATFORM_POSIX
  sigset_t set;
  std::ignore = ::sigemptyset(&set);
  std::ignore = ::sigaddset(&set, SIGPIPE);
  std::ignore = ::sigaddset(&set, SIGTTOU);
  std::ignore = ::sigaddset(&set, SIGXFSZ);
  std::ignore = ::pthread_sigmask(SIG_BLOCK, &set, nullptr);
#endif
}

[[nodiscard]] bool log_create_pool() noexcept
{
  try {
    spdlog::init_thread_pool(log_async_queue_size,
                             log_async_worker_threads,
                             [] { log_worker_thread_start(); });
    log_kept_pools().push_back(spdlog::thread_pool());
    g_log_pool_capacity.store(log_async_queue_size, std::memory_order_release);
    g_log_pool_pid.store(log_async_current_pid(), std::memory_order_release);
    return true;
  } catch (const std::exception& ex) {
    note_log_error(std::string {"cannot create the async log thread pool: "}
                   + ex.what());
  } catch (...) {
    note_log_error("cannot create the async log thread pool");
  }
  return false;
}

/// Wait (at most `log_warn_room_wait`) until the queue has room.  After a
/// timeout the sink is treated as stalled for a second: no more waits.
[[nodiscard]] bool log_wait_for_room(spdlog::details::thread_pool& pool,
                                     std::size_t capacity) noexcept
{
  if (capacity == 0 || pool.queue_size() < capacity) {
    return true;
  }
  const auto start = log_steady_ns();
  if (start - g_log_room_timeout_ns.load(std::memory_order_acquire)
      < k_log_stalled_window_ns)
  {
    return false;
  }
  const auto deadline = std::chrono::steady_clock::now() + log_warn_room_wait;
  while (std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::microseconds {200});
    if (pool.queue_size() < capacity) {
      return true;
    }
  }
  g_log_room_timeout_ns.store(log_steady_ns(), std::memory_order_release);
  return false;
}

// ── barrier ───────────────────────────────────────────────────────────

/// Shared completion state of one barrier.
struct LogBarrierState
{
  std::mutex mutex;
  std::condition_variable cv;
  bool done {false};
};

/// The last sink of the barrier logger: its flush, run by the worker
/// after every other sink was flushed, signals the waiting thread.
class LogBarrierSink final : public spdlog::sinks::sink
{
public:
  explicit LogBarrierSink(std::shared_ptr<LogBarrierState> state)
      : m_state_(std::move(state))
  {
  }

  void log(const spdlog::details::log_msg& /*msg*/) override {}

  void flush() override
  {
    {
      const std::scoped_lock lock(m_state_->mutex);
      m_state_->done = true;
    }
    m_state_->cv.notify_all();
  }

  void set_pattern(const std::string& /*pattern*/) override {}

  void set_formatter(
      std::unique_ptr<spdlog::formatter> /*sink_formatter*/) override
  {
  }

private:
  std::shared_ptr<LogBarrierState> m_state_;
};

[[nodiscard]] bool log_barrier_done(LogBarrierState& state)
{
  const std::scoped_lock lock(state.mutex);
  return state.done;
}

/// Post flush + barrier for @p logger's sinks when the queue has room
/// before @p deadline (bounded, never into a full queue).  Null when
/// there was no room.
[[nodiscard]] std::shared_ptr<LogBarrierState> log_post_barrier(
    spdlog::logger& logger,
    const std::shared_ptr<spdlog::details::thread_pool>& pool,
    std::chrono::steady_clock::time_point deadline)
{
  const auto capacity = g_log_pool_capacity.load(std::memory_order_acquire);
  while (capacity > 0 && pool->queue_size() >= capacity) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return nullptr;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {2});
  }
  auto state = std::make_shared<LogBarrierState>();
  auto sinks = guard_log_sinks(std::vector<spdlog::sink_ptr>(
      logger.sinks().begin(), logger.sinks().end()));
  sinks.push_back(std::make_shared<LogBarrierSink>(state));
  // `discard_new`: never blocks.  The worker flushes the real sinks
  // first, then the barrier sink.
  const auto barrier = std::make_shared<spdlog::async_logger>(
      "gtopt_flush_barrier",
      sinks.begin(),
      sinks.end(),
      pool,
      spdlog::async_overflow_policy::discard_new);
  barrier->set_error_handler(&log_error_handler_fn);
  barrier->flush();
  return state;
}

/// The probe barrier of no-wait mode.  Leaked: used at exit.
struct LogNoWaitProbe
{
  std::mutex mutex;
  std::shared_ptr<LogBarrierState> state;
};

[[nodiscard]] LogNoWaitProbe& log_no_wait_probe()
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* const probe = new LogNoWaitProbe;
  return *probe;
}

// ── retired default loggers ───────────────────────────────────────────

/// The last few replaced default loggers, kept alive so a raw pointer
/// another thread took from `default_logger_raw()` never dangles.
/// Leaked on purpose: threads may still log during static destruction.
struct RetiredLoggers
{
  static constexpr std::size_t capacity = 16;
  std::mutex mutex;
  std::array<std::shared_ptr<spdlog::logger>, capacity> ring {};
  std::size_t next {0};
};

[[nodiscard]] RetiredLoggers& retired_loggers()
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* const retired = new RetiredLoggers;
  return *retired;
}

// ── crash flusher ─────────────────────────────────────────────────────

#if GTOPT_LOG_CRASH_FLUSHER

/// State of the crash flusher.  Constant-initialised and trivially
/// destructible: a signal handler may touch it before `install` ran or
/// during static destruction, so it must never need a guard or a `new`.
struct LogCrashFlusher
{
  sem_t wake {};
  std::atomic<std::uint64_t> requested {0};
  std::atomic<std::uint64_t> completed {0};
  std::atomic<long> pid {0};  ///< process that runs the thread
  std::atomic<long> tid {0};  ///< kernel id of the flusher thread
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
constinit LogCrashFlusher g_log_crash_flusher {};

[[nodiscard]] LogCrashFlusher& log_crash_flusher() noexcept
{
  return g_log_crash_flusher;
}

[[nodiscard]] long log_crash_current_tid() noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return ::syscall(SYS_gettid);
}

void log_crash_flusher_loop(LogCrashFlusher& state) noexcept
{
  state.tid.store(log_crash_current_tid(), std::memory_order_release);
  for (;;) {
    if (::sem_wait(&state.wake) != 0) {
      continue;  // EINTR
    }
    const auto wanted = state.requested.load(std::memory_order_acquire);
    std::ignore = flush_default_logger_and_wait(log_crash_flush_timeout);
    state.completed.store(wanted, std::memory_order_release);
  }
}

/// Async-signal-safe sleep of @p ns nanoseconds.
void log_crash_nap(long ns) noexcept
{
  struct timespec req {
      .tv_sec = 0,
      .tv_nsec = ns,
  };
  while (::nanosleep(&req, &req) != 0 && errno == EINTR) {}
}

#endif  // GTOPT_LOG_CRASH_FLUSHER

// ── terminate handler ─────────────────────────────────────────────────

[[nodiscard]] std::terminate_handler& log_previous_terminate() noexcept
{
  static std::terminate_handler previous {nullptr};
  return previous;
}

[[noreturn]] void log_flush_on_terminate() noexcept
{
  std::ignore = log_crash_flush_signal_safe(log_crash_flush_timeout);
  if (const auto prev = log_previous_terminate();
      prev != nullptr && prev != &log_flush_on_terminate)
  {
    prev();
  }
  std::abort();
}

}  // namespace

// ── policy API ────────────────────────────────────────────────────────

std::optional<LogAsyncPolicy> parse_log_async_policy(
    std::string_view name) noexcept
{
  for (const auto& entry : k_log_async_policies) {
    if (entry.name == name) {
      return entry.policy;
    }
  }
  return std::nullopt;
}

std::string_view log_async_policy_name(LogAsyncPolicy policy) noexcept
{
  for (const auto& entry : k_log_async_policies) {
    if (entry.policy == policy) {
      return entry.name;
    }
  }
  return "unknown";
}

std::string_view log_async_policy_choices() noexcept
{
  return "nonblocking, block, overrun_oldest, sync";
}

spdlog::async_overflow_policy log_async_overflow_for(
    LogAsyncPolicy policy, spdlog::level::level_enum /*level*/) noexcept
{
  switch (policy) {
    case LogAsyncPolicy::nonblocking:
      return spdlog::async_overflow_policy::discard_new;
    case LogAsyncPolicy::overrun_oldest:
      return spdlog::async_overflow_policy::overrun_oldest;
    case LogAsyncPolicy::block:
    case LogAsyncPolicy::sync:
      break;
  }
  return spdlog::async_overflow_policy::block;
}

void set_log_async_policy(LogAsyncPolicy policy) noexcept
{
  g_log_async_policy.store(policy, std::memory_order_release);
}

LogAsyncPolicy log_async_policy() noexcept
{
  return g_log_async_policy.load(std::memory_order_acquire);
}

bool ensure_log_thread_pool() noexcept
{
  if (g_log_pool_fail_inject.load(std::memory_order_acquire)) {
    note_log_error("cannot create the async log thread pool (injected)");
    return false;
  }
  try {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static auto* const mutex = new std::mutex;
    // Bounded: a forked child inherits the mutex locked if another
    // thread of the parent held it at fork time.
    std::unique_lock lock(*mutex, std::defer_lock);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds {1};
    while (!lock.try_lock()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        note_log_error("the async log thread pool is busy: not used");
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {1});
    }
    const auto pid = log_async_current_pid();
    const auto owner = g_log_pool_pid.load(std::memory_order_acquire);
    if (auto existing = spdlog::thread_pool()) {
      if (owner == pid) {
        return true;
      }
      if (owner == 0) {
        // Somebody else's pool in this process: reuse it, keep it alive.
        log_kept_pools().push_back(std::move(existing));
        g_log_pool_pid.store(pid, std::memory_order_release);
        return true;
      }
      // A forked child with the parent's pool: no worker here.
      return false;
    }
    return log_create_pool();
  } catch (...) {
    return false;
  }
}

void set_log_thread_pool_failure_for_testing(bool fail) noexcept
{
  g_log_pool_fail_inject.store(fail, std::memory_order_release);
}

// ── health ────────────────────────────────────────────────────────────

std::uint64_t log_dropped_messages() noexcept
{
  try {
    const auto pool = spdlog::thread_pool();
    if (!pool) {
      return 0;
    }
    return static_cast<std::uint64_t>(pool->overrun_counter())
        + static_cast<std::uint64_t>(pool->discard_counter());
  } catch (...) {
    return 0;
  }
}

LogHealth log_health() noexcept
{
  return LogHealth {
      .dropped = log_dropped_messages(),
      .fallback = g_log_fallback.load(std::memory_order_relaxed),
      .lost = g_log_lost.load(std::memory_order_relaxed),
      .errors = g_log_errors.load(std::memory_order_relaxed),
      .dropped_calls =
          detail::log_dropped_calls_counter().load(std::memory_order_relaxed),
      .flush_timeouts = g_log_flush_timeouts.load(std::memory_order_relaxed),
  };
}

LogHealth report_log_health() noexcept
{
  const auto h = log_health();
  if (h.dropped == 0 && h.fallback == 0 && h.lost == 0 && h.errors == 0
      && h.dropped_calls == 0 && h.flush_timeouts == 0)
  {
    return h;
  }
  try {
    std::array<char, 512> buf {};
    const auto res = std::format_to_n(
        buf.data(),
        static_cast<std::ptrdiff_t>(buf.size() - 1),
        "logging degraded during this run: {} line(s) below warn dropped "
        "(queue full), {} warning(s) written to stderr instead, {} "
        "warning(s) lost, {} log error(s), {} log call(s) dropped, {} "
        "flush timeout(s)",
        h.dropped,
        h.fallback,
        h.lost,
        h.errors,
        h.dropped_calls,
        h.flush_timeouts);
    const auto size =
        std::min(static_cast<std::size_t>(res.size), buf.size() - 1);
    const std::string_view text {buf.data(), size};
    SPDLOG_WARN("{}", text);
    // The logger may be the broken part: stderr as well.
    std::array<char, 600> line {};
    const auto res2 =
        std::format_to_n(line.data(),
                         static_cast<std::ptrdiff_t>(line.size() - 1),
                         "gtopt: [warning] {}",
                         text);
    const auto size2 =
        std::min(static_cast<std::size_t>(res2.size), line.size() - 1);
    line.at(size2) = '\n';
    std::ignore = log_fallback_write({line.data(), size2 + 1});
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // Best effort at the end of the run.
  }
  return h;
}

void note_log_error(std::string_view what) noexcept
{
  g_log_errors.fetch_add(1, std::memory_order_relaxed);
  if (t_log_in_error_handler) {
    return;  // a failure while reporting a failure: counted only
  }
  t_log_in_error_handler = true;
  try {
    const auto now = log_steady_ns();
    auto last = g_log_notice_ns.load(std::memory_order_acquire);
    if ((last == 0 || now - last >= k_log_notice_interval_ns)
        && g_log_notice_ns.compare_exchange_strong(
            last, now, std::memory_order_acq_rel))
    {
      std::array<char, 512> buf {};
      const auto res = std::format_to_n(
          buf.data(),
          static_cast<std::ptrdiff_t>(buf.size() - 1),
          "gtopt: log error #{}: {} (logging continues; further log "
          "errors are counted, one notice per 10 s)",
          g_log_errors.load(std::memory_order_relaxed),
          what);
      const auto size =
          std::min(static_cast<std::size_t>(res.size), buf.size() - 1);
      buf.at(size) = '\n';
      std::ignore = log_fallback_write({buf.data(), size + 1});
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // Counted above; the notice is best effort.
  }
  t_log_in_error_handler = false;
}

void install_log_error_handler() noexcept
{
#if GTOPT_PLATFORM_POSIX
  // A closed stdout / pipe must fail the write (EPIPE), not kill the
  // process.  Only when nobody chose a disposition (the signal manager
  // ignores SIGPIPE too).
  struct sigaction current {};
  if (::sigaction(SIGPIPE, nullptr, &current) == 0
      && current.sa_handler
          == SIG_DFL)  // NOLINT(cppcoreguidelines-pro-type-union-access)
  {
    struct sigaction ignore {};
    ignore.sa_handler =
        SIG_IGN;  // NOLINT(cppcoreguidelines-pro-type-union-access)
    std::ignore = ::sigemptyset(&ignore.sa_mask);
    std::ignore = ::sigaction(SIGPIPE, &ignore, nullptr);
  }
#endif
  try {
    spdlog::set_error_handler(&log_error_handler_fn);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // spdlog's own handler stays: it never throws std exceptions out.
  }
}

void set_log_fallback_fd(int fd) noexcept
{
  g_log_fallback_fd.store(fd, std::memory_order_release);
}

int log_fallback_fd() noexcept
{
  return g_log_fallback_fd.load(std::memory_order_acquire);
}

bool log_fallback_write(std::string_view line) noexcept
{
  const int fd = log_fallback_fd();
  if (fd < 0 || line.empty()) {
    return false;
  }
  // The holder's work is bounded (a zero-timeout poll and one write of at
  // most k_log_fallback_max bytes), so a contended lock is released
  // quickly: wait for it instead of dropping the line.  The only way to
  // wait forever is re-entry on the SAME thread (a crash flusher or a
  // signal handler interrupting a fallback write), refused at once; the
  // long deadline only guards against a holder stuck in the kernel.
  thread_local bool t_in_fallback_write = false;
  if (t_in_fallback_write) {
    return false;
  }
  try {
    t_in_fallback_write = true;
    const struct FallbackWriteMark
    {
      FallbackWriteMark(const FallbackWriteMark&) = delete;
      FallbackWriteMark(FallbackWriteMark&&) = delete;
      FallbackWriteMark& operator=(const FallbackWriteMark&) = delete;
      FallbackWriteMark& operator=(FallbackWriteMark&&) = delete;
      FallbackWriteMark() = default;
      ~FallbackWriteMark() { t_in_fallback_write = false; }
    } mark;
    // Serialise our own fallback writes: poll and write must not
    // interleave between two threads.
    std::unique_lock lock(log_fallback_mutex(), std::defer_lock);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds {1};
    while (!lock.try_lock()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::yield();
    }
    const auto size = std::min(line.size(), k_log_fallback_max);
#if GTOPT_PLATFORM_POSIX
    struct pollfd pfd {
        .fd = fd,
        .events = POLLOUT,
        .revents = 0,
    };
    constexpr auto k_out = static_cast<unsigned>(POLLOUT);
    constexpr auto k_bad = static_cast<unsigned>(POLLERR)
        | static_cast<unsigned>(POLLHUP) | static_cast<unsigned>(POLLNVAL);
    if (::poll(&pfd, 1, 0) != 1) {
      return false;  // not writable right now
    }
    // revents is filled by poll(): read it only after the call.
    const auto revents = static_cast<unsigned>(pfd.revents);
    if ((revents & k_out) == 0U || (revents & k_bad) != 0U) {
      return false;  // a full pipe, a stopped terminal, a closed fd
    }
    const auto n = ::write(fd, line.data(), size);
    return std::cmp_equal(n, size);
#else
    const auto n = ::_write(fd, line.data(), static_cast<unsigned>(size));
    return n == static_cast<int>(size);
#endif
  } catch (...) {
    return false;
  }
}

// ── LogGuardSink ──────────────────────────────────────────────────────

LogGuardSink::LogGuardSink(spdlog::sink_ptr inner) noexcept
    : m_inner_(std::move(inner))
{
}

void LogGuardSink::log(const spdlog::details::log_msg& msg)
{
  if (!m_inner_ || !m_inner_->should_log(msg.level)) {
    return;
  }
  const LogSinkDepth depth;
  if (!depth.ok()) {
    note_log_error("a log sink logs into itself: line dropped");
    return;
  }
  try {
    m_inner_->log(msg);
  } catch (const std::exception& ex) {
    note_log_error(ex.what());
  } catch (...) {
    note_log_error("unknown exception in a log sink");
  }
}

void LogGuardSink::flush()
{
  if (!m_inner_) {
    return;
  }
  const LogSinkDepth depth;
  if (!depth.ok()) {
    note_log_error("a log sink flushes itself: flush dropped");
    return;
  }
  try {
    m_inner_->flush();
  } catch (const std::exception& ex) {
    note_log_error(ex.what());
  } catch (...) {
    note_log_error("unknown exception flushing a log sink");
  }
}

void LogGuardSink::set_pattern(const std::string& pattern)
{
  if (!m_inner_) {
    return;
  }
  try {
    m_inner_->set_pattern(pattern);
  } catch (const std::exception& ex) {
    note_log_error(ex.what());
  } catch (...) {
    note_log_error("unknown exception setting a log pattern");
  }
}

void LogGuardSink::set_formatter(std::unique_ptr<spdlog::formatter> formatter)
{
  if (!m_inner_) {
    return;
  }
  try {
    m_inner_->set_formatter(std::move(formatter));
  } catch (const std::exception& ex) {
    note_log_error(ex.what());
  } catch (...) {
    note_log_error("unknown exception setting a log formatter");
  }
}

spdlog::sink_ptr guard_log_sink(spdlog::sink_ptr sink)
{
  if (!sink || dynamic_cast<LogGuardSink*>(sink.get()) != nullptr) {
    return sink;
  }
  return std::make_shared<LogGuardSink>(std::move(sink));
}

std::vector<spdlog::sink_ptr> guard_log_sinks(
    const std::vector<spdlog::sink_ptr>& sinks)
{
  std::vector<spdlog::sink_ptr> out;
  out.reserve(sinks.size());
  for (const auto& sink : sinks) {
    if (sink) {
      out.push_back(guard_log_sink(sink));
    }
  }
  return out;
}

// ── GtoptAsyncLogger ──────────────────────────────────────────────────

GtoptAsyncLogger::GtoptAsyncLogger(const std::string& name,
                                   const std::vector<spdlog::sink_ptr>& sinks,
                                   LogAsyncPolicy policy)
    : spdlog::logger(name, sinks.begin(), sinks.end())
    , m_policy_(policy == LogAsyncPolicy::sync ? default_log_async_policy
                                               : policy)
{
  sinks_ = guard_log_sinks(sinks_);
  set_error_handler(&log_error_handler_fn);
  // Without a pool the inner loggers fail every post: counted errors,
  // never a crash (make_gtopt_logger builds a sync logger instead).
  std::ignore = ensure_log_thread_pool();
  const auto make_inner = [&](spdlog::level::level_enum level)
  {
    auto inner = std::make_shared<spdlog::async_logger>(
        name,
        sinks_.begin(),
        sinks_.end(),
        spdlog::thread_pool(),
        log_async_overflow_for(m_policy_, level));
    inner->set_level(spdlog::level::trace);  // the front logger filters
    inner->flush_on(spdlog::level::off);  // the front logger decides
    inner->set_error_handler(&log_error_handler_fn);
    return inner;
  };
  m_low_ = make_inner(spdlog::level::info);
  m_high_ = make_inner(spdlog::level::warn);
}

const std::shared_ptr<spdlog::async_logger>& GtoptAsyncLogger::route(
    spdlog::level::level_enum level) const noexcept
{
  return level >= spdlog::level::warn ? m_high_ : m_low_;
}

std::shared_ptr<spdlog::logger> GtoptAsyncLogger::clone(std::string new_name)
{
  auto cloned = std::make_shared<GtoptAsyncLogger>(
      new_name,
      std::vector<spdlog::sink_ptr>(sinks().begin(), sinks().end()),
      m_policy_);
  cloned->set_level(level());
  cloned->flush_on(flush_level());
  return cloned;
}

void GtoptAsyncLogger::sink_it_(const spdlog::details::log_msg& msg)
{
  if (writes_directly()) {
    // Fork child: synchronous, through the redirected front sinks.
    spdlog::logger::sink_it_(msg);
    return;
  }
  if (m_policy_ == LogAsyncPolicy::nonblocking
      && msg.level >= spdlog::level::warn)
  {
    post_priority_(msg);
  } else {
    // `log(time, ...)` keeps the producer's time stamp and source
    // location; the thread id is the current (producer) thread.
    route(msg.level)->log(msg.time, msg.source, msg.level, msg.payload);
  }
  if (should_flush_(msg)) {
    flush_();
  }
}

void GtoptAsyncLogger::post_priority_(
    const spdlog::details::log_msg& msg) noexcept
{
  try {
    const auto pool = spdlog::thread_pool();
    if (pool
        && g_log_pool_pid.load(std::memory_order_acquire)
            == log_async_current_pid()
        && log_wait_for_room(
            *pool, g_log_pool_capacity.load(std::memory_order_acquire)))
    {
      const std::scoped_lock lock(m_priority_mutex_);
      const auto before = pool->discard_counter();
      m_high_->log(msg.time, msg.source, msg.level, msg.payload);
      if (pool->discard_counter() == before) {
        return;  // queued
      }
      // Discarded (or a concurrent info line was): stderr too, a
      // duplicate is better than a lost warning.
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // fall through to the fallback
  }
  if (log_fallback_write_msg(msg)) {
    g_log_fallback.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_log_lost.fetch_add(1, std::memory_order_relaxed);
  }
}

void GtoptAsyncLogger::flush_()
{
  if (writes_directly()) {
    spdlog::logger::flush_();
    return;
  }
  // Through the warn+ logger: posted with its policy (never blocking
  // under `nonblocking`).
  m_high_->flush();
}

// ── factory / install ─────────────────────────────────────────────────

std::shared_ptr<spdlog::logger> make_gtopt_logger(
    const std::vector<spdlog::sink_ptr>& sinks,
    LogAsyncPolicy policy,
    spdlog::level::level_enum level)
{
  const auto guarded = guard_log_sinks(sinks);
  std::shared_ptr<spdlog::logger> logger;
  if (policy != LogAsyncPolicy::sync && ensure_log_thread_pool()) {
    logger = std::make_shared<GtoptAsyncLogger>(
        std::string {log_async_logger_name}, guarded, policy);
  } else {
    logger = std::make_shared<spdlog::logger>(
        std::string {log_sync_logger_name}, guarded.begin(), guarded.end());
  }
  logger->set_level(level);
  logger->set_error_handler(&log_error_handler_fn);
  return logger;
}

std::optional<LogAsyncPolicy> logger_async_policy(
    const spdlog::logger* logger) noexcept
{
  if (logger == nullptr) {
    return std::nullopt;
  }
  if (const auto* gtopt_async = dynamic_cast<const GtoptAsyncLogger*>(logger)) {
    return gtopt_async->policy();
  }
  if (dynamic_cast<const spdlog::async_logger*>(logger) != nullptr) {
    return LogAsyncPolicy::overrun_oldest;
  }
  return LogAsyncPolicy::sync;
}

void install_default_logger(
    const std::shared_ptr<spdlog::logger>& logger) noexcept
{
  if (!logger) {
    return;
  }
  try {
    auto previous = spdlog::default_logger();
    spdlog::set_default_logger(logger);
    log_flush_retarget(logger);
    if (previous && previous != logger) {
      auto& retired = retired_loggers();
      const std::scoped_lock lock(retired.mutex);
      retired.ring.at(retired.next) = std::move(previous);
      retired.next = (retired.next + 1) % RetiredLoggers::capacity;
    }
  } catch (const std::exception& ex) {
    note_log_error(std::string {"cannot install the logger: "} + ex.what());
  } catch (...) {
    note_log_error("cannot install the logger");
  }
}

void release_retired_loggers() noexcept
{
  try {
    std::array<std::shared_ptr<spdlog::logger>, RetiredLoggers::capacity> drop;
    {
      auto& retired = retired_loggers();
      const std::scoped_lock lock(retired.mutex);
      drop.swap(retired.ring);
      retired.next = 0;
    }
    // `drop` releases them here, outside the lock.
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // std::system_error from the mutex: keep them, nothing leaks.
  }
}

// ── bounded flush ─────────────────────────────────────────────────────

bool flush_logger_and_wait(spdlog::logger& logger,
                           std::chrono::milliseconds timeout) noexcept
{
  try {
    const auto* front = dynamic_cast<const GtoptAsyncLogger*>(&logger);
    const auto* plain = dynamic_cast<const spdlog::async_logger*>(&logger);
    if (front == nullptr && plain == nullptr) {
      logger.flush();  // synchronous: done when it returns
      return true;
    }
    // A forked child inherits the queue, never the worker.
    if (g_log_pool_pid.load(std::memory_order_acquire)
        != log_async_current_pid())
    {
      return false;
    }
    const auto pool = spdlog::thread_pool();
    if (!pool) {
      return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    if (g_log_no_wait.load(std::memory_order_acquire)) {
      auto& probe = log_no_wait_probe();
      const std::scoped_lock lock(probe.mutex);
      if (!probe.state || !log_barrier_done(*probe.state)) {
        if (!probe.state) {
          probe.state =
              log_post_barrier(logger, pool, std::chrono::steady_clock::now());
        }
        return false;  // still stalled: no wait
      }
      // The worker passed the probe: it is writing again.
      probe.state.reset();
      g_log_no_wait.store(false, std::memory_order_release);
      std::ignore = log_fallback_write(
          "gtopt: [info] the log is being written again: flushes wait "
          "again\n");
    }

    auto state = log_post_barrier(logger, pool, deadline);
    if (state) {
      std::unique_lock lock(state->mutex);
      if (state->cv.wait_until(lock, deadline, [&] { return state->done; })) {
        return true;
      }
    }
    // Timed out: the sink is stalled.  Stop waiting until it recovers.
    g_log_flush_timeouts.fetch_add(1, std::memory_order_relaxed);
    if (!g_log_no_wait.exchange(true, std::memory_order_acq_rel)) {
      {
        auto& probe = log_no_wait_probe();
        const std::scoped_lock lock(probe.mutex);
        probe.state = std::move(state);
      }
      note_log_error(
          "a log flush timed out: the log sink is stalled; later "
          "flushes do not wait until it writes again");
    }
    return false;
  } catch (...) {
    return false;
  }
}

bool flush_default_logger_and_wait(std::chrono::milliseconds timeout) noexcept
{
  try {
    const auto logger = spdlog::default_logger();
    if (!logger) {
      return false;
    }
    return flush_logger_and_wait(*logger, timeout);
  } catch (...) {
    return false;
  }
}

bool log_flush_no_wait_mode() noexcept
{
  return g_log_no_wait.load(std::memory_order_acquire);
}

void reset_log_flush_no_wait_mode() noexcept
{
  try {
    auto& probe = log_no_wait_probe();
    const std::scoped_lock lock(probe.mutex);
    probe.state.reset();
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
  g_log_no_wait.store(false, std::memory_order_release);
  g_log_room_timeout_ns.store(0, std::memory_order_release);
}

// ── crash / terminate flush ───────────────────────────────────────────

void install_log_crash_flush() noexcept
{
  try {
#if GTOPT_LOG_CRASH_FLUSHER
    {
      // Per process: a forked child inherits `pid` of its parent, whose
      // flusher thread does not exist here, and installs its own.
      // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
      static auto* const install_mutex = new std::mutex;
      const std::scoped_lock lock(*install_mutex);
      auto& state = log_crash_flusher();
      const long pid = log_async_current_pid();
      if (state.pid.load(std::memory_order_acquire) != pid) {
        if (::sem_init(&state.wake, 0, 0) != 0) {
          note_log_error("crash log flush unavailable: sem_init failed");
        } else {
          state.tid.store(0, std::memory_order_release);
          state.completed.store(state.requested.load(std::memory_order_acquire),
                                std::memory_order_release);
          std::thread {[&state] { log_crash_flusher_loop(state); }}.detach();
          state.pid.store(pid, std::memory_order_release);
        }
      }
    }
#endif
    // The handler is process state inherited by a forked child: once.
    static std::once_flag terminate_once;
    std::call_once(terminate_once,
                   []
                   {
                     log_previous_terminate() =
                         std::set_terminate(&log_flush_on_terminate);
                   });
  } catch (const std::exception& ex) {
    note_log_error(std::string {"crash log flush unavailable: "} + ex.what());
  } catch (...) {
    note_log_error("crash log flush unavailable");
  }
}

bool log_crash_flush_installed() noexcept
{
#if GTOPT_LOG_CRASH_FLUSHER
  return log_crash_flusher().pid.load(std::memory_order_acquire)
      == log_async_current_pid();
#else
  return false;
#endif
}

bool log_crash_flush_signal_safe(std::chrono::milliseconds timeout) noexcept
{
#if GTOPT_LOG_CRASH_FLUSHER
  // Every call below is async-signal-safe: lock-free atomics, getpid,
  // syscall(gettid), sem_post, nanosleep.
  auto& state = log_crash_flusher();
  if (state.pid.load(std::memory_order_acquire)
      != static_cast<long>(::getpid()))
  {
    return false;  // no flusher here (not installed, or a forked child)
  }
  if (state.tid.load(std::memory_order_acquire) == log_crash_current_tid()) {
    return false;  // the flusher itself crashed: nobody to wait for
  }
  const auto ticket =
      state.requested.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (::sem_post(&state.wake) != 0) {
    return false;
  }
  constexpr long nap_ns = 1'000'000;  // 1 ms
  const auto naps = timeout.count();
  for (std::int64_t i = 0; i < naps; ++i) {
    if (state.completed.load(std::memory_order_acquire) >= ticket) {
      return true;
    }
    log_crash_nap(nap_ns);
  }
  return state.completed.load(std::memory_order_acquire) >= ticket;
#else
  (void)timeout;
  return false;
#endif
}

bool restart_log_thread_pool_after_fork() noexcept
{
  try {
    if (auto inherited = spdlog::thread_pool()) {
      // Never destroyed: its destructor would join a worker thread that
      // does not exist in this process.
      log_kept_pools().push_back(std::move(inherited));
    }
    g_log_pool_pid.store(0, std::memory_order_release);
    return log_create_pool();
  } catch (...) {
    return false;
  }
}

namespace
{

/// Sinks replaced by `redirect_loggers_after_fork`.  Leaked on purpose:
/// destroying a file sink in a fork child would flush the parent's
/// buffered lines into the log a second time.
[[nodiscard]] std::vector<spdlog::sink_ptr>& log_kept_sinks()
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* const kept = new std::vector<spdlog::sink_ptr>;
  return *kept;
}

/// Make @p sink the only sink of @p logger; the old ones go to
/// `log_kept_sinks`.  The room is reserved first, so a `bad_alloc`
/// leaves the logger untouched (never with null sinks).
void redirect_logger_sinks(spdlog::logger* logger, const spdlog::sink_ptr& sink)
{
  if (logger == nullptr) {
    return;
  }
  auto& sinks = logger->sinks();
  if (sinks.size() != 1 || sinks.front() != sink) {
    auto& kept = log_kept_sinks();
    kept.reserve(kept.size() + sinks.size());
    std::ranges::move(sinks, std::back_inserter(kept));
    // Non-empty `sinks` keeps its capacity: no allocation, cannot throw.
    sinks.assign(1, sink);
  }
  // Only once the front sinks are the safe one: the inner async loggers
  // of a `GtoptAsyncLogger` keep their own copy of the old sinks and
  // post to a queue that has no worker in the child.
  if (auto* front = dynamic_cast<GtoptAsyncLogger*>(logger)) {
    front->write_directly_after_fork();
  }
}

}  // namespace

void redirect_loggers_after_fork(const spdlog::sink_ptr& sink) noexcept
{
  if (!sink) {
    return;
  }
  // Each step on its own: a failure in one must not skip the others.
  try {
    // The default logger first: a raw read, no registry lock.
    redirect_logger_sinks(spdlog::default_logger_raw(), sink);
  } catch (...) {  // NOLINT(bugprone-empty-catch) best effort
  }
  try {
    spdlog::apply_all([&sink](const std::shared_ptr<spdlog::logger>& logger)
                      { redirect_logger_sinks(logger.get(), sink); });
  } catch (...) {  // NOLINT(bugprone-empty-catch) best effort
  }
  try {
    auto& retired = retired_loggers();
    // A parent thread may have held it at fork(): then it stays locked
    // for good in this single-threaded child, so never block on it.
    const std::unique_lock lock(retired.mutex, std::try_to_lock);
    if (lock.owns_lock()) {
      for (const auto& logger : retired.ring) {
        redirect_logger_sinks(logger.get(), sink);
      }
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch) best effort
  }
}

}  // namespace gtopt
