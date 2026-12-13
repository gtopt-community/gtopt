/**
 * @file      atomic_file.cpp
 * @brief     The one "write a temporary, then rename it" helper of gtopt
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Nothing in this file may throw out of a public function: each body runs
 * inside a try/catch that turns any exception (filesystem_error,
 * bad_alloc while formatting a message, a producer's exception) into an
 * error value.  The last-resort messages fit the small-string buffer, so
 * building them cannot allocate.
 */

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <format>
#include <new>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>

#include <gtopt/atomic_file.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/temp_registry.hpp>

#if GTOPT_PLATFORM_WINDOWS
#  include <random>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

using atomic_file_detail::max_link_attempts;
/// Length of the `.tmp` suffix of the `mkostemps` template.
constexpr int temp_suffix_len = 4;

using WriteFn = ssize_t (*)(int, const void*, std::size_t);
using UnlinkFn = int (*)(const char*);
using FsyncFn = int (*)(int);
using CloseFn = int (*)(int);
using FchmodFn = int (*)(int, mode_t);
using RenameFn = int (*)(const char*, const char*);
using LinkatFn = int (*)(int, const char*, int, const char*, int);
using OpenTmpfileFn = int (*)(const char*, int, mode_t);

/// Counter of the `O_TMPFILE` link names.
[[nodiscard]] std::atomic<std::uint64_t>& link_counter() noexcept
{
  static std::atomic<std::uint64_t> counter {0};
  return counter;
}

/// Test seams (nullptr = the real system call).
struct SeamSlots
{
  std::atomic<WriteFn> write {nullptr};
  std::atomic<UnlinkFn> unlink {nullptr};
  std::atomic<FsyncFn> fsync {nullptr};
  std::atomic<CloseFn> close {nullptr};
  std::atomic<FchmodFn> fchmod {nullptr};
  std::atomic<RenameFn> rename {nullptr};
  std::atomic<LinkatFn> linkat {nullptr};
  std::atomic<OpenTmpfileFn> open_tmpfile {nullptr};
};

[[nodiscard]] SeamSlots& seams() noexcept
{
  static SeamSlots slots;
  return slots;
}

template<typename Fn>
[[nodiscard]] Fn seam_of(const std::atomic<Fn>& slot) noexcept
{
  return slot.load(std::memory_order_acquire);
}

[[nodiscard]] std::string_view atomic_errno_name(int err) noexcept
{
  switch (err) {
    case EACCES:
      return "EACCES";
    case EPERM:
      return "EPERM";
    case EROFS:
      return "EROFS";
    case ENOSPC:
      return "ENOSPC";
#ifdef EDQUOT
    case EDQUOT:
      return "EDQUOT";
#endif
    case EIO:
      return "EIO";
    case EMFILE:
      return "EMFILE";
    case ENFILE:
      return "ENFILE";
    case EEXIST:
      return "EEXIST";
    case ENOENT:
      return "ENOENT";
    case ENOTDIR:
      return "ENOTDIR";
    case EISDIR:
      return "EISDIR";
    case ELOOP:
      return "ELOOP";
    case EXDEV:
      return "EXDEV";
    case EBUSY:
      return "EBUSY";
    case ENAMETOOLONG:
      return "ENAMETOOLONG";
    case EFBIG:
      return "EFBIG";
    case EINVAL:
      return "EINVAL";
    case EOPNOTSUPP:
      return "EOPNOTSUPP";
    case EBADF:
      return "EBADF";
    default:
      return "errno";
  }
}

/// `<text> (<NAME>)`, thread-safe (no strerror).
[[nodiscard]] std::string atomic_errno_text(int err)
{
  return std::format("{} ({})",
                     std::error_code {err, std::generic_category()}.message(),
                     atomic_errno_name(err));
}

[[nodiscard]] ssize_t atomic_write(int fd, const void* buf, std::size_t n)
{
  if (const auto seam = seam_of(seams().write); seam != nullptr) {
    return seam(fd, buf, n);
  }
  return platform::write_fd(fd, buf, n);
}

