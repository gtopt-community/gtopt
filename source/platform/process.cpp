/**
 * @file      process.cpp
 * @brief     Portable process, terminal, environment and thread helpers
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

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
#  include <csignal>

#  include <fcntl.h>
#  include <sys/resource.h>
#  include <unistd.h>
#  if defined(__linux__) || defined(__APPLE__)
#    include <pthread.h>
#  endif
#  ifdef __APPLE__
#    include <crt_externs.h>  // _NSGetEnviron
#    include <mach-o/dyld.h>  // _NSGetExecutablePath
#    include <sys/syslimits.h>  // OPEN_MAX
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

bool process_may_be_alive(std::int64_t pid) noexcept
{
  // pid <= 0 would address a process group, not a process.
  if (pid <= 0 || pid > std::int64_t {std::numeric_limits<pid_t>::max()}) {
    return false;
  }
  // Live (0) or not ours to signal (EPERM): may be alive.
  return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH;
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
#  elifdef __APPLE__
  // Darwin names only the calling thread (one argument); it keeps 64
  // bytes, the cut keeps names equal to Linux's.
  if (name == nullptr) {
    return;
  }
  const auto buf = short_thread_name(name);
  std::ignore = pthread_setname_np(buf.data());
#  endif
}

std::filesystem::path executable_path()
{
  std::error_code ec;
#  ifdef __APPLE__
  std::uint32_t size = 0;
  std::ignore = ::_NSGetExecutablePath(nullptr, &size);  // sets size
  std::string buf(size, '\0');
  if (size == 0 || ::_NSGetExecutablePath(buf.data(), &size) != 0) {
    return {};
  }
  buf.resize(std::strlen(buf.c_str()));
  // dyld reports the path it was started with (maybe relative or through
  // a symlink); /proc/self/exe is always the resolved file.
  const auto canon = std::filesystem::canonical(buf, ec);
  return ec ? std::filesystem::path {} : canon;
#  else
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::filesystem::path {} : exe;
#  endif
}

std::filesystem::path running_image_path()
{
#  ifdef __linux__
  return "/proc/self/exe";
#  else
  return executable_path();
#  endif
}

char* const* process_environment() noexcept
{
#  ifdef __APPLE__
  return *::_NSGetEnviron();
#  else
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
  return environ;
#  endif
}

int pipe_cloexec_fcntl(std::array<int, 2>& fds) noexcept
{
  if (::pipe(fds.data()) != 0) {
    return -1;
  }
  for (const int fd : fds) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl is a C API
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
      const int err = errno;
      ::close(fds[0]);
      ::close(fds[1]);
      fds = {-1, -1};
      errno = err;
      return -1;
    }
  }
  return 0;
}

int pipe_cloexec(std::array<int, 2>& fds) noexcept
{
#  ifdef __APPLE__
  return pipe_cloexec_fcntl(fds);
#  else
  return ::pipe2(fds.data(), O_CLOEXEC);
#  endif
}

namespace
{

[[nodiscard]] std::uint64_t rlim_to_u64(rlim_t v) noexcept
{
  return v == RLIM_INFINITY ? std::numeric_limits<std::uint64_t>::max()
                            : static_cast<std::uint64_t>(v);
}

}  // namespace

std::optional<OpenFileLimits> open_file_limits() noexcept
{
  rlimit rl {};
  if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) {
    return std::nullopt;
  }
  return OpenFileLimits {
      .soft = rlim_to_u64(rl.rlim_cur),
      .hard = rlim_to_u64(rl.rlim_max),
  };
}

std::optional<OpenFileLimitRaise> raise_open_file_limit() noexcept
{
  rlimit rl {};
  if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) {
    return std::nullopt;
  }
  const auto before = rlim_to_u64(rl.rlim_cur);
  const auto ceiling = static_cast<rlim_t>(open_file_limit_ceiling);
#  ifdef __APPLE__
  // macOS refuses a soft limit above OPEN_MAX (EINVAL), even when the
  // hard limit is RLIM_INFINITY.
  const rlim_t target =
      std::min({rl.rlim_max, ceiling, static_cast<rlim_t>(OPEN_MAX)});
#  else
  const rlim_t target = std::min(rl.rlim_max, ceiling);
#  endif
  if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < target) {
    rlimit raised = rl;
    raised.rlim_cur = target;
    if (::setrlimit(RLIMIT_NOFILE, &raised) == 0) {
      rl = raised;
    }
  }
  return OpenFileLimitRaise {
      .before = before,
      .after = rlim_to_u64(rl.rlim_cur),
      .hard = rlim_to_u64(rl.rlim_max),
  };
}

bool reexec_self([[maybe_unused]] const std::vector<std::string>& argv) noexcept
{
#  ifdef __linux__
  if (argv.empty()) {
    return false;
  }
  try {
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& a : argv) {
      // execv takes `char* const*` for historical reasons; it does not
      // write through the pointers.
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
      cargv.push_back(const_cast<char*>(a.c_str()));
    }
    cargv.push_back(nullptr);
    ::execv("/proc/self/exe", cargv.data());
  } catch (...) {
    return false;
  }
#  endif
  return false;
}

#else  // GTOPT_PLATFORM_WINDOWS

std::int64_t current_pid() noexcept
{
  return ::GetCurrentProcessId();
}

bool process_may_be_alive(std::int64_t pid) noexcept
{
  if (pid <= 0 || pid > std::int64_t {0xFFFFFFFF}) {
    return false;
  }
  HANDLE h = ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE,
                           static_cast<DWORD>(pid));
  if (h == nullptr) {
    // ERROR_INVALID_PARAMETER: no such process; anything else (access
    // denied) means it exists but is not ours.
    return ::GetLastError() != ERROR_INVALID_PARAMETER;
  }
  const bool running = ::WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
  ::CloseHandle(h);
  return running;
}

std::filesystem::path executable_path()
{
  std::wstring buf(MAX_PATH, L'\0');
  for (int i = 0; i < 8; ++i) {
    const DWORD n = ::GetModuleFileNameW(
        nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) {
      return {};
    }
    if (n < buf.size()) {
      buf.resize(n);
      return std::filesystem::path {buf};
    }
    buf.resize(buf.size() * 2);  // truncated: retry with a larger buffer
  }
  return {};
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
  std::ignore = ::SetThreadDescription(::GetCurrentThread(), wide.data());
}

std::filesystem::path running_image_path()
{
  return executable_path();
}

char* const* process_environment() noexcept
{
  return _environ;
}

namespace
{
/// The C runtime's fixed descriptor table (`_NHANDLE_`): low-level
/// descriptors, which Arrow's file streams use, never exceed it.
constexpr std::uint64_t windows_crt_descriptor_limit = 8192;
}  // namespace

std::optional<OpenFileLimits> open_file_limits() noexcept
{
  return OpenFileLimits {
      .soft = windows_crt_descriptor_limit,
      .hard = windows_crt_descriptor_limit,
  };
}

std::optional<OpenFileLimitRaise> raise_open_file_limit() noexcept
{
  // The stdio stream limit (default 512) is the only adjustable one; the
  // descriptor table is fixed.
  const auto before = static_cast<std::uint64_t>(::_getmaxstdio());
  if (before < windows_crt_descriptor_limit) {
    std::ignore =
        ::_setmaxstdio(static_cast<int>(windows_crt_descriptor_limit));
  }
  return OpenFileLimitRaise {
      .before = before,
      .after = static_cast<std::uint64_t>(::_getmaxstdio()),
      .hard = windows_crt_descriptor_limit,
  };
}

bool reexec_self([[maybe_unused]] const std::vector<std::string>& argv) noexcept
{
  return false;
}

#endif

}  // namespace gtopt::platform
