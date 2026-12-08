/**
 * @file      posix_io.hpp
 * @brief     File-descriptor I/O on POSIX and on the Windows C runtime
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX: the system calls gtopt made before (`open`, `read`, `write`,
 * `close`, `fsync`, `fchmod`, `unlink`, `rename`), unchanged, behind
 * functions that take a `std::filesystem::path`.
 *
 * Windows (UCRT): `_wopen` (always `_O_BINARY`), `_read`, `_write`,
 * `_close`, `_commit`, `_wunlink`, and `replace_file` (`MoveFileExW`)
 * for the rename.  The flags map as follows:
 *
 * | flag          | Windows                                             |
 * |---------------|-----------------------------------------------------|
 * | `o_cloexec`   | `_O_NOINHERIT` (handles are not inherited)          |
 * | `o_nofollow`  | refused with `ELOOP` when the last component is a   |
 * |               | symlink or junction (checked before the open: a     |
 * |               | weaker, racy check; the handle-based check is M6)   |
 * | `o_directory` | a directory cannot be opened: `open_fd` fails with  |
 * |               | `EISDIR`, callers treat it as "no directory sync"   |
 *
 * `fchmod_fd` is a no-op that succeeds on Windows: POSIX permission bits
 * do not exist there (owner-only files need a DACL, M6), so callers that
 * *rely* on 0600 must refuse on Windows themselves (`has_posix_modes`).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

#include <gtopt/platform/platform.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#else
#  include <fcntl.h>
#  include <io.h>
#endif

namespace gtopt::platform
{

/// Whether files carry POSIX owner/permission bits (false on Windows).
inline constexpr bool has_posix_modes = !is_windows;

#if GTOPT_PLATFORM_POSIX
inline constexpr int o_rdonly = O_RDONLY;
inline constexpr int o_wronly = O_WRONLY;
inline constexpr int o_rdwr = O_RDWR;
inline constexpr int o_creat = O_CREAT;
inline constexpr int o_excl = O_EXCL;
inline constexpr int o_trunc = O_TRUNC;
inline constexpr int o_append = O_APPEND;
inline constexpr int o_cloexec = O_CLOEXEC;
inline constexpr int o_nofollow = O_NOFOLLOW;
inline constexpr int o_directory = O_DIRECTORY;
#else
inline constexpr int o_rdonly = _O_RDONLY;
inline constexpr int o_wronly = _O_WRONLY;
inline constexpr int o_rdwr = _O_RDWR;
inline constexpr int o_creat = _O_CREAT;
inline constexpr int o_excl = _O_EXCL;
inline constexpr int o_trunc = _O_TRUNC;
inline constexpr int o_append = _O_APPEND;
inline constexpr int o_cloexec = _O_NOINHERIT;
// Private bits (not UCRT flags): open_fd implements and strips them.
inline constexpr int o_nofollow = 0x10000000;
inline constexpr int o_directory = 0x20000000;
#endif

/// Signed byte count of read_fd / write_fd (-1 on error, errno set).
using io_ssize_t = std::int64_t;

/// open(2) of @p path; the descriptor, or -1 with errno set.
[[nodiscard]] int open_fd(const std::filesystem::path& path,
                          int flags,
                          unsigned mode = 0) noexcept;

[[nodiscard]] io_ssize_t read_fd(int fd, void* buf, std::size_t n) noexcept;

[[nodiscard]] io_ssize_t write_fd(int fd,
                                  const void* buf,
                                  std::size_t n) noexcept;

/// close(2): 0, or -1 with errno set.
int close_fd(int fd) noexcept;

/// fsync(2) (`_commit` on Windows): 0, or -1 with errno set.
[[nodiscard]] int fsync_fd(int fd) noexcept;

/// fchmod(2); a no-op returning 0 on Windows (see the file comment).
[[nodiscard]] int fchmod_fd(int fd, unsigned mode) noexcept;

/// unlink(2): 0, or -1 with errno set.
[[nodiscard]] int unlink_path(const std::filesystem::path& path) noexcept;

/// rename(2) (replace the target): 0, or -1 with errno set.
[[nodiscard]] int rename_path(const std::filesystem::path& from,
                              const std::filesystem::path& to) noexcept;

/// Whether @p fd refers to a regular file (fstat + S_ISREG).
[[nodiscard]] bool fd_is_regular_file(int fd) noexcept;

/// Whether @p fd is a regular file without group/other permission bits.
/// Windows: a regular file (no mode bits; the owner-only DACL check is
/// M6 -- see docs/design/windows-port.md, section 3.4).
[[nodiscard]] bool fd_is_private_regular_file(int fd) noexcept;

}  // namespace gtopt::platform