/// unlink(2); ENOENT counts as success.  Returns 0 or the errno.
[[nodiscard]] int atomic_unlink(const fs::path& p) noexcept
{
  const auto seam = seam_of(seams().unlink);
#if GTOPT_PLATFORM_POSIX
  const int rc = seam != nullptr ? seam(p.c_str()) : platform::unlink_path(p);
#else
  // The seams take narrow paths (tests); the real call is wide.
  const int rc =
      seam != nullptr ? seam(p.string().c_str()) : platform::unlink_path(p);
#endif
  if (rc == 0) {
    return 0;
  }
  const int err = errno;
  return err == ENOENT ? 0 : err;
}

/// The wrappers below return 0 or the errno of the failed call, read
/// right after it (never later, where an allocation could change it).

[[nodiscard]] int atomic_fsync(int fd) noexcept
{
  const auto seam = seam_of(seams().fsync);
  return (seam != nullptr ? seam(fd) : platform::fsync_fd(fd)) == 0 ? 0 : errno;
}

/// close(2).  EINTR counts as success: on Linux the descriptor is
/// released anyway, and the data was already flushed by the fsync.
[[nodiscard]] int atomic_close(int fd) noexcept
{
  const auto seam = seam_of(seams().close);
  if ((seam != nullptr ? seam(fd) : platform::close_fd(fd)) == 0) {
    return 0;
  }
  const int err = errno;
  return err == EINTR ? 0 : err;
}

[[nodiscard]] int atomic_fchmod(int fd, mode_t mode) noexcept
{
  const auto seam = seam_of(seams().fchmod);
  return (seam != nullptr ? seam(fd, mode) : platform::fchmod_fd(fd, mode)) == 0
      ? 0
      : errno;
}

[[nodiscard]] int atomic_rename(const fs::path& from,
                                const fs::path& to) noexcept
{
  const auto seam = seam_of(seams().rename);
#if GTOPT_PLATFORM_POSIX
  const int rc = seam != nullptr ? seam(from.c_str(), to.c_str())
                                 : platform::rename_path(from, to);
#else
  const int rc = seam != nullptr
      ? seam(from.string().c_str(), to.string().c_str())
      : platform::rename_path(from, to);
#endif
  return rc == 0 ? 0 : errno;
}

[[nodiscard]] int atomic_linkat(const char* from, const fs::path& to) noexcept
{
#if GTOPT_PLATFORM_POSIX
  const auto seam = seam_of(seams().linkat);
  const int rc = seam != nullptr
      ? seam(AT_FDCWD, from, AT_FDCWD, to.c_str(), AT_SYMLINK_FOLLOW)
      : ::linkat(AT_FDCWD, from, AT_FDCWD, to.c_str(), AT_SYMLINK_FOLLOW);
  return rc == 0 ? 0 : errno;
#else
  // No O_TMPFILE on Windows: there is never an anonymous file to link.
  std::ignore = from;
  std::ignore = to;
  return EOPNOTSUPP;
#endif
}

void atomic_fsync_dir(const fs::path& dir) noexcept
{
  // Windows: a directory cannot be opened (open_fd fails) and needs no
  // sync: MOVEFILE_WRITE_THROUGH already flushed the rename.
  const int fd = platform::open_fd(
      dir, platform::o_rdonly | platform::o_directory | platform::o_cloexec);
  if (fd >= 0) {
    std::ignore = platform::fsync_fd(fd);
    platform::close_fd(fd);
  }
}

/// The process umask, read without changing it (`/proc/self/status`,
/// Linux >= 4.7); 022 when it cannot be read.
[[nodiscard]] mode_t atomic_current_umask() noexcept
{
  constexpr mode_t fallback = 022;
  const int fd = platform::open_fd("/proc/self/status",
                                   platform::o_rdonly | platform::o_cloexec);
  if (fd < 0) {
    return fallback;
  }
  std::array<char, 4096> buf {};
  std::size_t used = 0;
  while (used < buf.size()) {
    const auto n = platform::read_fd(fd, buf.data() + used, buf.size() - used);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    used += static_cast<std::size_t>(n);
  }
  platform::close_fd(fd);
  const std::string_view text {buf.data(), used};
  constexpr std::string_view key = "Umask:";
  const auto at = text.find(key);
  if (at == std::string_view::npos) {
    return fallback;
  }
  auto rest = text.substr(at + key.size());
  const auto first = rest.find_first_not_of(" \t");
  if (first == std::string_view::npos) {
    return fallback;
  }
  rest.remove_prefix(first);
  mode_t value = 0;
  const auto [p, ec] =
      std::from_chars(rest.data(), rest.data() + rest.size(), value, 8);
  if (ec != std::errc {} || p == rest.data()) {
    return fallback;
  }
  return value & 0777U;
}

