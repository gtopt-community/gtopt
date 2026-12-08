/**
 * @file      process.cpp
 * @brief     Portable process, terminal, environment and thread helpers
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstdint>
#include <cstdlib>
#include <string>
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
  pthread_setname_np(pthread_self(), name);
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
  // SetThreadDescription takes UTF-16; thread names are ASCII.
  std::wstring wide;
  for (const char* p = name; *p != '\0'; ++p) {
    wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
  }
  std::ignore = ::SetThreadDescription(::GetCurrentThread(), wide.c_str());
}

#endif

}  // namespace gtopt::platform
