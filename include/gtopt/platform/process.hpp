/**
 * @file      process.hpp
 * @brief     Portable process, terminal, environment and thread helpers
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX implementations are the calls gtopt made before (getpid, isatty,
 * setenv, unsetenv, pthread_setname_np, /proc/self/exe, environ, pipe2);
 * macOS ones differ where Darwin lacks the Linux call (thread names,
 * _NSGetExecutablePath, _NSGetEnviron, pipe + fcntl); Windows ones use
 * GetCurrentProcessId, _isatty, _putenv_s, SetThreadDescription and
 * GetModuleFileNameW.
 * These are the only places that change the process environment: every
 * other set / unset (tests included) goes through set_env / unset_env.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <gtopt/platform/platform.hpp>

namespace gtopt::platform
{

/// Id of the running process (`getpid()` / `GetCurrentProcessId()`).
[[nodiscard]] std::int64_t current_pid() noexcept;

/// Whether process @p pid may still be running: true when it is alive or
/// when this process may not query it (POSIX `kill(pid, 0)` EPERM,
/// Windows access denied); false only when it surely does not exist.
[[nodiscard]] bool process_may_be_alive(std::int64_t pid) noexcept;

/// Absolute path of the running executable: `/proc/self/exe` resolved
/// (Linux), `_NSGetExecutablePath` made canonical (macOS),
/// `GetModuleFileNameW` (Windows).  Empty when it cannot be determined.
[[nodiscard]] std::filesystem::path executable_path();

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

/// Soft and hard limits of open files of the process (`RLIMIT_NOFILE`).
/// An unlimited value is `std::numeric_limits<std::uint64_t>::max()`.
struct OpenFileLimits
{
  std::uint64_t soft {0};
  std::uint64_t hard {0};
};

/// The open-file limits of the process; nullopt when the query failed.
/// Windows has no `RLIMIT_NOFILE`: Arrow opens files as C
/// runtime descriptors (`_wsopen_s`), whose table holds at most 8192
/// entries whatever the process does, so both limits are 8192 there.
[[nodiscard]] std::optional<OpenFileLimits> open_file_limits() noexcept;

/// Ceiling of `raise_open_file_limit`: enough for the
/// `per_scene` output layout of any real case, far from the multi-million
/// hard limits some hosts set (a huge soft limit slows down code that
/// walks every descriptor, e.g. close-on-fork loops).
inline constexpr std::uint64_t open_file_limit_ceiling = 65'536;

/// The soft open-file limit before and after `raise_open_file_limit`.
struct OpenFileLimitRaise
{
  std::uint64_t before {0};
  std::uint64_t after {0};
  std::uint64_t hard {0};
};

/// Raise the soft open-file limit towards the hard one, at most to
/// `open_file_limit_ceiling` (`setrlimit`; on macOS also at most
/// `OPEN_MAX`, which the kernel enforces); a soft limit already above the
/// ceiling is left alone.  Called once at the start of a run: the
/// `per_scene` output layout keeps one file per (stream, scene) open while
/// a scene is written.  Windows: the C runtime's descriptor table is fixed
/// (`open_file_limits`); the stdio stream limit is raised to it with
/// `_setmaxstdio`.  nullopt when the limit cannot be read.
std::optional<OpenFileLimitRaise> raise_open_file_limit() noexcept;

/// Replace the running process by a fresh run of the same executable
/// (`execv("/proc/self/exe", argv)`), keeping the pid and the current
/// environment.  @p argv is the full argument vector, `argv[0]` included.
/// Used once, at the very start of `main`, by opt-in switches that have
/// to act before the process starts (`--malloc-thp`: jemalloc reads
/// `$MALLOC_CONF` at its first allocation).  Does not return on success;
/// returns false when the platform has no such call (Windows, macOS) or
/// the exec failed -- the caller then just carries on in this process.
bool reexec_self(const std::vector<std::string>& argv) noexcept;

/// A path that opens the image of the running executable for reading:
/// `/proc/self/exe` on Linux (the running image even when the file on
/// disk was replaced or deleted since), `executable_path()` elsewhere.
/// For hashing / inspecting the binary itself.
[[nodiscard]] std::filesystem::path running_image_path();

/// The process environment block: `environ` (macOS: `*_NSGetEnviron()`,
/// a shared library cannot use `environ` there; Windows: `_environ`).
[[nodiscard]] char* const* process_environment() noexcept;

#if GTOPT_PLATFORM_POSIX
/// `pipe2(fds, O_CLOEXEC)`: a pipe whose two ends are close-on-exec.
/// Linux uses pipe2 (atomic); macOS has no pipe2 and uses
/// `pipe_cloexec_fcntl`.  0 on success, -1 with errno on failure.
[[nodiscard]] int pipe_cloexec(std::array<int, 2>& fds) noexcept;

/// `pipe` + `fcntl(FD_CLOEXEC)` on both ends: the pipe2-less fallback
/// (not atomic: a fork on another thread between the two calls inherits
/// the ends).  On every POSIX build so it is tested on Linux too.
[[nodiscard]] int pipe_cloexec_fcntl(std::array<int, 2>& fds) noexcept;
#endif

}  // namespace gtopt::platform