/// Owns an open temporary: closes the descriptor and removes the named
/// file on scope exit unless `commit()` was called, so no early return or
/// exception leaks a descriptor or a `*.tmp`.  An anonymous (`O_TMPFILE`)
/// temporary has no name until `set_name()`.
class TempFileGuard
{
public:
  TempFileGuard(int fd, fs::path path) noexcept
      : m_fd_(fd)
      , m_path_(std::move(path))
  {
    // removed on every exit path until committed (temp_registry.hpp)
    temp_registry::track(m_path_);
  }
  TempFileGuard(const TempFileGuard&) = delete;
  TempFileGuard& operator=(const TempFileGuard&) = delete;
  TempFileGuard(TempFileGuard&&) = delete;
  TempFileGuard& operator=(TempFileGuard&&) = delete;
  ~TempFileGuard() { std::ignore = discard(); }

  [[nodiscard]] int fd() const noexcept { return m_fd_; }
  [[nodiscard]] const fs::path& path() const noexcept { return m_path_; }
  [[nodiscard]] bool anonymous() const noexcept { return m_path_.empty(); }
  void set_name(fs::path p) noexcept
  {
    m_path_ = std::move(p);
    temp_registry::track(m_path_);
  }

  /// Close the descriptor; 0 or the errno of close(2) (EINTR = 0).
  [[nodiscard]] int close_fd() noexcept
  {
    if (m_fd_ < 0) {
      return 0;
    }
    const int err = atomic_close(m_fd_);
    m_fd_ = -1;
    return err;
  }

  /// The file now lives under its final name: nothing to remove.
  void commit() noexcept
  {
    std::ignore = close_fd();
    m_done_ = true;
    temp_registry::untrack(m_path_);
  }

  /// Close and remove the temporary.  Empty on success, else a note
  /// (`"; the temporary ... could not be removed: ..."`) to append to the
  /// primary error.
  [[nodiscard]] std::string discard() noexcept
  {
    std::ignore = close_fd();
    if (m_done_) {
      return {};
    }
    m_done_ = true;
    if (m_path_.empty()) {
      return {};  // anonymous: closing it freed it
    }
    const int err = atomic_unlink(m_path_);
    temp_registry::untrack(m_path_);
    if (err == 0) {
      return {};
    }
    try {
      return std::format("; the temporary {} could not be removed: {}",
                         m_path_.string(),
                         atomic_errno_text(err));
    } catch (...) {
      return {};
    }
  }

private:
  int m_fd_ {-1};
  fs::path m_path_;
  bool m_done_ {false};
};

using Expected = std::expected<void, std::string>;

/// The step of `atomic_write_impl` that failed: the O_TMPFILE link
/// failure is retried on the named path without matching the message.
enum class AtomicStep : std::uint8_t
{
  prepare,
  create,
  chmod,
  fill,
  flush,
  link,
  close,
  rename,
};

struct AtomicFailure
{
  AtomicStep step {AtomicStep::prepare};
  std::string message {};
};

using ImplResult = std::expected<void, AtomicFailure>;

[[nodiscard]] Expected to_public(ImplResult r)
{
  if (r) {
    return {};
  }
  return std::unexpected(std::move(r.error().message));
}

/// Run @p body; any exception becomes an error value (the last-resort
/// texts are short literals that fit the small-string buffer).
template<typename F>
[[nodiscard]] auto atomic_guarded(F&& body, const char* failed) noexcept
    -> decltype(body())
{
  try {
    return std::forward<F>(body)();
  } catch (const std::bad_alloc&) {
    return std::unexpected(std::string {"out of memory"});
  } catch (...) {
    return std::unexpected(std::string {failed});
  }
}

