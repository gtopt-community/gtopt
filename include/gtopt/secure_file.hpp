/**
 * @file      secure_file.hpp
 * @brief     Portable "open without following symlinks" file reads
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Used for trusted key files (run policy, cut and release trust
 * directories).  POSIX: `open(O_NOFOLLOW)` + `fstat`; Windows:
 * `CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT)` and a reparse point
 * (symlink, junction, mount point) is refused.  The POSIX owner /
 * permission check has no Windows counterpart (ACLs): there it is
 * skipped and `warn_owner_check_skipped()` logs that once.
 */

#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace gtopt
{

/// Identity of an opened file: (st_dev, st_ino) on POSIX, (volume serial,
/// file index) on Windows.
struct FileIdentity
{
  std::uint64_t device {};
  std::uint64_t index {};

  [[nodiscard]] friend constexpr auto operator<=>(
      const FileIdentity&, const FileIdentity&) = default;
};

/// POSIX owner and write bits of an opened file (absent on Windows).
struct FileOwner
{
  unsigned uid {};
  bool group_or_world_writable {};
  /// Any group / world permission bit (read, write or execute) is set:
  /// a secret key file must be owner-only (0600 / 0400).
  bool group_or_world_accessible {};
};

/// Content and identity of a file read without following symlinks.
struct NoFollowRead
{
  std::string content {};
  FileIdentity identity {};
  /// nullopt where the platform has no POSIX owner (Windows).
  std::optional<FileOwner> owner {};
};

/// True where owner / permission checks are meaningful (POSIX).
[[nodiscard]] constexpr bool owner_checks_supported() noexcept
{
#ifdef _WIN32
  return false;
#else
  return true;
#endif
}

/// Owner problem of @p owner against @p required_uid, empty when safe.
[[nodiscard]] std::string owner_problem(const FileOwner& owner,
                                        unsigned required_uid);

/// What `lstat` tells about a path itself (the link, not its target).
struct PathInfo
{
  /// nullopt on Windows (the opened handle is checked there instead).
  std::optional<FileIdentity> identity {};
  /// nullopt on Windows (no POSIX owner).
  std::optional<FileOwner> owner {};
};

/// Identity and owner of @p path itself, without following a symlink; both
/// empty on Windows; an error when it cannot be stat'ed (POSIX).
[[nodiscard]] std::expected<PathInfo, std::string> path_info_nofollow(
    const std::filesystem::path& path);

/// Open @p path without following a symlink in its final component and
/// read it whole.  Refused: a symlink / reparse point, anything that is not
/// a regular file, a file over @p max_bytes.  An error message names the
/// path and the reason ("is a symlink (refused)", "is not a regular
/// file", "is too large", "cannot open ...").
[[nodiscard]] std::expected<NoFollowRead, std::string> read_file_nofollow(
    const std::filesystem::path& path, std::size_t max_bytes);

/// Log once per process that the owner / permission check of @p what
/// (e.g. "trusted key files") is skipped on this platform.  No-op on POSIX.
void warn_owner_check_skipped(std::string_view what);

}  // namespace gtopt
