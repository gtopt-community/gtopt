/**
 * @file      log_flush.hpp
 * @brief     Keep the gtopt log file on disk during long runs
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The `gtopt_N.log` file sink writes through stdio, so without a flush
 * the file only grows in buffer-sized chunks: a run that spends hours in
 * one MIP solve can leave a log cut mid-line at the first 4 KiB, with no
 * way to tell what it is doing or, once killed, why.  Three cheap
 * mechanisms, all controlled by one option (`--log-flush-interval`,
 * default `default_log_flush_interval_s`; `0` restores the old
 * behaviour):
 *
 *  1. a periodic flush of the default logger every interval;
 *  2. `flush_on(warn)`, so warnings and errors reach the file at once;
 *  3. `flush_log_phase_boundary()` at the run's phase boundaries (LP
 *     build done, solve start / end, write-out start / end).
 *
 * The flusher thread is never joined without a bound: a stop waits 2 s
 * at most (a flush can hang on a stalled sink under `sync` / `block`).
 *
 * The periodic flush runs on a gtopt-owned thread rather than
 * `spdlog::flush_every()`: spdlog's flusher holds the registry mutex
 * while it flushes every logger, and the solver-plugin validation child
 * (`SolverRegistry::validate_solver_subprocess`) takes that mutex right
 * after `fork()` (`spdlog::drop_all()`).  A fork landing inside a flush
 * would leave the child blocked on a mutex no thread will release.  The
 * gtopt flusher only takes its own mutex and the target logger's
 * flush path, neither of which the child touches.
 */

#pragma once

#include <chrono>
#include <memory>

namespace spdlog
{
class logger;
}  // namespace spdlog

namespace gtopt
{

/// Default `--log-flush-interval` in seconds.
inline constexpr double default_log_flush_interval_s = 5.0;

/**
 * @brief Configure the flushing of spdlog's current default logger.
 *
 * With @p interval_s > 0: start (or re-time) the periodic flusher, point
 * it at the current default logger, and set `flush_on(warn)` on that
 * logger.  With @p interval_s <= 0 (or non-finite): stop the periodic
 * flusher, set the logger's flush level back to `off`, and turn the
 * phase-boundary flushes into no-ops — the earlier behaviour.
 *
 * Call again after replacing the default logger by hand; gtopt's own
 * logger swaps (`setup_file_logging`, `install_async_default_logger`,
 * `switch_to_sync_default_logger`) re-target automatically through
 * `log_flush_retarget`.
 */
void configure_log_flush(double interval_s);

/// The active periodic flush interval in seconds; 0 when disabled.
[[nodiscard]] double log_flush_interval() noexcept;

/// Whether `configure_log_flush` enabled the flush mechanisms.
[[nodiscard]] bool log_flush_enabled() noexcept;

/**
 * @brief Point the flush mechanisms at a freshly installed logger.
 *
 * No-op while flushing is disabled.  Otherwise sets `flush_on(warn)` on
 * @p logger and makes it the periodic flusher's target.
 */
void log_flush_retarget(const std::shared_ptr<spdlog::logger>& logger);

/**
 * @brief Flush the default logger at a run-phase boundary.
 *
 * No-op while flushing is disabled (`--log-flush-interval 0`); otherwise
 * `flush_default_logger_best_effort(log_phase_flush_timeout)`.
 */
void flush_log_phase_boundary() noexcept;

/**
 * @brief Best-effort flush of spdlog's default logger, waiting for it.
 *
 * `flush_default_logger_and_wait(timeout)` (gtopt/log_async.hpp; the
 * default is `log_exit_flush_timeout`, the phase boundaries use
 * `log_phase_flush_timeout`): on an async logger it waits, bounded, until the
 * worker has written and flushed every line logged before the call (a
 * plain `flush()` only posts the request).  noexcept, so it can be
 * called immediately before `std::abort()`, `std::terminate()`, or a
 * fatal `return`.  Silently swallows any failure.  Unconditional: not
 * affected by `--log-flush-interval`.
 */
void flush_default_logger_best_effort(
    std::chrono::milliseconds timeout = std::chrono::milliseconds {
        5000}) noexcept;

}  // namespace gtopt