/// Step (a), plus the sandbox gate of the final path and its directory.
[[nodiscard]] Expected atomic_prepare_dir(const fs::path& path,
                                          const fs::path& dir,
                                          const AtomicFileOptions& options)
{
  if (options.confine && path_sandbox_active()) {
    for (const auto& p : {path, dir}) {
      if (auto ok = sandbox_check(p, SandboxAccess::write); !ok) {
        return std::unexpected(
            std::format("cannot write {}: path sandbox refused {}: {}",
                        path.string(),
                        p.string(),
                        ok.error()));
      }
    }
  }
  if (options.create_parents) {
    if (auto made = sandbox_create_directories(dir); !made) {
      return std::unexpected(
          std::format("cannot write {}: cannot create the directory {}: {}",
                      path.string(),
                      dir.string(),
                      made.error()));
    }
  }
  std::error_code ec;
  const auto st = fs::status(dir, ec);
  if (!fs::exists(st)) {
    return std::unexpected(
        std::format("cannot write {}: the directory {} does not exist{}",
                    path.string(),
                    dir.string(),
                    ec ? std::format(" ({})", ec.message()) : std::string {}));
  }
  if (!fs::is_directory(st)) {
    return std::unexpected(std::format(
        "cannot write {}: {} is not a directory", path.string(), dir.string()));
  }
  return {};
}

/// The mode the file must end up with, or nullopt for the umask default.
[[nodiscard]] std::optional<mode_t> atomic_wanted_mode(
    const AtomicFileOptions& options) noexcept
{
  if (options.mode) {
    return *options.mode & 07777U;
  }
  if (options.confine && path_sandbox_active()) {
    return mode_t {k_sandbox_file_mode};
  }
  return std::nullopt;
}

#if GTOPT_PLATFORM_WINDOWS
/// `mkostemps(tmpl, 4, O_CLOEXEC)` for Windows: @p tmpl ends in
/// `XXXXXX.tmp`; the X are replaced in place.  The descriptor, or -1 with
/// errno set.
[[nodiscard]] int atomic_mkstemps_windows(std::string& tmpl)
{
  constexpr std::string_view alphabet =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  constexpr std::size_t n_x = 6;
  const std::size_t at = tmpl.size() - temp_suffix_len - n_x;
  static thread_local std::mt19937_64 rng {std::random_device {}()};
  std::uniform_int_distribution<std::size_t> pick {0, alphabet.size() - 1};
  constexpr int max_tries = 100;
  for (int i = 0; i < max_tries; ++i) {
    for (std::size_t k = 0; k < n_x; ++k) {
      tmpl[at + k] = alphabet[pick(rng)];
    }
    const int fd =
        platform::open_fd(fs::path {tmpl},
                          platform::o_wronly | platform::o_creat
                              | platform::o_excl | platform::o_cloexec,
                          0600);
    if (fd >= 0 || errno != EEXIST) {
      return fd;
    }
  }
  errno = EEXIST;
  return -1;
}
#endif

/// Step (b), named: `mkostemps` of `<dir>/.<name>.<pid>.XXXXXX.tmp`.
[[nodiscard]] std::expected<int, std::string> atomic_create_named(
    const fs::path& path, const fs::path& dir, std::string& tmp_out)
{
  tmp_out =
      (dir
       / std::format("{}XXXXXX.tmp",
                     atomic_file_detail::temp_prefix(
                         path, static_cast<pid_t>(platform::current_pid()))))
          .string();
#if GTOPT_PLATFORM_POSIX
  // mkostemps: unique name, O_CREAT | O_EXCL, mode 0600, libc retries.
  const int fd = ::mkostemps(tmp_out.data(), temp_suffix_len, O_CLOEXEC);
#else
  // No mkostemps in the UCRT: fill the XXXXXX and create with
  // _O_CREAT | _O_EXCL, retrying on a name clash like libc does.
  const int fd = atomic_mkstemps_windows(tmp_out);
#endif
  if (fd < 0) {
    const int err = errno;
    return std::unexpected(
        std::format("cannot write {}: cannot create a temporary in {}: {}",
                    path.string(),
                    dir.string(),
                    atomic_errno_text(err)));
  }
  return fd;
}

