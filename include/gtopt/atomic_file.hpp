/**
 * @file      atomic_file.hpp
 * @brief     The one "write a temporary, then rename it" helper of gtopt
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every file gtopt replaces while someone may be reading it (the SDDP
 * status file, the cascade progress file, cut-audit outputs, the run
 * manifest, the output certificate, sealed cut hand-offs) goes through
 * `write_file_atomic()`, `with_atomic_fd()` or `with_atomic_file()`.
 * There is no standard C++ facility for an atomic replace, so this is
 * built on the system primitives:
 *
 *  - Linux fast path (`write_file_atomic`, `with_atomic_fd`): an anonymous
 *    `O_TMPFILE` in the target's directory.  It has no name until it is
 *    complete, so a crash leaves nothing behind.  It is committed with
 *    `linkat("/proc/self/fd/N")` to a unique hidden name and `rename(2)`
 *    over the target.  When `O_TMPFILE` is refused (NFS, older kernels,
 *    some file systems: EOPNOTSUPP / EISDIR / EINVAL, or any other error)
 *    the named path below is used.  When `O_TMPFILE` opens but the link
 *    fails (EPERM / ENOENT on some overlay or FUSE mounts, `/proc` with
 *    `hidepid`), `write_file_atomic` retries once on the named path; a
 *    streaming `with_atomic_fd` producer cannot be replayed, so it
 *    returns the link error.
 *  - Named path (the fallback, and always `with_atomic_file`, whose
 *    producer may write by name): `mkostemps()` with the template
 *    `<dir>/.<name>.<pid>.XXXXXX.tmp`.  libc guarantees a unique name and
 *    an exclusive (`O_EXCL`) creation with its own retries.  The pid in
 *    the name lets `remove_stale_temps()` tell a dead writer's leftover
 *    from a live one's.
 *
 * Two writers of one path, in one process or in two, never share a
 * temporary (a fixed `<path>.tmp` let one writer truncate
 * the other's file before its rename, leaving an empty status file).
 *
 * The `.tmp` suffix is load-bearing: the output-certificate directory walk
 * skips `*.tmp`, so a temporary of a concurrent writer is never hashed
 * into a certificate.
 *
 * Path sandbox: `mkostemps` / `O_TMPFILE` open by name, outside
 * `sandbox_open_fd`.  While a sandbox is active the final path and its
 * directory are checked for write access (`sandbox_check`) BEFORE the
 * temporary is created; the temporary always lives in that same, checked
 * directory and is created exclusively (never through a symlink).  The
 * file gets the sandbox mode (0640) by `fchmod`, independent of the umask.
 *
 * Every step is checked in order and reported with the path and the errno
 * text plus its symbolic name: (a) the parent directory exists or is
 * created (through the sandbox) and is a directory; (b) the temporary is
 * created; (c) all bytes are written (EINTR / short-write loop; ENOSPC,
 * EDQUOT, EIO reported); (d) fsync and close succeed; (e) the rename
 * succeeds; (f) on any failure an RAII guard closes the descriptor and
 * removes the temporary, and a failed removal is appended to the message
 * as a note.  Nothing here throws or aborts: every function is `noexcept`
 * and reports through `std::expected` (a producer's exception is caught
 * and returned as an error).  Callers decide what a failure means; the
 * status monitor only logs a warning and the solve carries on.
 *
 * `tools/check_atomic_writes.py` (pre-commit + tools tests) refuses a new
 * hand-rolled temporary name anywhere else in source/, include/,
 * standalone/, plugins/ and the Python packages.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <sys/types.h>

namespace gtopt
{

/// Knobs of the atomic writers; the defaults fit every case output.
struct AtomicFileOptions
{
  /// Create missing parent directories (`sandbox_create_directories`).
  /// `false`: a missing parent directory is an error.
  bool create_parents {true};
  /// Apply the path sandbox checks and mode.  `false` only for files gtopt
  /// itself owns outside the case tree (the cascade's private `mkdtemp`
  /// hand-off directory under `$TMPDIR`).
  bool confine {true};
  /// Explicit mode of the file (`fchmod`, independent of the umask), e.g.
  /// 0600 for private files.  Unset: the sandbox mode (0640) with a
  /// sandbox, `0666 & ~umask` without one.
  std::optional<mode_t> mode {};
  /// Try the anonymous `O_TMPFILE` fast path first (Linux; ignored by
  /// `with_atomic_file`).  `false` forces the named `mkostemps` path.
  bool try_o_tmpfile {true};
  /// fsync the data before the rename.  `false` only for files rewritten
  /// every few hundred milliseconds whose loss on a power cut is harmless
  /// (the periodic status refresh): an fsync there could stall the writer.
  bool sync_data {true};
  /// fsync the parent directory after the rename (durable publication).
  bool sync_directory {false};
};

/// The open temporary handed to a `with_atomic_file()` producer.
struct AtomicTempFile
{
  /// Open for writing; owned by the helper (never close it; `dup()` it for
  /// an API that takes ownership of an fd, e.g. Arrow).
  int fd {-1};
  /// Its path, for producers that can only write by name.  They must
  /// write in place (`O_TRUNC`), never unlink and recreate it.
  std::filesystem::path path {};
};

/// Fills a named temporary; an error (or an exception) aborts the write:
/// the temporary is removed and the error is returned.
using AtomicFileProducer =
    std::function<std::expected<void, std::string>(const AtomicTempFile&)>;

/// Fills the temporary through its descriptor only (it may be anonymous).
using AtomicFdProducer = std::function<std::expected<void, std::string>(int)>;

/// Write @p path atomically through a NAMED temporary (`mkostemps`) that
/// @p producer fills (by descriptor or by name); fsync, close, rename.
[[nodiscard]] std::expected<void, std::string> with_atomic_file(
    const std::filesystem::path& path,
    const AtomicFileProducer& producer,
    const AtomicFileOptions& options = {}) noexcept;

/// Write @p path atomically; @p producer writes through the descriptor of
/// the temporary only (anonymous `O_TMPFILE` when available, else named).
/// For streaming producers (Arrow / Parquet: hand them a `dup()`).
[[nodiscard]] std::expected<void, std::string> with_atomic_fd(
    const std::filesystem::path& path,
    const AtomicFdProducer& producer,
    const AtomicFileOptions& options = {}) noexcept;

/// `with_atomic_fd()` writing @p bytes.
[[nodiscard]] std::expected<void, std::string> write_file_atomic(
    const std::filesystem::path& path,
    std::string_view bytes,
    const AtomicFileOptions& options = {}) noexcept;

/// Write all of @p bytes to @p fd (EINTR / short-write loop).  Errors name
/// @p what (the file), the errno text and its symbolic name.
[[nodiscard]] std::expected<void, std::string> write_all_fd(
    int fd, std::string_view bytes, std::string_view what) noexcept;

/// Early, clear check that @p dir is (or can be made, through the sandbox)
/// a directory gtopt can write: a probe temporary is created, written,
/// fsync'ed, closed and removed through the same code as the writes.
/// Not run by the writers themselves; opt-in for start-up checks.
[[nodiscard]] std::expected<void, std::string> check_writable_dir(
    const std::filesystem::path& dir) noexcept;

/// Remove the named temporaries `.<name>.<pid>.<suffix>.tmp` left in
/// @p dir by writers of `<dir>/<name>` whose process is DEAD
/// (`kill(pid, 0)` fails with ESRCH).  The temporaries of a live process
/// (this one included, or one of another user: EPERM) are never touched.
/// Returns the number removed.  Optional; nothing calls it implicitly.
/// Only meaningful for a directory written from ONE host and one pid
/// namespace (the pid of another host or container cannot be checked).
[[nodiscard]] std::expected<std::size_t, std::string> remove_stale_temps(
    const std::filesystem::path& dir, std::string_view name) noexcept;

// ── Anonymous temporaries for long-lived streams ────────────────────────

/// An anonymous `O_TMPFILE` file in @p dir, opened write-only with
/// O_CLOEXEC (mode 0666 & ~umask): it has no name, so nothing is visible
/// and a SIGKILL leaves nothing.  -1 (errno set) when the platform, the
/// file system (NFS, some FUSE) or `/proc/self/fd` does not support it.
/// Goes through the `open_tmpfile` seam.
[[nodiscard]] int open_anonymous_temp(
    const std::filesystem::path& dir) noexcept;

/// Give the anonymous file @p fd the name @p path atomically, replacing an
/// existing file: `linkat` to a unique hidden temporary beside @p path
/// (tracked by the temp registry), then `rename`.  @p fd stays open and
/// owned by the caller.  On failure nothing is left under any name.
[[nodiscard]] std::expected<void, std::string> link_anonymous_temp(
    int fd, const std::filesystem::path& path) noexcept;

// ── Test seams (unit tests only) ────────────────────────────────────────

namespace atomic_file_detail
{

/// `.<name>.<pid>.` — the prefix of every named temporary of @p path.
[[nodiscard]] std::string temp_prefix(const std::filesystem::path& path,
                                      pid_t pid) noexcept;

/// The counter value the next `O_TMPFILE` link name will use (the link
/// name is `.<name>.<pid>.t<counter>.tmp`).
[[nodiscard]] std::uint64_t peek_next_link_counter() noexcept;

/// Replacements of the system calls of the writer (nullptr = the real
/// call), to inject failures: ENOSPC / EIO from `write(2)`, a failed
/// unlink, fsync EIO, a close / fchmod / rename error, a refused or
/// failing `O_TMPFILE` open (`open_tmpfile_fn(dir, flags, mode)`) and a
/// failing `linkat(2)`.  A seam sets errno and returns -1 to fail; it
/// must still release a descriptor it is handed to close.  Process-wide:
/// set_seams() replaces every seam and returns the previous ones.
struct Seams
{
  ssize_t (*write_fn)(int, const void*, std::size_t) {nullptr};
  int (*unlink_fn)(const char*) {nullptr};
  int (*fsync_fn)(int) {nullptr};
  int (*close_fn)(int) {nullptr};
  int (*fchmod_fn)(int, mode_t) {nullptr};
  int (*rename_fn)(const char*, const char*) {nullptr};
  int (*linkat_fn)(int, const char*, int, const char*, int) {nullptr};
  int (*open_tmpfile_fn)(const char*, int, mode_t) {nullptr};
};
Seams set_seams(Seams next) noexcept;

/// Collisions of an `O_TMPFILE` link name tolerated before giving up.
inline constexpr int max_link_attempts = 16;

}  // namespace atomic_file_detail

}  // namespace gtopt
