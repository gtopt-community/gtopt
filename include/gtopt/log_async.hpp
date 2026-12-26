/**
 *
@file      log_async.hpp
 * @brief     Logging that can neither crash nor hang gtopt: async policy,
 *            bounded flushes, guarded sinks, crash / terminate flush
 * @date      2026-12-11
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Rule: whatever happens to the log (a full disk, a stalled NFS mount, a
 * pipe nobody reads, a deleted file, an allocation failure, a malformed
 * argument), a log call never throws, never terminates the process and
 * never waits without a bound.  A line that cannot be written is
 * dropped and COUNTED; the counts are reported at the end of the run
 * (`report_log_health`).
 *
 * Overflow policy (`--log-async-policy`)
 * --------------------------------------
 * The async default logger posts every message into ONE bounded queue
 * (`log_async_queue_size` messages) drained by ONE worker thread.  When
 * the queue is full (a burst, or a stalled sink):
 *
 * | policy            | below warn        | warn and above               |
 * |-------------------|-------------------|------------------------------|
 * | `nonblocking` *   | dropped (counted) | wait <= `log_warn_room_wait` |
 * |                   |                   | for room, else written to    |
 * |                   |                   | stderr (poll-guarded, never  |
 * |                   |                   | blocks), else counted lost   |
 * | `block`           | producer waits    | producer waits               |
 * | `overrun_oldest`  | evicts the OLDEST | evicts the OLDEST            |
 * | `sync`            | the caller writes the sinks itself              |
 *
 * (* default).  `block` and `sync` can hang the run when a sink stalls
 * (a hung NFS mount, a full pipe): explicit opt-ins only (`--trace-log`
 * forces `sync`).  `overrun_oldest` is the older policy;
 * it never blocks but can evict a queued warning.
 *
 * `nonblocking` and `block` are built from two `spdlog::async_logger`s on
 * the same queue (spdlog's `async_logger` is `final` and has one policy):
 * the front logger `GtoptAsyncLogger` routes each message by level.
 *
 * One worker thread: the sinks serialise their writes anyway, two
 * workers can swap consecutive lines, and the single FIFO consumer makes
 * `flush_logger_and_wait` exact.  The worker blocks SIGPIPE, SIGTTOU and
 * SIGXFSZ, so a closed pipe, a background terminal with `tostop` or the
 * file-size limit turn into failed writes instead of a kill or a stop.
 * The pool is never destroyed (no join of a possibly stuck worker at
 * exit); the end of the run flushes with a bound instead.
 *
 * Guarded sinks
 * -------------
 * Every sink of a gtopt logger is wrapped in a `LogGuardSink`: an
 * exception from a write or a flush (ENOSPC, EIO, ESTALE, bad_alloc) is
 * counted (`note_log_error`) and a rate-limited one-line notice goes to
 * stderr; it never reaches spdlog's own catch blocks (which format and
 * may rethrow).  The `SPDLOG_*` macros (gtopt/logging.hpp) run the whole
 * call, arguments included, under a catch-all (`log_guarded`).
 *
 * Bounded flushes
 * ---------------
 * `flush_logger_and_wait` posts a flush + barrier (never into a full
 * queue) and waits for the worker at most the given timeout.  After one
 * timeout the run switches to no-wait mode (a notice says so): later
 * calls return at once until a probe barrier shows the worker is moving
 * again.
 *
 * Crash / terminate
 * -----------------
 * `install_log_crash_flush()` starts a flusher thread parked on a POSIX
 * semaphore and chains a `std::terminate` handler.  A fatal signal
 * handler calls `log_crash_flush_signal_safe()`: `sem_post` + a bounded
 * `nanosleep` poll, both async-signal-safe.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/logging.hpp>
#include <spdlog/async_logger.h>
#include <spdlog/sinks/sink.h>

namespace gtopt
{

/// Overflow policy of the async logger (`--log-async-policy`).
enum class LogAsyncPolicy : std::uint8_t
{
  nonblocking = 0,  ///< never waits: < warn dropped, warn+ to stderr
  block = 1,  ///< every producer waits for room (can hang)
  overrun_oldest = 2,  ///< evict the oldest queued message (legacy)
  sync = 3,  ///< no queue: synchronous logger (can hang)
};

/// Default `--log-async-policy`.
inline constexpr LogAsyncPolicy default_log_async_policy =
    LogAsyncPolicy::nonblocking;

/// Messages in the async queue (about 20 MB of pre-allocated slots).
inline constexpr std::size_t log_async_queue_size = 65536;

/// Worker threads of the async queue (exactly one, see above).
inline constexpr std::size_t log_async_worker_threads = 1;

/// Bound of the flush at a normal or error exit.
inline constexpr std::chrono::milliseconds log_exit_flush_timeout {5000};

/// Bound of the flush at a phase boundary / cascade level change.
inline constexpr std::chrono::milliseconds log_phase_flush_timeout {1000};

/// Bound of the flush from a crash / terminate handler.
inline constexpr std::chrono::milliseconds log_crash_flush_timeout {2000};

/// How long a warning waits for room in a full queue (`nonblocking`).
inline constexpr std::chrono::milliseconds log_warn_room_wait {5};

/// Parse a policy name (`nonblocking`, `block`, `overrun_oldest`, `sync`).
[[nodiscard]] std::optional<LogAsyncPolicy> parse_log_async_policy(
    std::string_view name) noexcept;

/// The canonical name of @p policy.
[[nodiscard]] std::string_view log_async_policy_name(
    LogAsyncPolicy policy) noexcept;

/// "nonblocking, block, overrun_oldest, sync" (help and error texts).
[[nodiscard]] std::string_view log_async_policy_choices() noexcept;

/// The spdlog overflow policy a message of @p level is posted with under
/// @p policy (`sync` maps to `block`; it never reaches a queue).  Under
/// `nonblocking` every post is `discard_new`; warnings first wait
/// (bounded) for room and fall back to stderr.
[[nodiscard]] spdlog::async_overflow_policy log_async_overflow_for(
    LogAsyncPolicy policy, spdlog::level::level_enum level) noexcept;

/// Select the process-wide policy used by the logger factory below.
void set_log_async_policy(LogAsyncPolicy policy) noexcept;

/// The process-wide policy (initially `default_log_async_policy`).
[[nodiscard]] LogAsyncPolicy log_async_policy() noexcept;

/**
 * @brief Create spdlog's async thread pool once per process.
 *
 * Returns false (never throws) when the pool cannot be created (thread
 * creation failure, allocation failure); the factory then builds
 * synchronous loggers and a notice says so.
 */
