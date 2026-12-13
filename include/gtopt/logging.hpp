/**
 * @file      logging.hpp
 * @brief     The one place that configures spdlog for gtopt: compile-time
 *            level and lazily evaluated log-macro arguments
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Include this header, never `<spdlog/spdlog.h>` directly, and log through
 * the `SPDLOG_TRACE` ... `SPDLOG_CRITICAL` macros (enforced by
 * `tools/check_lazy_logging.py`).
 *
 * Compile-time level
 * ------------------
 * `SPDLOG_ACTIVE_LEVEL` comes from the CMake option `GTOPT_LOG_ACTIVE_LEVEL`
 * (default `trace`), set on `gtopt_core` as a PUBLIC compile definition so
 * every TU sees the same value, also the precompiled header (which used to
 * bake spdlog's own default, INFO, in and silently compile the debug/trace
 * macros out of the PCH builds only).  A Release build configured with
 * `-DGTOPT_LOG_ACTIVE_LEVEL=info` compiles every `SPDLOG_DEBUG` /
 * `SPDLOG_TRACE` out (arguments included).  The fallback below only serves
 * consumers that include gtopt headers without the CMake target.
 *
 * Lazy arguments
 * --------------
 * spdlog's own macros (`SPDLOG_LOGGER_CALL`, spdlog 1.17) and functions
 * (`spdlog::debug(fmt, args...)`) check the RUNTIME level before formatting,
 * but the ARGUMENTS are evaluated first, whatever the level: a
 * `std::format`, `as_label`, name lookup or container walk in a debug line
 * costs its full price on every call of an INFO run.  This header redefines
 * `SPDLOG_LOGGER_CALL` (the single expansion every `SPDLOG_<LEVEL>` macro
 * goes through) so the level check comes first and the argument list is
 * not evaluated at all when the line would be dropped.  Same output, same
 * source location; the backtrace ring (`enable_backtrace`, unused by gtopt)
 * keeps working because a backtrace-enabled logger still takes the call.
 *
 * Never throws: the call (arguments included) runs inside
 * `gtopt::log_guarded`, which swallows and counts any exception, so a log
 * line can be used in a `noexcept` function and never takes the run down
 * (see gtopt/log_async.hpp).
 *
 * A level chosen at run time goes through `GTOPT_LOG(level, fmt, args...)`
 * (same lazy expansion on the default logger) instead of `spdlog::log`.
 *
 * For a value that must be computed in statements before the log line, use
 * `if (gtopt::log_enabled(spdlog::level::debug)) { ... }`: it is false when
 * the level is compiled out or off at run time.
 */

#pragma once

#ifndef SPDLOG_ACTIVE_LEVEL
#  define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_TRACE
#endif

#include <atomic>
#include <cstdint>
#include <utility>

#include <spdlog/spdlog.h>

namespace gtopt
{
namespace detail
{
/// Log calls dropped by `log_guarded` (an exception while evaluating the
/// arguments, formatting or posting the line).
[[nodiscard]] inline std::atomic<std::uint64_t>&
log_dropped_calls_counter() noexcept
{
  static std::atomic<std::uint64_t> counter {0};
  return counter;
}
}  // namespace detail

/// Run one log call; whatever it throws (std::format_error, bad_alloc, a
/// sink or argument exception, a non-std exception spdlog rethrows) is
/// swallowed and counted.  Logging must never take the run down.
template<typename F>
void log_guarded(F&& call) noexcept
{
  try {
    std::forward<F>(call)();
  } catch (...) {
    detail::log_dropped_calls_counter().fetch_add(1, std::memory_order_relaxed);
  }
}
}  // namespace gtopt

#undef SPDLOG_LOGGER_CALL
#ifndef SPDLOG_NO_SOURCE_LOC
#  define SPDLOG_LOGGER_CALL(logger, level, ...) \
    (((logger)->should_log(level) || (logger)->should_backtrace()) \
         ? ::gtopt::log_guarded( \
               [&, \
                gtopt_log_loc_ = \
                    spdlog::source_loc {__FILE__, __LINE__, SPDLOG_FUNCTION}] \
               { (logger)->log(gtopt_log_loc_, level, __VA_ARGS__); }) \
         : void())
#else
#  define SPDLOG_LOGGER_CALL(logger, level, ...) \
    (((logger)->should_log(level) || (logger)->should_backtrace()) \
         ? ::gtopt::log_guarded( \
               [&] \
               { (logger)->log(spdlog::source_loc {}, level, __VA_ARGS__); }) \
         : void())
#endif

/// Lazy `spdlog::log(level, fmt, args...)` for a level chosen at run time
/// (no compile-time filter: the level is not a constant).
#define GTOPT_LOG(level, ...) \
  SPDLOG_LOGGER_CALL(spdlog::default_logger_raw(), level, __VA_ARGS__)

namespace gtopt
{

/// True when a log line of level @p lvl would be emitted: the level is
/// compiled in (`SPDLOG_ACTIVE_LEVEL`) and enabled on the default logger.
/// Guard statements that only compute a log argument with it.
[[nodiscard]] inline bool log_enabled(spdlog::level::level_enum lvl) noexcept
{
  return static_cast<int>(lvl) >= SPDLOG_ACTIVE_LEVEL
      && spdlog::default_logger_raw()->should_log(lvl);
}

}  // namespace gtopt
