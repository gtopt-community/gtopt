/**
 * @file      process.hpp
 * @brief     Portable process, terminal, environment and thread helpers
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX implementations are the calls gtopt made before (getpid, isatty,
 * setenv, unsetenv, pthread_setname_np); Windows ones use
 * GetCurrentProcessId, _isatty, _putenv_s and SetThreadDescription.
 * These are the only places that change the process environment: every
 * other set / unset (tests included) goes through set_env / unset_env.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include <gtopt/platform/platform.hpp>

namespace gtopt::platform
{

/// Id of the running process (`getpid()` / `GetCurrentProcessId()`).
[[nodiscard]] std::int64_t current_pid() noexcept;

/// True when standard output is a terminal (`isatty(STDOUT_FILENO)`).
[[nodiscard]] bool stdout_is_terminal() noexcept;

/// True when standard error is a terminal (`isatty(STDERR_FILENO)`).
[[nodiscard]] bool stderr_is_terminal() noexcept;

/// Set environment variable @p name to @p value.  With @p overwrite false
/// an existing value is kept (`setenv(name, value, 0)`).  Returns false
/// when the call failed.
bool set_env(const std::string& name,
             const std::string& value,
             bool overwrite = true) noexcept;

/// Remove environment variable @p name (`unsetenv(name)`; on Windows
/// `_putenv_s(name, "")`).  Removing an unset variable succeeds.
/// Returns false when the call failed.
bool unset_env(const std::string& name) noexcept;

/// Longest thread name, without the terminating NUL: Linux keeps 16
/// bytes per thread name, and `pthread_setname_np` refuses (ERANGE) a
/// longer one instead of truncating it.
inline constexpr std::size_t max_thread_name_length = 15;

/// Name the calling thread for debuggers and `top -H` / Process
/// Explorer.  A name longer than `max_thread_name_length` characters is
/// cut to its first `max_thread_name_length` characters here, on every
/// platform, so callers may pass any name.  nullptr is a no-op.  No-op
/// on platforms without thread names.
void set_current_thread_name(const char* name) noexcept;

}  // namespace gtopt::platform