[[nodiscard]] bool ensure_log_thread_pool() noexcept;

/// Test hook: make `ensure_log_thread_pool` report a creation failure.
void set_log_thread_pool_failure_for_testing(bool fail) noexcept;

// ── health counters ───────────────────────────────────────────────────

/// What the logging layer had to give up on so far (process-wide).
struct LogHealth
{
  std::uint64_t dropped {0};  ///< queue overrun / discard (below warn)
  std::uint64_t fallback {0};  ///< warn+ written to stderr (queue full)
  std::uint64_t lost {0};  ///< warn+ that reached no sink at all
  std::uint64_t errors {0};  ///< sink / format errors (handler, guard)
  std::uint64_t dropped_calls {0};  ///< calls dropped by `log_guarded`
  std::uint64_t flush_timeouts {0};  ///< bounded flushes that timed out
};

/// The counters now.
[[nodiscard]] LogHealth log_health() noexcept;

/// Messages the async queue dropped so far (overrun + discard counters
/// of the thread pool); 0 without a pool.
[[nodiscard]] std::uint64_t log_dropped_messages() noexcept;

/**
 * @brief End-of-run report: one warning (logger AND stderr, the logger
 *        may be the broken part) when any counter is non-zero.
 */
LogHealth report_log_health() noexcept;

/**
 * @brief Count a logging failure and print a rate-limited one-line
 *        notice (at most one per 10 s) on the fallback descriptor.
 *
 * The spdlog error handler of every gtopt logger.  Never throws, never
 * logs (a failure inside it is just counted), re-entry is a no-op.
 */
void note_log_error(std::string_view what) noexcept;

/// `spdlog::set_error_handler` for the registry (loggers created through
/// it); gtopt's own loggers get the handler in the factory.  On POSIX it
/// also ignores SIGPIPE when its disposition is still the default, so a
/// closed stdout / pipe fails the write instead of killing the process.
void install_log_error_handler() noexcept;

/// Descriptor the `nonblocking` warnings fall back to and the notices
/// go to (default 2 = stderr; -1 = nowhere, the line is counted lost).
void set_log_fallback_fd(int fd) noexcept;
[[nodiscard]] int log_fallback_fd() noexcept;

/**
 * @brief Write one line to the fallback descriptor without blocking.
 *
 * `poll(POLLOUT, 0)` first, then ONE `write` of at most 4000 bytes, so a
 * pipe nobody reads or a stopped terminal is skipped (false), never
 * waited for.  A regular file on a hung NFS mount can still block in
 * `write`: no portable way around that.
 */
