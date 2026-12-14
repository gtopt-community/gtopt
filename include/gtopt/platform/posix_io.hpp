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
#include <string>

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

/// open_fd flags: unsigned so that `o_a | o_b` is a bitwise operation on
/// unsigned operands (the O_* macros are signed ints).
using open_flags = unsigned;

#if GTOPT_PLATFORM_POSIX
inline constexpr open_flags o_rdonly = static_cast<open_flags>(O_RDONLY);
inline constexpr open_flags o_wronly = static_cast<open_flags>(O_WRONLY);
inline constexpr open_flags o_rdwr = static_cast<open_flags>(O_RDWR);
inline constexpr open_flags o_creat = static_cast<open_flags>(O_CREAT);
inline constexpr open_flags o_excl = static_cast<open_flags>(O_EXCL);
inline constexpr open_flags o_trunc = static_cast<open_flags>(O_TRUNC);
inline constexpr open_flags o_append = static_cast<open_flags>(O_APPEND);
inline constexpr open_flags o_cloexec = static_cast<open_flags>(O_CLOEXEC);
inline constexpr open_flags o_nofollow = static_cast<open_flags>(O_NOFOLLOW);
inline constexpr open_flags o_directory = static_cast<open_flags>(O_DIRECTORY);
#else
inline constexpr open_flags o_rdonly = static_cast<open_flags>(_O_RDONLY);
inline constexpr open_flags o_wronly = static_cast<open_flags>(_O_WRONLY);
inline constexpr open_flags o_rdwr = static_cast<open_flags>(_O_RDWR);
inline constexpr open_flags o_creat = static_cast<open_flags>(_O_CREAT);
inline constexpr open_flags o_excl = static_cast<open_flags>(_O_EXCL);
inline constexpr open_flags o_trunc = static_cast<open_flags>(_O_TRUNC);
inline constexpr open_flags o_append = static_cast<open_flags>(_O_APPEND);
inline constexpr open_flags o_cloexec = static_cast<open_flags>(_O_NOINHERIT);
// Private bits (not UCRT flags): open_fd implements and strips them.
inline constexpr open_flags o_nofollow = 0x10000000U;
inline constexpr open_flags o_directory = 0x20000000U;
#endif

/// Signed byte count of read_fd / write_fd (-1 on error, errno set).
using io_ssize_t = std::int64_t;

/// open(2) of @p path; the descriptor, or -1 with errno set.
[[nodiscard]] int open_fd(const std::filesystem::path& path,
                          open_flags flags,
                          unsigned mode = 0) noexcept;

[[nodiscard]] io_ssize_t read_fd(int fd, void* buf, std::size_t n) noexcept;

[[nodiscard]] io_ssize_t write_fd(int fd,
                                  const void* buf,
                                  std::size_t n) noexcept;

/// close(2): 0, or -1 with errno set.
int close_fd(int fd) noexcept;

/// Keep @p fd open for the process lifetime: the descriptor is moved into
/// a deliberately-leaked set, like every plugin handle (handles are never
/// dlclose()d — solver_registry.cpp).  This exists for the race-free
/// plugin load: `dlopen("/proc/<pid>/fd/<n>")` records that string as the
/// object's link-map name, and the identity checks resolve it through the
/// descriptor's /proc symlink — which dangles the moment the descriptor
/// is closed.  Best effort: on allocation failure the descriptor is
/// closed instead (the load then misidentifies, never crashes).
void keep_fd_open(int fd) noexcept;

/// `/proc/<pid>/fd/<fd>` of THIS process (never `/proc/self/fd/<fd>`):
/// the name a race-free `dlopen` of a pinned descriptor records in the
/// link map.  A debugger reads link-map names inside its own process:
/// `/proc/self/fd/<n>` there is gdb's own descriptor (its event pipe:
/// gdb blocks forever reading it, live or on a core), while
/// `/proc/<pid>/fd/<n>` names the inferior's file (or, on a core of a
/// finished process, nothing).  "" on hosts without /proc (Windows).
[[nodiscard]] std::string proc_fd_path(int fd);

/// fsync(2) (`_commit` on Windows): 0, or -1 with errno set.
[[nodiscard]] int fsync_fd(int fd) noexcept;

/// dup(2) (`_dup` on Windows): the descriptor, or -1 with errno set.
[[nodiscard]] int dup_fd(int fd) noexcept;

/// A new descriptor for the open file of @p fd, close-on-exec
/// (`fcntl(F_DUPFD_CLOEXEC)`; Windows: `_dup`): the descriptor, or -1
/// with errno set.  For an API that takes ownership of an fd (Arrow).
[[nodiscard]] int dup_fd_cloexec(int fd) noexcept;

/// Take an exclusive lock on the directory @p dir that lasts until the
/// process exits (never released): false when another process holds it
/// or @p dir cannot be opened.  POSIX: `flock(LOCK_EX | LOCK_NB)` on an
/// `O_DIRECTORY` descriptor that stays open.  Windows: a session-local
/// named mutex per directory (canonical path, case folded).
[[nodiscard]] bool lock_directory_for_process(
    const std::filesystem::path& dir) noexcept;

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