/// Step (b), anonymous: `O_TMPFILE` in @p dir; -1 when not available.
[[nodiscard]] int atomic_create_anonymous(const fs::path& dir,
                                          std::optional<mode_t> mode) noexcept
{
#ifdef O_TMPFILE
  // The commit links the file through /proc/self/fd (checked once).
  static const bool have_proc_fd = ::access("/proc/self/fd", X_OK) == 0;
  if (!have_proc_fd) {
    return -1;
  }
  constexpr int flags = O_TMPFILE | O_WRONLY | O_CLOEXEC;
  const mode_t open_mode = mode.value_or(0666);
  if (const auto seam = seam_of(seams().open_tmpfile); seam != nullptr) {
    return seam(dir.c_str(), flags, open_mode);
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return ::open(dir.c_str(), flags, open_mode);
#else
  std::ignore = dir;
  std::ignore = mode;
  return -1;
#endif
}

/// Give an anonymous temporary a unique hidden name next to @p path.
[[nodiscard]] Expected atomic_link_anonymous(TempFileGuard& guard,
                                             const fs::path& path,
                                             const fs::path& dir)
{
  const auto proc = std::format("/proc/self/fd/{}", guard.fd());
  const auto prefix = atomic_file_detail::temp_prefix(
      path, static_cast<pid_t>(platform::current_pid()));
  int err = 0;
  for (int attempt = 0; attempt < max_link_attempts; ++attempt) {
    const auto n = link_counter().fetch_add(1, std::memory_order_relaxed) + 1;
    auto name = dir / std::format("{}t{}.tmp", prefix, n);
    err = atomic_linkat(proc.c_str(), name);
    if (err == 0) {
      guard.set_name(std::move(name));
      return {};
    }
    if (err != EEXIST) {
      break;
    }
  }
  return std::unexpected(
      std::format("cannot write {}: cannot link the "
                  "temporary into {}: {}",
                  path.string(),
                  dir.string(),
                  atomic_errno_text(err)));
}

/// Steps (b)-(f).  @p fill writes the temporary.  @p allow_anonymous:
/// @p fill uses the descriptor only.
[[nodiscard]] ImplResult atomic_write_impl(
    const fs::path& path,
    const AtomicFileOptions& options,
    bool allow_anonymous,
    const std::function<Expected(const TempFileGuard&)>& fill)
{
  const auto failed = [](AtomicStep step, std::string message) -> ImplResult
  {
    return std::unexpected(AtomicFailure {
        .step = step,
        .message = std::move(message),
    });
  };
  if (path.empty() || !path.has_filename()) {
    return failed(
        AtomicStep::prepare,
        std::format("cannot write '{}': not a file path", path.string()));
  }
  const auto dir = path.has_parent_path() ? path.parent_path() : fs::path {"."};
  if (auto ok = atomic_prepare_dir(path, dir, options); !ok) {
    return failed(AtomicStep::prepare, std::move(ok.error()));
  }
  const auto mode = atomic_wanted_mode(options);

  int anon_fd = -1;
  if (allow_anonymous && options.try_o_tmpfile) {
    anon_fd = atomic_create_anonymous(dir, mode);
  }
  std::string named;
  if (anon_fd < 0) {
    auto fd = atomic_create_named(path, dir, named);
    if (!fd) {
      return failed(AtomicStep::create, std::move(fd.error()));
    }
    anon_fd = *fd;
  }
  TempFileGuard guard {anon_fd, fs::path {named}};
  const auto fail = [&guard, &failed](AtomicStep step, std::string message)
  {
    message += guard.discard();
    return failed(step, std::move(message));
  };
  const auto label = [&]
  {
    return guard.anonymous() ? std::format("{} (O_TMPFILE)", path.string())
                             : guard.path().string();
  };

  // mkostemps creates 0600; O_TMPFILE got the umask.  Give the file the
  // policy mode independent of the umask.
  std::optional<mode_t> chmod_to = mode;
  if (!chmod_to && !guard.anonymous()) {
    chmod_to = 0666U & ~atomic_current_umask();
  }
  if (chmod_to) {
    if (const int err = atomic_fchmod(guard.fd(), *chmod_to); err != 0) {
      return fail(
          AtomicStep::chmod,
          std::format("cannot chmod {}: {}", label(), atomic_errno_text(err)));
    }
  }

  // Step (c).
  Expected produced;
  try {
    produced = fill(guard);
  } catch (const std::exception& e) {
    produced =
        std::unexpected(std::format("cannot write {}: {}", label(), e.what()));
  } catch (...) {
    produced = std::unexpected(
        std::format("cannot write {}: unknown exception", label()));
  }
  if (!produced) {
    return fail(AtomicStep::fill, std::move(produced.error()));
  }

  // Step (d): a failed flush (ENOSPC, EIO, quota) must never be renamed
  // over the target as if the data were complete.
  if (options.sync_data) {
    if (const int err = atomic_fsync(guard.fd()); err != 0) {
      return fail(
          AtomicStep::flush,
          std::format("cannot flush {}: {}", label(), atomic_errno_text(err)));
    }
  }
  if (guard.anonymous()) {
    if (auto linked = atomic_link_anonymous(guard, path, dir); !linked) {
      return fail(AtomicStep::link, std::move(linked.error()));
    }
  }
  if (const int err = guard.close_fd(); err != 0) {
    return fail(
        AtomicStep::close,
        std::format("cannot close {}: {}", label(), atomic_errno_text(err)));
  }

  // Step (e).
  if (const int err = atomic_rename(guard.path(), path); err != 0) {
    return fail(AtomicStep::rename,
                std::format("cannot rename {} to {}: {}",
                            guard.path().string(),
                            path.string(),
                            atomic_errno_text(err)));
  }
  guard.commit();
  if (options.sync_directory) {
    atomic_fsync_dir(dir);
  }
  return {};
}

}  // namespace

