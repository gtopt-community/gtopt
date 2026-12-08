/**
 * @file      process.cpp
 * @brief     Portable process, terminal, environment and thread helpers
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <tuple>

#include <gtopt/platform/process.hpp>

#if GTOPT_PLATFORM_WINDOWS
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <io.h>
#  include <windows.h>
#else
#  include <unistd.h>
#  ifdef __linux__
#    include <pthread.h>
#  endif
#endif

namespace gtopt::platform
{

namespace
{

/// @p name cut to `max_thread_name_length` characters, NUL-terminated,
/// without a heap allocation (the callers are noexcept).
[[maybe_unused, nodiscard]] std::array<char, max_thread_name_length + 1>
short_thread_name(const char* name) noexcept
{
  std::array<char, max_thread_name_length + 1> buf {};
  std::ranges::copy(std::string_view {name}.substr(0, max_thread_name_length),
                    buf.begin());
  return buf;
}

}  // namespace

#if GTOPT_PLATFORM_POSIX

std::int64_t current_pid() noexcept
{
  return ::getpid();
}

bool stdout_is_terminal() noexcept
{
  return ::isatty(STDOUT_FILENO) != 0;
}

bool stderr_is_terminal() noexcept
{
  return ::isatty(STDERR_FILENO) != 0;
}

bool set_env(const std::string& name,
             const std::string& value,
             bool overwrite) noexcept
{
  // The one setenv of gtopt; callers own the thread-safety contract
  // (set the environment before starting threads, or in tests).
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  return ::setenv(name.c_str(), value.c_str(), overwrite ? 1 : 0) == 0;
}

bool unset_env(const std::string& name) noexcept
{
  // The one unsetenv of gtopt; same contract as set_env.
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  return ::unsetenv(name.c_str()) == 0;
}

void set_current_thread_name([[maybe_unused]] const char* name) noexcept
{
#  ifdef __linux__
  if (name == nullptr) {
    return;
  }
  const auto buf = short_thread_name(name);
  pthread_setname_np(pthread_self(), buf.data());
#  endif
}

#else  // GTOPT_PLATFORM_WINDOWS

std::int64_t current_pid() noexcept
{
  return ::GetCurrentProcessId();
}

bool stdout_is_terminal() noexcept
{
  return ::_isatty(1) != 0;
}

bool stderr_is_terminal() noexcept
{
  return ::_isatty(2) != 0;
}

bool set_env(const std::string& name,
             const std::string& value,
             bool overwrite) noexcept
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe): same contract as POSIX setenv
  if (!overwrite && std::getenv(name.c_str()) != nullptr) {
    return true;
  }
  return ::_putenv_s(name.c_str(), value.c_str()) == 0;
}

bool unset_env(const std::string& name) noexcept
{
  // An empty value removes the variable (_putenv_s contract).
  return ::_putenv_s(name.c_str(), "") == 0;
}

void set_current_thread_name(const char* name) noexcept
{
  if (name == nullptr) {
    return;
  }
  // SetThreadDescription takes UTF-16: convert the cut UTF-8 name into a
  // stack buffer (no heap, the function is noexcept).  Each UTF-8 byte
  // yields at most one UTF-16 unit, so the buffer always fits.
  const auto narrow = short_thread_name(name);
  std::array<wchar_t, max_thread_name_length + 1> wide {};
  constexpr int wide_size = max_thread_name_length + 1;
  if (::MultiByteToWideChar(
          CP_UTF8, 0, narrow.data(), -1, wide.data(), wide_size)
      == 0)
  {
    return;
  }
  std::ignore = ::SetThreadDescription(::GetCurrentThread(), wide.c_str());
}

#endif

}  // namespace gtopt::platform
