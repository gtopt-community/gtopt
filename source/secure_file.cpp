/**
 * @file      secure_file.cpp
 * @brief     Portable "open without following symlinks" file reads
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstdint>
#include <format>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <utility>

#include <gtopt/logging.hpp>
#include <gtopt/secure_file.hpp>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace gtopt
{

namespace fs = std::filesystem;

std::string owner_problem(const FileOwner& owner, unsigned required_uid)
{
  if (owner.uid != required_uid) {
    return std::format(
        "owned by uid {}, must be owned by uid {}", owner.uid, required_uid);
  }
  if (owner.group_or_world_writable) {
    return "group- or world-writable";
  }
  return {};
}

void warn_owner_check_skipped(std::string_view what)
{
  if constexpr (owner_checks_supported()) {
    return;
  }
  static std::mutex mutex;
  static std::set<std::string, std::less<>> logged;
  const std::scoped_lock lock {mutex};
  if (logged.contains(what)) {
    return;
  }
  logged.emplace(what);
  SPDLOG_WARN(
      "{}: the owner / permission check is skipped on this platform (no "
      "POSIX owner); protect the directory with ACLs (writable only by "
      "Administrators / the owning account)",
      what);
}

#ifdef _WIN32

namespace
{

[[nodiscard]] std::string win_error(DWORD code)
{
  return std::system_category().message(static_cast<int>(code));
}

class HandleCloser
{
public:
  explicit HandleCloser(HANDLE h) noexcept
      : m_h_(h)
  {
  }
  HandleCloser(const HandleCloser&) = delete;
  HandleCloser& operator=(const HandleCloser&) = delete;
  HandleCloser(HandleCloser&&) = delete;
  HandleCloser& operator=(HandleCloser&&) = delete;
  ~HandleCloser() { ::CloseHandle(m_h_); }

private:
  HANDLE m_h_;
};

}  // namespace

std::expected<PathInfo, std::string> path_info_nofollow(
    const fs::path& /*path*/)
{
  return PathInfo {};
}

std::expected<NoFollowRead, std::string> read_file_nofollow(
    const fs::path& path, std::size_t max_bytes)
{
  // FILE_FLAG_OPEN_REPARSE_POINT opens the reparse point itself instead of
  // its target, so a symlink / junction is seen (and refused) below.
  const HANDLE h = ::CreateFileW(path.c_str(),
                                 GENERIC_READ,
                                 FILE_SHARE_READ,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT,
                                 nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return std::unexpected(std::format(
        "cannot open {}: {}", path.string(), win_error(::GetLastError())));
  }
  const HandleCloser closer {h};

  BY_HANDLE_FILE_INFORMATION info {};
  if (::GetFileInformationByHandle(h, &info) == 0) {
    return std::unexpected(std::format(
        "cannot stat {}: {}", path.string(), win_error(::GetLastError())));
  }
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return std::unexpected(
        std::format("{} is a symlink (refused)", path.string()));
  }
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
      || ::GetFileType(h) != FILE_TYPE_DISK)
  {
    return std::unexpected(
        std::format("{} is not a regular file", path.string()));
  }
  const auto size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32U)
      | info.nFileSizeLow;
  if (size > max_bytes) {
    return std::unexpected(std::format("{} is too large", path.string()));
  }

  NoFollowRead out;
  out.identity = {
      .device = info.dwVolumeSerialNumber,
      .index = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32U)
          | info.nFileIndexLow,
  };
  out.content.assign(static_cast<std::size_t>(size), '\0');
  std::size_t done = 0;
  while (done < out.content.size()) {
    DWORD n = 0;
    const auto want = static_cast<DWORD>(out.content.size() - done);
    if (::ReadFile(h, out.content.data() + done, want, &n, nullptr) == 0) {
      return std::unexpected(std::format(
          "cannot read {}: {}", path.string(), win_error(::GetLastError())));
    }
    if (n == 0) {
      break;
    }
    done += n;
  }
  out.content.resize(done);
  return out;
}

#else  // POSIX

namespace
{

/// errno text, thread-safe (std::strerror is not).
[[nodiscard]] std::string errno_message(int err)
{
  return std::error_code {err, std::generic_category()}.message();
}

[[nodiscard]] FileOwner owner_of(const struct stat& st) noexcept
{
  return {
      .uid = static_cast<unsigned>(st.st_uid),
      .group_or_world_writable =
          (st.st_mode & (mode_t {S_IWGRP} | mode_t {S_IWOTH})) != 0,
      .group_or_world_accessible =
          (st.st_mode & (mode_t {S_IRWXG} | mode_t {S_IRWXO})) != 0,
  };
}

[[nodiscard]] FileIdentity identity_of(const struct stat& st) noexcept
{
  return {
      .device = static_cast<std::uint64_t>(st.st_dev),
      .index = static_cast<std::uint64_t>(st.st_ino),
  };
}

class FdCloser
{
public:
  explicit FdCloser(int fd) noexcept
      : m_fd_(fd)
  {
  }
  FdCloser(const FdCloser&) = delete;
  FdCloser& operator=(const FdCloser&) = delete;
  FdCloser(FdCloser&&) = delete;
  FdCloser& operator=(FdCloser&&) = delete;
  ~FdCloser() { ::close(m_fd_); }

private:
  int m_fd_;
};

}  // namespace

std::expected<PathInfo, std::string> path_info_nofollow(const fs::path& path)
{
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) {
    return std::unexpected(
        std::format("cannot stat {}: {}", path.string(), errno_message(errno)));
  }
  return PathInfo {
      .identity = identity_of(st),
      .owner = owner_of(st),
  };
}

std::expected<NoFollowRead, std::string> read_file_nofollow(
    const fs::path& path, std::size_t max_bytes)
{
  // O_NONBLOCK: opening a FIFO must not block; it is refused below.
  // ::open is variadic by POSIX and is the only way to pass O_NOFOLLOW
  // (no std / non-variadic equivalent; a wrapper would still call it).
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
  const int fd =
      ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  // NOLINTEND(cppcoreguidelines-pro-type-vararg)
  if (fd < 0) {
    if (errno == ELOOP) {
      return std::unexpected(
          std::format("{} is a symlink (refused)", path.string()));
    }
    return std::unexpected(
        std::format("cannot open {}: {}", path.string(), errno_message(errno)));
  }
  const FdCloser closer {fd};

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    return std::unexpected(
        std::format("cannot stat {}: {}", path.string(), errno_message(errno)));
  }
  if (!S_ISREG(st.st_mode)) {
    return std::unexpected(
        std::format("{} is not a regular file", path.string()));
  }
  if (std::cmp_greater(st.st_size, max_bytes)) {
    return std::unexpected(std::format("{} is too large", path.string()));
  }

  NoFollowRead out;
  out.identity = identity_of(st);
  out.owner = owner_of(st);
  out.content.assign(static_cast<std::size_t>(st.st_size), '\0');
  std::size_t done = 0;
  while (done < out.content.size()) {
    const auto n =
        ::read(fd, out.content.data() + done, out.content.size() - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      // An I/O error is an error, never a truncated "success" (a partial
      // key would surface later as a misleading bad key / signature).
      return std::unexpected(std::format(
          "cannot read {}: {}", path.string(), errno_message(errno)));
    }
    if (n == 0) {
      break;  // the file shrank since fstat: what was there is the content
    }
    done += static_cast<std::size_t>(n);
  }
  out.content.resize(done);
  return out;
}

#endif

}  // namespace gtopt
