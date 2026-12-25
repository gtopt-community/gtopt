/**
 * @file      path_sandbox.hpp
 * @brief     Opt-in path sandbox: confine case-supplied reads and writes
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A case names many files: the planning JSON, `input_directory` tables,
 * `system_file`, `user_constraint_file`, solver `param_file`, cut and
 * basis files, and every output, log, dump and cache path.  Without a
 * sandbox each of them may be absolute or contain `..`, so one case can
 * read or overwrite any file the gtopt process can reach.  That is the
 * intended behaviour for a single user running their own cases, and it
 * stays the default.
 *
 * With a sandbox installed (`--sandbox-root DIR`, or `$GTOPT_SANDBOX_ROOT`
 * for services) every case path is resolved and must lie beneath the
 * root (or, for reads only, beneath one of the extra read-only roots);
 * a violation is a hard error naming the path.  Additionally, while a
 * sandbox is active:
 *
 *  - files are opened with `openat2(RESOLVE_BENEATH)` relative to a
 *    directory fd of the root where the I/O goes through
 *    `sandbox_open_fd()` (Arrow / Parquet tables, cut files, LP-name
 *    spill files), so a symlink swapped in after the check cannot escape;
 *    on kernels without `openat2` the canonical-path check is the guard;
 *  - a file that is written is never followed through a symlink
 *    (`O_NOFOLLOW` semantics on the last component);
 *  - `--sandbox-no-symlinks` refuses every symlink below the root
 *    (`RESOLVE_NO_SYMLINKS`);
 *  - new files get mode 0640 and new directories 0750, independent of
 *    the umask;
 *  - parse errors no longer echo bytes of the file that failed.
 *
 * Paths gtopt itself owns are not case paths and are not confined:
 * `/proc` readings, installed resources (`share/gtopt`), solver plugins
 * (see the plugin checks), and private temp files under `$TMPDIR`
 * created with `mkdtemp`.
 *
 * The sandbox is process-wide: install it once at start-up, before any
 * worker thread exists; it is read-only afterwards.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace gtopt
{

/// What a path is used for.
enum class SandboxAccess : std::uint8_t
{
  read = 0,
  write,
};

/// Environment variable naming the sandbox root (CLI `--sandbox-root`).
inline constexpr std::string_view k_sandbox_root_env = "GTOPT_SANDBOX_ROOT";
/// Colon-separated extra read-only roots (CLI `--sandbox-read-root`).
inline constexpr std::string_view k_sandbox_read_roots_env =
    "GTOPT_SANDBOX_READ_ROOTS";
/// Boolean: refuse every symlink below the roots (CLI
/// `--sandbox-no-symlinks`).
inline constexpr std::string_view k_sandbox_no_symlinks_env =
    "GTOPT_SANDBOX_NO_SYMLINKS";

/// File mode of files created while a sandbox is active.
inline constexpr unsigned k_sandbox_file_mode = 0640;
/// Mode of directories created while a sandbox is active.
inline constexpr unsigned k_sandbox_dir_mode = 0750;

struct PathSandboxConfig
{
  /// Read-write root.  Relative paths are taken against the current
  /// directory when the sandbox is created.
  std::filesystem::path root {};
  /// Extra roots that may only be read (shared reference data).
  std::vector<std::filesystem::path> read_roots {};
  /// Refuse any symlink below a root, even one that stays inside.
  bool no_symlinks {false};
};

/// Error thrown by `sandbox_require*()` (call sites that already report
/// failures through exceptions).
class SandboxViolation : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/// An immutable set of roots plus the rules above.
class PathSandbox
{
public:
  /// Validate @p config: the root must be an existing directory, every
  /// read root too.  Opens one directory fd per root (closed with the last
  /// copy of the sandbox).
  [[nodiscard]] static std::expected<PathSandbox, std::string> create(
      const PathSandboxConfig& config);

  /// Is @p path allowed for @p access?  Returns the absolute, lexically
  /// normalised path on success, or a message naming the path and the
  /// reason (outside the roots, escapes through a symlink, symlink refused,
  /// write through a symlink, write below a read-only root).
  [[nodiscard]] std::expected<std::filesystem::path, std::string> check(
      const std::filesystem::path& path, SandboxAccess access) const;

  /// `open(2)` @p path with @p flags (`O_CLOEXEC` always added; `O_NOFOLLOW`
  /// added for writes) after `check()`, through `openat2(RESOLVE_BENEATH
  /// [| RESOLVE_NO_SYMLINKS])` on the root's directory fd when the kernel
  /// has it.  A file created here gets `k_sandbox_file_mode`.  The caller
  /// owns the returned fd.
  [[nodiscard]] std::expected<int, std::string> open_fd(
      const std::filesystem::path& path, int flags, SandboxAccess access) const;

  /// `create_directories` below the read-write root; every directory
  /// created gets `k_sandbox_dir_mode`.
  [[nodiscard]] std::expected<void, std::string> create_directories(
      const std::filesystem::path& path) const;

  [[nodiscard]] const std::filesystem::path& root() const noexcept;
  [[nodiscard]] std::vector<std::filesystem::path> read_roots() const;
  [[nodiscard]] bool no_symlinks() const noexcept;

  /// One line for the run log, e.g. `path sandbox: /srv/case (read-only:
  /// /srv/ref; symlinks refused)`.
  [[nodiscard]] std::string describe() const;

private:
  struct Impl;
  explicit PathSandbox(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> m_impl_;
};

// ── Process-wide sandbox ────────────────────────────────────────────────

/// Install the process-wide sandbox.  Fails (and leaves the previous
/// state) when @p config is invalid.  Call before starting threads.
[[nodiscard]] std::expected<void, std::string> install_path_sandbox(
    const PathSandboxConfig& config);

/// Remove the process-wide sandbox (tests).  A reader that still holds the
/// pointer returned by `active_path_sandbox()` keeps the old sandbox (and
/// its root fds) alive until it drops it.
void clear_path_sandbox() noexcept;

/// The installed sandbox, or nullptr.  Shared ownership: a later
/// `install_path_sandbox` / `clear_path_sandbox` never frees the sandbox
/// under a reader that is still using it.
[[nodiscard]] std::shared_ptr<const PathSandbox> active_path_sandbox() noexcept;

/// Is a sandbox installed?  (Lock-free; no reference is taken.)
[[nodiscard]] bool path_sandbox_active() noexcept;

/// Sandbox config from `$GTOPT_SANDBOX_ROOT`, `$GTOPT_SANDBOX_READ_ROOTS`
/// and `$GTOPT_SANDBOX_NO_SYMLINKS`; `std::nullopt` when no root is set.
[[nodiscard]] std::optional<PathSandboxConfig> path_sandbox_config_from_env();

// ── Gates used at the I/O sites (no-ops without a sandbox) ──────────────

/// `active_path_sandbox()->check()`, or success when no sandbox is set.
[[nodiscard]] std::expected<void, std::string> sandbox_check(
    const std::filesystem::path& path, SandboxAccess access);

/// As `sandbox_check`, throwing `SandboxViolation` prefixed by @p what.
void sandbox_require(const std::filesystem::path& path,
                     SandboxAccess access,
                     std::string_view what);

/// Gate for a file about to be written by a stream that opens by path
/// (std::ofstream, spdlog sinks, solver plugins): `check(write)`, and when
/// the file does not exist yet it is created empty through `open_fd`, so it
/// gets the sandbox mode and is never a dangling symlink target.  Throws
/// `SandboxViolation`.  No-op without a sandbox.
void sandbox_require_write(const std::filesystem::path& path,
                           std::string_view what);

/// `open(2)` through the sandbox when one is active, plain `open(2)`
/// (with `O_CLOEXEC`, mode 0666 & ~umask) otherwise.
[[nodiscard]] std::expected<int, std::string> sandbox_open_fd(
    const std::filesystem::path& path, int flags, SandboxAccess access);

/// `std::filesystem::create_directories` without a sandbox; the confined,
/// mode-0750 variant with one.  Success when the directory exists.
[[nodiscard]] std::expected<void, std::string> sandbox_create_directories(
    const std::filesystem::path& path);

/// Drop-in for `std::filesystem::create_directories(path, ec)`.  Without a
/// sandbox it IS that call.  With one, a violation is logged at error level
/// and reported as `std::errc::permission_denied`.
bool sandbox_create_directories(const std::filesystem::path& path,
                                std::error_code& ec);

/// Drop-in for the throwing `std::filesystem::create_directories(path)`;
/// a violation throws `SandboxViolation`.
bool sandbox_create_directories_or_throw(const std::filesystem::path& path);

/// Drop-in for `std::ofstream(path, mode)`.  With a sandbox, the path goes
/// through `sandbox_require_write`; a violation is logged at error level and
/// the returned stream is not open, so the caller's `if (!out)` handles it.
[[nodiscard]] std::ofstream sandbox_ofstream(
    const std::filesystem::path& path,
    std::ios::openmode mode = std::ios::out | std::ios::trunc);

/// Drop-in for `std::ifstream(path, mode)` (read check; same failure
/// behaviour as `sandbox_ofstream`).
[[nodiscard]] std::ifstream sandbox_ifstream(
    const std::filesystem::path& path, std::ios::openmode mode = std::ios::in);

// ── Pure helpers (exposed for unit tests) ───────────────────────────────

/// True when @p path equals @p root or lies beneath it, comparing the
/// lexically normalised component sequences (no filesystem access).  An
/// empty @p root contains nothing (false).
[[nodiscard]] bool path_is_beneath(const std::filesystem::path& path,
                                   const std::filesystem::path& root);

/// Why @p rel cannot be used as a path below a base directory taken from
/// user data (a credential's `inputs[].path`, a `<Class>@<field>` table
/// reference, ...), or `std::nullopt` when it is safe: it must be
/// non-empty, relative (no root name / root directory) and must not have
/// a `..` component.  Pure: no filesystem access.
[[nodiscard]] std::optional<std::string> unsafe_relative_path(
    std::string_view rel);

/// As `unsafe_relative_path`, for a value that must be ONE path component
/// (a cascade level name used as a sub-directory): additionally no `/`
/// (nor `\`), and not `.`.  On Windows also none of `< > : " | ? *`, no
/// control character, no trailing dot or space, and not a reserved device
/// name (CON, PRN, AUX, NUL, COM1-9, LPT1-9).
[[nodiscard]] std::optional<std::string> unsafe_path_component(
    std::string_view name);

namespace detail
{

/// The open of `PathSandbox::open_fd` on a kernel without `openat2`
/// (ENOSYS: old kernels, seccomp filters): @p rel (relative to the
/// directory fd @p root_fd, the canonical path the sandbox checked) is
/// walked one component at a time with `openat(O_DIRECTORY | O_NOFOLLOW)`
/// and the last one is opened with `O_NOFOLLOW`, so a symlink planted in
/// the path after the check fails with ELOOP instead of being followed
/// out of the root.  A `..` component fails with EXDEV.  POSIX only
/// (-1 / ENOSYS elsewhere).  Returns the fd or -1 with errno set.
[[nodiscard]] int sandbox_openat_nofollow(int root_fd,
                                          const std::filesystem::path& rel,
                                          int flags,
                                          unsigned mode) noexcept;

/// TEST-ONLY (`GTOPT_TEST_HOOKS`; a no-op otherwise): make `open_fd`
/// behave as if the kernel had no `openat2`.
void set_sandbox_force_no_openat2(bool enable) noexcept;

}  // namespace detail

}  // namespace gtopt