std::string atomic_file_detail::temp_prefix(const std::filesystem::path& path,
                                            pid_t pid) noexcept
{
  try {
    return std::format(".{}.{}.", path.filename().string(), pid);
  } catch (...) {
    return {};
  }
}

std::uint64_t atomic_file_detail::peek_next_link_counter() noexcept
{
  return link_counter().load(std::memory_order_relaxed) + 1;
}

atomic_file_detail::Seams atomic_file_detail::set_seams(Seams next) noexcept
{
  constexpr auto order = std::memory_order_acq_rel;
  auto& slots = seams();
  return Seams {
      .write_fn = slots.write.exchange(next.write_fn, order),
      .unlink_fn = slots.unlink.exchange(next.unlink_fn, order),
      .fsync_fn = slots.fsync.exchange(next.fsync_fn, order),
      .close_fn = slots.close.exchange(next.close_fn, order),
      .fchmod_fn = slots.fchmod.exchange(next.fchmod_fn, order),
      .rename_fn = slots.rename.exchange(next.rename_fn, order),
      .linkat_fn = slots.linkat.exchange(next.linkat_fn, order),
      .open_tmpfile_fn =
          slots.open_tmpfile.exchange(next.open_tmpfile_fn, order),
  };
}

std::expected<void, std::string> write_all_fd(int fd,
                                              std::string_view bytes,
                                              std::string_view what) noexcept
{
  return atomic_guarded(
      [&] -> Expected
      {
        for (std::string_view rest = bytes; !rest.empty();) {
          const auto n = atomic_write(fd, rest.data(), rest.size());
          if (n < 0 && errno == EINTR) {
            continue;
          }
          if (n <= 0) {
            // write(2) returning 0 for a non-empty buffer: no progress, as
            // EIO.
            const int err = n < 0 ? errno : EIO;
            return std::unexpected(
                std::format("cannot write {}: {} ({} of {} bytes written)",
                            what,
                            atomic_errno_text(err),
                            bytes.size() - rest.size(),
                            bytes.size()));
          }
          if (std::cmp_greater(n, rest.size())) {
            // never trust a count beyond the request (remove_prefix UB)
            return std::unexpected(std::format(
                "cannot write {}: write(2) reported {} bytes for a {}-byte "
                "request",
                what,
                n,
                rest.size()));
          }
          rest.remove_prefix(static_cast<std::size_t>(n));
        }
        return {};
      },
      "write failed");
}