bool log_fallback_write(std::string_view line) noexcept;

// ── guarded sinks ─────────────────────────────────────────────────────

/**
 * @brief A sink wrapper that never lets an exception out.
 *
 * Forwards `log` / `flush` to the inner sink when its level allows it;
 * any exception is counted through `note_log_error`.
 */
class LogGuardSink final : public spdlog::sinks::sink
{
public:
  explicit LogGuardSink(spdlog::sink_ptr inner) noexcept;

  void log(const spdlog::details::log_msg& msg) override;
  void flush() override;
  void set_pattern(const std::string& pattern) override;
  void set_formatter(std::unique_ptr<spdlog::formatter> formatter) override;

  [[nodiscard]] const spdlog::sink_ptr& inner() const noexcept
  {
    return m_inner_;
  }

private:
  spdlog::sink_ptr m_inner_;
};

/// @p sink wrapped in a `LogGuardSink` (returned as is when it already
/// is one, or null).
[[nodiscard]] spdlog::sink_ptr guard_log_sink(spdlog::sink_ptr sink);

/// Every sink of @p sinks guarded.
[[nodiscard]] std::vector<spdlog::sink_ptr> guard_log_sinks(
    const std::vector<spdlog::sink_ptr>& sinks);

// ── loggers ───────────────────────────────────────────────────────────

/**
 * @brief Front logger of the `nonblocking` / `block` / `overrun_oldest`
 *        policies.
 *
 * Routes each message to one of two `spdlog::async_logger`s sharing the
 * (guarded) sinks and the thread pool: `low` (below warn) and `high`
 * (warn and above, and every flush request).  Filtering (`set_level`)
 * and `flush_on` are the front logger's.  Change the sink set by
 * building a new logger, never by mutating `sinks()` of a live one.
 */
class GtoptAsyncLogger final : public spdlog::logger
{
public:
  GtoptAsyncLogger(const std::string& name,
                   const std::vector<spdlog::sink_ptr>& sinks,
                   LogAsyncPolicy policy);

  [[nodiscard]] LogAsyncPolicy policy() const noexcept { return m_policy_; }

  /// The inner logger for messages of @p level.
  [[nodiscard]] const std::shared_ptr<spdlog::async_logger>& route(
      spdlog::level::level_enum level) const noexcept;

  std::shared_ptr<spdlog::logger> clone(std::string new_name) override;

  /// Fork child only: stop posting to the inherited queue (the child has
  /// no worker to drain it, and its mutex may be held for good) and write
  /// through the front logger's own `sinks()` on the calling thread.
  /// `redirect_loggers_after_fork` calls it after replacing those sinks.
  void write_directly_after_fork() noexcept
  {
    m_direct_.store(true, std::memory_order_release);
  }

  /// Whether `write_directly_after_fork` was called.
  [[nodiscard]] bool writes_directly() const noexcept
  {
    return m_direct_.load(std::memory_order_acquire);
  }

protected:
  void sink_it_(const spdlog::details::log_msg& msg) override;
  void flush_() override;

private:
  /// `nonblocking` warn+: bounded wait for room, post, else fallback.
  void post_priority_(const spdlog::details::log_msg& msg) noexcept;

  LogAsyncPolicy m_policy_;
  std::shared_ptr<spdlog::async_logger> m_low_;
  std::shared_ptr<spdlog::async_logger> m_high_;
  std::mutex m_priority_mutex_;
  /// Set in a fork child (`write_directly_after_fork`).
  std::atomic<bool> m_direct_ {false};
};

/// Name of every async default logger gtopt installs.
inline constexpr std::string_view log_async_logger_name = "gtopt_async";
/// Name of the synchronous default logger (`sync`, `--trace-log`).
inline constexpr std::string_view log_sync_logger_name = "gtopt_sync";

/**
 * @brief Build the default logger for @p policy over @p sinks (guarded).
 *
 * `sync`, or an async policy whose thread pool cannot be created (a
 * notice says so), gives a plain `spdlog::logger` named
 * `log_sync_logger_name`; the others a `GtoptAsyncLogger` named
 * `log_async_logger_name`.  @p level and the gtopt error handler are set.
 */
[[nodiscard]] std::shared_ptr<spdlog::logger> make_gtopt_logger(
    const std::vector<spdlog::sink_ptr>& sinks,
    LogAsyncPolicy policy,
    spdlog::level::level_enum level);

