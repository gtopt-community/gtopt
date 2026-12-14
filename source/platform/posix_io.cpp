/**
 * @file      posix_io.cpp
 * @brief     File-descriptor I/O on POSIX and Windows (see posix_io.hpp)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include <gtopt/platform/file_ops.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <sys/stat.h>

#if GTOPT_PLATFORM_POSIX
#  include <sys/file.h>
#  include <unistd.h>
#else
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace gtopt::platform
{

#if GTOPT_PLATFORM_POSIX

int open_fd(const std::filesystem::path& path,
            open_flags flags,
            unsigned mode) noexcept
{
  // open(2) is variadic by POSIX (the mode argument).
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return ::open(
      path.c_str(), static_cast<int>(flags), static_cast<mode_t>(mode));
}

io_ssize_t read_fd(int fd, void* buf, std::size_t n) noexcept
{
  return ::read(fd, buf, n);
}

io_ssize_t write_fd(int fd, const void* buf, std::size_t n) noexcept
{
  return ::write(fd, buf, n);
}

int close_fd(int fd) noexcept
{
  return ::close(fd);
}

std::string proc_fd_path(int fd)
{
  return std::format("/proc/{}/fd/{}", ::getpid(), fd);
}

void keep_fd_open(int fd) noexcept
{
  if (fd < 0) {
    return;
  }
  try {
    // Deliberately leaked (like plugin handles): the OS reclaims the
    // descriptor at process exit, and the /proc/<pid>/fd/<n> link-map
    // name of the race-free dlopen must stay resolvable for the process
    // lifetime.
    // Never destroyed on purpose (no static-destructor order issue).
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static auto* kept = new std::vector<int>();
    static std::mutex kept_mutex;
    const std::scoped_lock lock(kept_mutex);
    kept->push_back(fd);
  } catch (...) {  // NOLINT(bugprone-empty-catch): best effort
    std::ignore = close_fd(fd);
  }
}

int fsync_fd(int fd) noexcept
{
  return ::fsync(fd);
}

int dup_fd(int fd) noexcept
{
  return ::dup(fd);
}

int dup_fd_cloexec(int fd) noexcept
{
  return ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
}

bool lock_directory_for_process(const std::filesystem::path& dir) noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    ::close(fd);
    return false;
  }
  // The descriptor stays open on purpose: the lock is held until the
  // process exits.
  // cppcheck-suppress resourceLeak
  return true;
}

int fchmod_fd(int fd, unsigned mode) noexcept
{
  return ::fchmod(fd, static_cast<mode_t>(mode));
}

int unlink_path(const std::filesystem::path& path) noexcept
{
  return ::unlink(path.c_str());
}

int rename_path(const std::filesystem::path& from,
                const std::filesystem::path& to) noexcept
{
  return std::rename(from.c_str(), to.c_str());
}

bool fd_is_regular_file(int fd) noexcept
{
  struct stat st {};
  return ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
}

bool fd_is_private_regular_file(int fd) noexcept
{
  struct stat st {};
  return ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
      && (st.st_mode & (mode_t {S_IRWXG} | mode_t {S_IRWXO})) == 0;
}

#else  // GTOPT_PLATFORM_WINDOWS

namespace
{
/// Largest chunk of one `_read` / `_write` (their count is `unsigned`).
constexpr std::size_t max_io_chunk = 1U << 30U;
}  // namespace

int open_fd(const std::filesystem::path& path,
            open_flags flags,
            unsigned mode) noexcept
{
  if ((flags & o_directory) != 0) {
    errno = EISDIR;
    return -1;
  }
  if ((flags & o_nofollow) != 0) {
    std::error_code ec;
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec)))
    {
      errno = ELOOP;
      return -1;
    }
  }
  const auto crt_flags = static_cast<int>((flags & ~(o_nofollow | o_directory))
                                          | static_cast<open_flags>(_O_BINARY));
  const int crt_mode = (mode & 0200U) != 0 ? (_S_IREAD | _S_IWRITE) : _S_IREAD;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): CRT API
  return ::_wopen(path.c_str(), crt_flags, crt_mode);
}

io_ssize_t read_fd(int fd, void* buf, std::size_t n) noexcept
{
  const auto chunk = static_cast<unsigned>(n < max_io_chunk ? n : max_io_chunk);
  return ::_read(fd, buf, chunk);
}

io_ssize_t write_fd(int fd, const void* buf, std::size_t n) noexcept
{
  const auto chunk = static_cast<unsigned>(n < max_io_chunk ? n : max_io_chunk);
  return ::_write(fd, buf, chunk);
}

int close_fd(int fd) noexcept
{
  return ::_close(fd);
}

std::string proc_fd_path(int /*fd*/)
{
  return {};
}

void keep_fd_open(int fd) noexcept
{
  // Windows has no /proc/<pid>/fd link-map path to keep resolvable: the
  // descriptor is simply closed.
  std::ignore = ::_close(fd);
}

int fsync_fd(int fd) noexcept
{
  return ::_commit(fd);
}

int dup_fd(int fd) noexcept
{
  return ::_dup(fd);
}

int dup_fd_cloexec(int fd) noexcept
{
  // gtopt starts children with an explicit handle list (spawn.cpp), so
  // the duplicate is never handed to one
  return ::_dup(fd);
}

bool lock_directory_for_process(const std::filesystem::path& dir) noexcept
{
  // A directory cannot be locked through a descriptor: a named mutex of
  // the session per directory (its canonical path, case folded as NTFS
  // compares names), held -- never closed -- until the process exits.
  try {
    std::error_code ec;
    auto key = std::filesystem::weakly_canonical(dir, ec).native();
    if (ec || !std::filesystem::is_directory(dir, ec)) {
      return false;
    }
    for (auto& c : key) {
      c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
    }
    const auto name = std::format(L"Local\\gtopt-dir-{:016x}",
                                  std::hash<std::wstring> {}(key));
    HANDLE h = ::CreateMutexW(nullptr, TRUE, name.c_str());
    if (h == nullptr) {
      return false;
    }
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
      ::CloseHandle(h);
      return false;
    }
    return true;  // the handle is kept: held until the process exits
  } catch (...) {
    return false;
  }
}

int fchmod_fd([[maybe_unused]] int fd, [[maybe_unused]] unsigned mode) noexcept
{
  return 0;
}

int unlink_path(const std::filesystem::path& path) noexcept
{
  return ::_wunlink(path.c_str());
}

int rename_path(const std::filesystem::path& from,
                const std::filesystem::path& to) noexcept
{
  const auto ec = replace_file(from, to);
  if (!ec) {
    return 0;
  }
  // Win32 error -> errno for the callers' messages.
  switch (ec.value()) {
    case 2:  // ERROR_FILE_NOT_FOUND
    case 3:  // ERROR_PATH_NOT_FOUND
      errno = ENOENT;
      break;
    case 5:  // ERROR_ACCESS_DENIED
    case 32:  // ERROR_SHARING_VIOLATION
      errno = EACCES;
      break;
    case 17:  // ERROR_NOT_SAME_DEVICE
      errno = EXDEV;
      break;
    case 112:  // ERROR_DISK_FULL
      errno = ENOSPC;
      break;
    default:
      errno = EIO;
      break;
  }
  return -1;
}

bool fd_is_regular_file(int fd) noexcept
{
  struct _stat64 st {};
  return ::_fstat64(fd, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFREG;
}

bool fd_is_private_regular_file(int fd) noexcept
{
  return fd_is_regular_file(fd);
}

#endif

}  // namespace gtopt::platform