std::expected<void, std::string> with_atomic_file(
    const std::filesystem::path& path,
    const AtomicFileProducer& producer,
    const AtomicFileOptions& options) noexcept
{
  return atomic_guarded(
      [&]
      {
        return to_public(atomic_write_impl(path,
                                           options,
                                           /*allow_anonymous=*/false,
                                           [&producer](const TempFileGuard& g)
                                           {
                                             return producer(AtomicTempFile {
                                                 .fd = g.fd(),
                                                 .path = g.path(),
                                             });
                                           }));
      },
      "write failed");
}

std::expected<void, std::string> with_atomic_fd(
    const std::filesystem::path& path,
    const AtomicFdProducer& producer,
    const AtomicFileOptions& options) noexcept
{
  // A streaming producer cannot be replayed: a failed O_TMPFILE link is
  // returned, not retried (write_file_atomic retries).
  return atomic_guarded(
      [&]
      {
        return to_public(atomic_write_impl(path,
                                           options,
                                           /*allow_anonymous=*/true,
                                           [&producer](const TempFileGuard& g)
                                           { return producer(g.fd()); }));
      },
      "write failed");
}

std::expected<void, std::string> write_file_atomic(
    const std::filesystem::path& path,
    std::string_view bytes,
    const AtomicFileOptions& options) noexcept
{
  return atomic_guarded(
      [&] -> Expected
      {
        const auto fill = [&](const TempFileGuard& g)
        { return write_all_fd(g.fd(), bytes, path.string()); };
        auto first =
            atomic_write_impl(path, options, /*allow_anonymous=*/true, fill);
        if (first || first.error().step != AtomicStep::link) {
          return to_public(std::move(first));
        }
        // O_TMPFILE opened but its link failed (EPERM / ENOENT on some
        // overlay or FUSE mounts, /proc with hidepid): the bytes are at
        // hand, so retry once on the named path.
        AtomicFileOptions named = options;
        named.try_o_tmpfile = false;
        auto second =
            atomic_write_impl(path, named, /*allow_anonymous=*/true, fill);
        if (second) {
          return {};
        }
        return std::unexpected(
            std::format("{} (after the O_TMPFILE attempt failed: {})",
                        second.error().message,
                        first.error().message));
      },
      "write failed");
}

std::expected<void, std::string> check_writable_dir(
    const std::filesystem::path& dir) noexcept
{
  return atomic_guarded(
      [&] -> Expected
      {
        // Named on purpose: the probe must also prove a temporary can be
        // created AND removed by name (the fallback path every writer may
        // take).
        const auto probe = dir / "gtopt_write_probe";
        const AtomicFileOptions options {};
        if (auto ok = atomic_prepare_dir(probe, dir, options); !ok) {
          return std::unexpected(std::format(
              "directory {} is not writable: {}", dir.string(), ok.error()));
        }
        std::string named;
        auto fd = atomic_create_named(probe, dir, named);
        if (!fd) {
          return std::unexpected(std::format(
              "directory {} is not writable: {}", dir.string(), fd.error()));
        }
        TempFileGuard guard {*fd, fs::path {named}};
        std::string err;
        if (auto w = write_all_fd(guard.fd(), "gtopt write probe\n", named);
            !w) {
          err = std::move(w.error());
        } else if (const int f = atomic_fsync(guard.fd()); f != 0) {
          err = std::format("cannot flush {}: {}", named, atomic_errno_text(f));
        } else if (const int c = guard.close_fd(); c != 0) {
          err = std::format("cannot close {}: {}", named, atomic_errno_text(c));
        }
        const auto note = guard.discard();
        if (!err.empty()) {
          return std::unexpected(std::format(
              "directory {} is not writable: {}{}", dir.string(), err, note));
        }
        if (!note.empty()) {
          // a directory where temporaries cannot be removed is not usable
          return std::unexpected(
              std::format("directory {} is not usable{}", dir.string(), note));
        }
        return {};
      },
      "probe failed");
}