/// The policy @p logger runs under: its own for a `GtoptAsyncLogger`,
/// `overrun_oldest` for a foreign `spdlog::async_logger` (unknown, the
/// legacy assumption), `sync` otherwise.  nullopt for a null pointer.
[[nodiscard]] std::optional<LogAsyncPolicy> logger_async_policy(
    const spdlog::logger* logger) noexcept;

/**
 * @brief Make @p logger spdlog's default logger, race-free for the
 *        threads still logging through the old one.  Never throws.
 *
 * The outgoing logger is kept alive in a small ring (the last 16) so a
 * raw pointer another thread took from `default_logger_raw()` never
 * dangles.  Also re-targets the flush mechanisms (`log_flush_retarget`).
 */
void install_default_logger(
    const std::shared_ptr<spdlog::logger>& logger) noexcept;

/// Drop the retired loggers (test tear-down only: no thread may be
/// logging through an old logger).
void release_retired_loggers() noexcept;

// ── bounded flush ─────────────────────────────────────────────────────

/**
 * @brief Flush @p logger and wait, at most @p timeout, until it is on
 *        disk.  Never throws, never posts into a full queue.
 *
 * Synchronous logger: `flush()` in place (it can block on a stalled
 * sink: `sync` is documented as such).  Async logger: flush + barrier,
 * bounded wait.  Returns false on timeout (the run then enters no-wait
 * mode, see the file comment), in no-wait mode, on a failure, or in a
 * forked child without a worker.
 */
bool flush_logger_and_wait(spdlog::logger& logger,
                           std::chrono::milliseconds timeout) noexcept;

/// `flush_logger_and_wait` on the default logger.
bool flush_default_logger_and_wait(
    std::chrono::milliseconds timeout = log_exit_flush_timeout) noexcept;

/// Whether a flush timed out and later flushes do not wait.
[[nodiscard]] bool log_flush_no_wait_mode() noexcept;

/// Leave no-wait mode (tests).
void reset_log_flush_no_wait_mode() noexcept;

// ── crash / fork ──────────────────────────────────────────────────────

/**
 * @brief Install the crash / terminate flush (idempotent per process).
 *
 * Starts the crash flusher thread (Linux; a no-op elsewhere; a forked
 * child that calls it again starts its own) and chains a
 * `std::terminate` handler that flushes the default logger (bounded)
 * before the previous handler runs.  Never throws: a failure (no
 * semaphore, no thread) leaves the crash flush off, with a notice.
 */
void install_log_crash_flush() noexcept;

/// Whether `install_log_crash_flush()` started the flusher in this
/// process.
[[nodiscard]] bool log_crash_flush_installed() noexcept;

/**
 * @brief Async-signal-safe bounded flush of the default logger.
 *
 * Wakes the crash flusher thread and waits for it at most @p timeout
 * (`nanosleep` poll).  Returns at once (false) when no flusher runs in
 * this process or when called on the flusher thread itself.
 */
bool log_crash_flush_signal_safe(
    std::chrono::milliseconds timeout = log_crash_flush_timeout) noexcept;

/**
 * @brief Give a forked child its own async queue and worker.
 *
 * A child inherits the parent's queue but not its worker.  This leaks
 * the inherited pool and creates a fresh one; loggers built AFTER the
 * call use it.  Returns false (never throws) when that fails.
 */
bool restart_log_thread_pool_after_fork() noexcept;

/**
 * @brief In a fork child, point EVERY reachable logger at @p sink.
 *
 * Replaces the sinks of the default logger, of every logger in spdlog's
 * registry (`spdlog::apply_all`) and of the retired default loggers kept
 * alive by `install_default_logger`, and makes every `GtoptAsyncLogger`
 * among them write directly (`write_directly_after_fork`: its inner
 * loggers post to a queue without a worker in the child and keep their
 * own copy of the old sinks), so a call through any of them —
 * by name, through a pointer taken before the fork, or as the default —
 * writes to @p sink and never reaches a sink whose lock another parent
 * thread may have held at `fork()` time (spdlog's process-wide console
 * mutex).  The replaced sinks are kept alive, never
 * destroyed: a file sink's destructor would flush the parent's buffered
 * lines a second time.  The retired list is skipped when its own mutex
 * is held.  Child-only: in the parent it would redirect every logger
 * for good.  Never throws; a null @p sink is a no-op.
 */
void redirect_loggers_after_fork(const spdlog::sink_ptr& sink) noexcept;

}  // namespace gtopt