std::expected<std::size_t, std::string> remove_stale_temps(
    const std::filesystem::path& dir, std::string_view name) noexcept
{
  try {
    const auto prefix = std::format(".{}.", name);
    constexpr std::string_view suffix = ".tmp";
    std::size_t removed = 0;
    std::error_code ec;
    fs::directory_iterator it {dir, ec};
    if (ec) {
      return std::unexpected(
          std::format("cannot list {}: {}", dir.string(), ec.message()));
    }
    const auto self = static_cast<pid_t>(platform::current_pid());
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
      const auto file = it->path().filename().string();
      if (!file.starts_with(prefix) || !file.ends_with(suffix)
          || file.size() <= prefix.size() + suffix.size())
      {
        continue;
      }
      // "<pid>.<unique>" between the prefix and the suffix
      const std::string_view mid {file.data() + prefix.size(),
                                  file.size() - prefix.size() - suffix.size()};
      const auto dot = mid.find('.');
      if (dot == std::string_view::npos || dot == 0 || dot + 1 == mid.size()
          || mid.find('.', dot + 1) != std::string_view::npos)
      {
        continue;
      }
      // the pid: decimal digits only (from_chars rejects a sign other
      // than '-', which the pid > 0 test rejects), no overflow
      const auto digits = mid.substr(0, dot);
      pid_t pid = 0;
      const auto [pid_end, pid_ec] =
          std::from_chars(digits.data(), digits.data() + digits.size(), pid);
      if (pid_ec != std::errc {} || pid_end != digits.data() + digits.size()
          || pid <= 0 || pid == self)
      {
        continue;
      }
      // Live (0) or not ours to signal (EPERM): keep it.
      if (platform::process_may_be_alive(pid)) {
        continue;
      }
      if (atomic_unlink(it->path()) == 0) {
        ++removed;
      }
    }
    if (ec) {
      return std::unexpected(
          std::format("cannot list {}: {}", dir.string(), ec.message()));
    }
    return removed;
  } catch (const std::bad_alloc&) {
    return std::unexpected(std::string {"out of memory"});
  } catch (...) {
    return std::unexpected(std::string {"cleanup failed"});
  }
}

int open_anonymous_temp(const fs::path& dir) noexcept
{
  try {
    const auto d = dir.empty() ? fs::path {"."} : dir;
    return atomic_create_anonymous(d, std::nullopt);
  } catch (...) {
    errno = ENOMEM;
    return -1;
  }
}

std::expected<void, std::string> link_anonymous_temp(
    int fd, const fs::path& path) noexcept
{
  return atomic_guarded(
      [&] -> Expected
      {
        const auto dir =
            path.parent_path().empty() ? fs::path {"."} : path.parent_path();
        const auto proc = std::format("/proc/self/fd/{}", fd);
        const auto prefix = atomic_file_detail::temp_prefix(path, ::getpid());
        int err = 0;
        for (int attempt = 0; attempt < max_link_attempts; ++attempt) {
          const auto n =
              link_counter().fetch_add(1, std::memory_order_relaxed) + 1;
          const auto name = dir / std::format("{}t{}.tmp", prefix, n);
          err = atomic_linkat(proc.c_str(), name);
          if (err == EEXIST) {
            continue;
          }
          if (err != 0) {
            break;
          }
          temp_registry::track(name);
          err = atomic_rename(name, path);
          if (err != 0) {
            std::ignore = atomic_unlink(name);
          }
          temp_registry::untrack(name);
          if (err == 0) {
            return {};
          }
          return std::unexpected(
              std::format("cannot write {}: cannot rename "
                          "the temporary into place: {}",
                          path.string(),
                          atomic_errno_text(err)));
        }
        return std::unexpected(std::format(
            "cannot write {}: cannot link the temporary into {}: {}",
            path.string(),
            dir.string(),
            atomic_errno_text(err)));
      },
      "link_anonymous_temp");
}

}  // namespace gtopt
