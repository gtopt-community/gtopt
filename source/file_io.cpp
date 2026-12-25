/**
 * @file      file_io.cpp
 * @brief     gtopt::fio -- the one file layer (see file_io.hpp)
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every public function is `noexcept`: its body runs inside a try/catch
 * that turns any exception (filesystem_error, bad_alloc, an exception of a
 * producer) into a `FileError`.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/io/file.h>
#  include <arrow/io/interfaces.h>
#  include <arrow/result.h>
#  include <arrow/status.h>
#  include <arrow/table.h>
#endif
#include <gtopt/atomic_file.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_hash_registry.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/staged_output.hpp>
#include <gtopt/temp_registry.hpp>
#if GTOPT_USE_ARROW
#  include <parquet/arrow/writer.h>
#  include <parquet/properties.h>
#endif
#include <sys/stat.h>
#if GTOPT_PLATFORM_POSIX
#  include <sys/statvfs.h>
#endif
#include <zlib.h>
#include <zstd.h>

namespace gtopt::fio
{

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::atomic<OutputFsync>& fio_policy_slot() noexcept
{
  static std::atomic<OutputFsync> policy {OutputFsync::critical};
  return policy;
}

[[nodiscard]] std::atomic<bool>& fio_keep_partial_slot() noexcept
{
  static std::atomic<bool> keep {false};
  return keep;
}

/// The stream fault seam: `nth` Write fails (0 = Close), < 0 = off.
struct FioStreamFault
{
  std::atomic<int> nth {-1};
  std::atomic<int> err {0};
};

[[nodiscard]] FioStreamFault& fio_stream_fault() noexcept
{
  static FioStreamFault fault;
  return fault;
}

[[nodiscard]] std::string fio_errno_text(int err)
{
  return std::format("{} (errno {})",
                     std::error_code {err, std::generic_category()}.message(),
                     err);
}

/// An OutputStream that fails its Nth Write (or its Close) with an
#if GTOPT_USE_ARROW
/// IOError carrying errno @p err -- the seam of `write_output_atomic`.
class FioFaultyStream final : public arrow::io::OutputStream
{
public:
  FioFaultyStream(std::shared_ptr<arrow::io::OutputStream> inner,
                  int nth,
                  int err)
      : m_inner_(std::move(inner))
      , m_nth_(nth)
      , m_err_(err)
  {
  }

  arrow::Status Close() override
  {
    auto st = m_inner_->Close();
    if (m_nth_ == 0) {
      return arrow::Status::IOError(
          std::format("injected close failure: {}", fio_errno_text(m_err_)));
    }
    return st;
  }
  [[nodiscard]] bool closed() const override { return m_inner_->closed(); }
  [[nodiscard]] arrow::Result<std::int64_t> Tell() const override
  {
    return m_inner_->Tell();
  }
  arrow::Status Write(const void* data, std::int64_t nbytes) override
  {
    ++m_writes_;
    if (m_nth_ > 0 && m_writes_ >= m_nth_) {
      return arrow::Status::IOError(
          std::format("injected write failure: {}", fio_errno_text(m_err_)));
    }
    return m_inner_->Write(data, nbytes);
  }
  using arrow::io::OutputStream::Write;

private:
  std::shared_ptr<arrow::io::OutputStream> m_inner_;
  int m_nth_;
  int m_err_;
  int m_writes_ {0};
};
#else  // GTOPT_USE_ARROW
/// The same seam over the native sink (issue #1053).
class FioFaultySink final : public OutputSink
{
public:
  FioFaultySink(OutputStreamPtr inner, int nth, int err)
      : m_inner_(std::move(inner))
      , m_nth_(nth)
      , m_err_(err)
  {
  }

  auto write(std::string_view bytes)
      -> std::expected<void, std::string> override
  {
    ++m_writes_;
    if (m_nth_ > 0 && m_writes_ >= m_nth_) {
      return std::unexpected(
          std::format("injected write failure: {}", fio_errno_text(m_err_)));
    }
    return m_inner_->write(bytes);
  }

  auto close() -> std::expected<void, std::string> override
  {
    auto done = m_inner_->close();
    if (m_nth_ == 0) {
      return std::unexpected(
          std::format("injected close failure: {}", fio_errno_text(m_err_)));
    }
    return done;
  }

  void abort() noexcept override { m_inner_->abort(); }

  [[nodiscard]] auto closed() const noexcept -> bool override
  {
    return m_inner_->closed();
  }

private:
  OutputStreamPtr m_inner_;
  int m_nth_;
  int m_err_;
  int m_writes_ {0};
};
#endif  // GTOPT_USE_ARROW

/// fsync(2) of @p path by name (a read-only descriptor is enough on
/// Linux).  Returns 0 or the errno.
[[nodiscard]] int fio_fsync_path(const fs::path& path) noexcept
{
  // Windows: FlushFileBuffers (`_commit`) needs a writable handle
  constexpr auto access =
      platform::is_windows ? platform::o_rdwr : platform::o_rdonly;
  const int fd = platform::open_fd(path, access | platform::o_cloexec);
  if (fd < 0) {
    return errno;
  }
  int err = platform::fsync_fd(fd) == 0 ? 0 : errno;
  if (platform::close_fd(fd) != 0 && err == 0 && errno != EINTR) {
    err = errno;
  }
  return err;
}

/// Best-effort fsync of the directory @p dir: refused by some file
/// systems (NFS among them), so a failure is logged at debug only.
void fio_fsync_dir(const fs::path& dir) noexcept
{
  const auto d = dir.empty() ? fs::path {"."} : dir;
  // Windows: a directory cannot be opened (EISDIR) nor needs the sync
  // (MOVEFILE_WRITE_THROUGH flushes the rename)
  const int fd = platform::open_fd(
      d, platform::o_rdonly | platform::o_directory | platform::o_cloexec);
  if (fd < 0) {
    return;
  }
  if (platform::fsync_fd(fd) != 0) {
    const int err = errno;
    try {
      SPDLOG_DEBUG("fio: directory fsync of {} refused: {}", d.string(), err);
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }
  platform::close_fd(fd);
}

template<typename F>
[[nodiscard]] auto fio_guarded(const fs::path& path,
                               FileOp op,
                               F&& body) noexcept -> decltype(body())
{
  try {
    return std::forward<F>(body)();
  } catch (const std::exception& e) {
    return std::unexpected(make_error(path, op, e.what()));
  } catch (...) {
    return std::unexpected(make_error(path, op, "unknown exception"));
  }
}

/// Known symbolic errno names (the ones `atomic_file` prints).
struct FioErrnoName
{
  std::string_view name;
  int value;
};

constexpr std::array fio_errno_names {
    FioErrnoName {.name = "EACCES", .value = EACCES},
    FioErrnoName {.name = "EPERM", .value = EPERM},
    FioErrnoName {.name = "EROFS", .value = EROFS},
    FioErrnoName {.name = "ENOSPC", .value = ENOSPC},
#ifdef EDQUOT  // not in the Windows C runtime
    FioErrnoName {.name = "EDQUOT", .value = EDQUOT},
#endif
    FioErrnoName {.name = "EIO", .value = EIO},
    FioErrnoName {.name = "EMFILE", .value = EMFILE},
    FioErrnoName {.name = "ENFILE", .value = ENFILE},
    FioErrnoName {.name = "ENOENT", .value = ENOENT},
    FioErrnoName {.name = "ENOTDIR", .value = ENOTDIR},
    FioErrnoName {.name = "EISDIR", .value = EISDIR},
    FioErrnoName {.name = "EXDEV", .value = EXDEV},
    FioErrnoName {.name = "EFBIG", .value = EFBIG},
    FioErrnoName {.name = "ENAMETOOLONG", .value = ENAMETOOLONG},
};

}  // namespace

// ── errors ───────────────────────────────────────────────────────────────

std::string_view op_name(FileOp op) noexcept
{
  switch (op) {
    case FileOp::open:
      return "open";
    case FileOp::write:
      return "write";
    case FileOp::flush:
      return "flush";
    case FileOp::close:
      return "close";
    case FileOp::rename:
      return "rename";
    case FileOp::mkdir:
      return "create directory";
    case FileOp::stat:
      return "stat";
    case FileOp::probe:
      return "write-probe";
    case FileOp::remove:
      return "remove";
    case FileOp::read:
      return "read";
  }
  return "access";
}

std::string FileError::message() const
{
  if (!path.empty() && detail.contains(path)) {
    return detail;
  }
  return std::format("cannot {} {}: {}", op_name(op), path, detail);
}

int errno_in_text(std::string_view text) noexcept
{
  // Arrow: "... Detail: [errno 28] No space left on device"
  constexpr std::string_view arrow_tag = "[errno ";
  if (const auto at = text.find(arrow_tag); at != std::string_view::npos) {
    const auto digits = text.substr(at + arrow_tag.size());
    int value = 0;
    const auto [ptr, ec] =
        std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (ec == std::errc {} && value > 0) {
      return value;
    }
  }
  // ours: "(errno 28)"
  constexpr std::string_view own_tag = "(errno ";
  if (const auto at = text.find(own_tag); at != std::string_view::npos) {
    const auto digits = text.substr(at + own_tag.size());
    int value = 0;
    const auto [ptr, ec] =
        std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (ec == std::errc {} && value > 0) {
      return value;
    }
  }
  // atomic_file: "No space left on device (ENOSPC)"
  for (const auto& e : fio_errno_names) {
    for (auto at = text.find(e.name); at != std::string_view::npos;
         at = text.find(e.name, at + 1))
    {
      const auto end = at + e.name.size();
      if (at > 0 && text[at - 1] == '(' && end < text.size()
          && text[end] == ')')
      {
        return e.value;
      }
    }
  }
  return 0;
}

FileError make_error(const fs::path& path,
                     FileOp op,
                     std::string detail) noexcept
{
  try {
    const int err = errno_in_text(detail);
    return FileError {
        .path = path.string(),
        .op = op,
        .errnum = err,
        .detail = std::move(detail),
    };
  } catch (...) {
    return FileError {
        .path = {},
        .op = op,
        .errnum = 0,
        .detail = {},
    };
  }
}

// ── fsync policy ─────────────────────────────────────────────────────────

void set_fsync_policy(OutputFsync policy) noexcept
{
  fio_policy_slot().store(policy, std::memory_order_relaxed);
}

OutputFsync fsync_policy() noexcept
{
  return fio_policy_slot().load(std::memory_order_relaxed);
}

bool fsync_for(FileClass cls) noexcept
{
  switch (fsync_policy()) {
    case OutputFsync::none:
      return false;
    case OutputFsync::critical:
      return cls == FileClass::critical;
    case OutputFsync::all:
      return true;
  }
  return true;
}

namespace
{

/// Replacing an existing PRIVATE file (no group / other bits, e.g. the
/// 0600 temporary of `atomic_private_write`, a sealed cut hand-off) keeps
/// it private: the new file gets the old mode instead of the umask / the
/// sandbox default.  Never loosens, never tightens a shared file.
[[nodiscard]] AtomicFileOptions fio_keep_private_mode(
    [[maybe_unused]] const fs::path& path, AtomicFileOptions base) noexcept
{
  if (base.mode) {
    return base;
  }
#if GTOPT_PLATFORM_POSIX
  struct stat st {};
  if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)
      && (st.st_mode & (mode_t {S_IRWXG} | mode_t {S_IRWXO})) == 0)
  {
    base.mode = st.st_mode & 07777U;
  }
#endif
  // Windows: no POSIX mode bits (platform::has_posix_modes)
  return base;
}

}  // namespace

AtomicFileOptions atomic_options(FileClass cls, AtomicFileOptions base) noexcept
{
  const bool sync = fsync_for(cls);
  base.sync_data = sync;
  base.sync_directory = sync;
  return base;
}

void set_keep_partial_outputs(bool keep) noexcept
{
  fio_keep_partial_slot().store(keep, std::memory_order_relaxed);
}

bool keep_partial_outputs() noexcept
{
  return fio_keep_partial_slot().load(std::memory_order_relaxed);
}

// ── writes ───────────────────────────────────────────────────────────────

Result<> write_atomic(const fs::path& path,
                      std::string_view bytes,
                      FileClass cls,
                      AtomicFileOptions base) noexcept
{
  return fio_guarded(
      path,
      FileOp::write,
      [&] -> Result<>
      {
        if (auto w = write_file_atomic(
                path,
                bytes,
                atomic_options(cls, fio_keep_private_mode(path, base)));
            !w)
        {
          return std::unexpected(make_error(path, FileOp::write, w.error()));
        }
        return {};
      });
}

Result<> write_output_bytes(const fs::path& path,
                            std::string_view bytes,
                            FileClass cls) noexcept
{
  return fio_guarded(
      path,
      FileOp::write,
      [&] -> Result<>
      {
        if (auto w = write_atomic(path, bytes, cls); !w) {
          return w;
        }
        if (auto& registry = output_cert::OutputHashRegistry::instance();
            registry.active())
        {
          registry.record(path, sha256_hex(bytes), bytes.size());
        }
        return {};
      });
}

Result<> commit_staged(const StagedOutputStream& out, FileClass cls) noexcept
{
  return fio_guarded(
      out.path,
      FileOp::rename,
      [&] -> Result<>
      {
        const bool sync = !out.staging.empty() && fsync_for(cls);
        if (sync) {
          int err = 0;
          if (out.anonymous) {
            err = platform::fsync_fd(out.anonymous->fd) == 0 ? 0 : errno;
          } else {
            err = fio_fsync_path(out.staging);
          }
          if (err != 0) {
            return std::unexpected(FileError {
                .path = out.staging,
                .op = FileOp::flush,
                .errnum = err,
                .detail = fio_errno_text(err),
            });
          }
        }
        if (auto done = commit_staged_output(out); !done) {
          return std::unexpected(
              make_error(out.path, FileOp::rename, done.error()));
        }
        if (sync) {
          fio_fsync_dir(fs::path {out.path}.parent_path());
        }
        return {};
      });
}

#if GTOPT_USE_ARROW
Result<fs::path> write_output_atomic(const fs::path& path,
                                     const ArrowProducer& produce,
                                     const OutputWriteOptions& options) noexcept
{
  return fio_guarded(
      path,
      FileOp::write,
      [&] -> Result<fs::path>
      {
        if (const auto parent = path.parent_path(); !parent.empty()) {
          if (auto made = ensure_dir(parent); !made) {
            return std::unexpected(made.error());
          }
        }
        auto staged =
            open_staged_output_stream(path.string(), options.confidential);
        if (!staged) {
          return std::unexpected(
              make_error(path, FileOp::open, std::move(staged.error())));
        }
        std::shared_ptr<arrow::io::OutputStream> stream = staged->stream;
        const auto& fault = fio_stream_fault();
        if (const int nth = fault.nth.load(std::memory_order_acquire);
            nth >= 0) {
          stream = std::make_shared<FioFaultyStream>(
              stream, nth, fault.err.load(std::memory_order_acquire));
        }
        arrow::Status st;
        try {
          st = produce(*stream);
        } catch (const std::exception& e) {
          // a throwing producer is a failed write: the staging file goes
          st = arrow::Status::IOError(e.what());
        } catch (...) {
          st = arrow::Status::IOError("the producer threw");
        }
        if (st.ok()) {
          st = stream->Close();
        }
        if (!st.ok()) {
          abandon_staged_output(*staged);
          return std::unexpected(
              make_error(staged->path, FileOp::write, st.ToString()));
        }
        if (auto done = commit_staged(*staged, options.file_class); !done) {
          abandon_staged_output(*staged);
          return std::unexpected(std::move(done.error()));
        }
        return fs::path {staged->path};
      });
}

Result<> write_parquet_atomic(
    const fs::path& path,
    const arrow::Table& table,
    const std::shared_ptr<parquet::WriterProperties>& props,
    const std::shared_ptr<parquet::ArrowWriterProperties>& arrow_props,
    FileClass cls,
    AtomicFileOptions base) noexcept
{
  return fio_guarded(
      path,
      FileOp::write,
      [&] -> Result<>
      {
        auto written = with_atomic_fd(
            path,
            [&](int fd) -> std::expected<void, std::string>
            {
              // Arrow takes ownership of its descriptor: hand it a dup().
              const int own = platform::dup_fd(fd);
              if (own < 0) {
                return std::unexpected(
                    std::format("cannot duplicate the descriptor: {}",
                                fio_errno_text(errno)));
              }
              auto out = arrow::io::FileOutputStream::Open(own);
              if (!out.ok()) {
                platform::close_fd(own);
                return std::unexpected(out.status().ToString());
              }
              const auto s = parquet::arrow::WriteTable(
                  table,
                  arrow::default_memory_pool(),
                  *out,
                  /*chunk_size=*/1024L * 1024L,
                  props != nullptr ? props
                                   : parquet::default_writer_properties(),
                  arrow_props != nullptr
                      ? arrow_props
                      : parquet::default_arrow_writer_properties());
              // Close in every case (it owns `own`); the write error wins.
              const auto c = (*out)->Close();
              if (!s.ok()) {
                return std::unexpected(s.ToString());
              }
              if (!c.ok()) {
                return std::unexpected(c.ToString());
              }
              return {};
            },
            atomic_options(cls, fio_keep_private_mode(path, base)));
        if (!written) {
          return std::unexpected(
              make_error(path, FileOp::write, std::move(written.error())));
        }
        return {};
      });
}
#endif  // GTOPT_USE_ARROW

// ── directories, free space, pre-flight, temp ───────────────────────────

Result<> ensure_dir(const fs::path& dir) noexcept
{
  return fio_guarded(
      dir,
      FileOp::mkdir,
      [&] -> Result<>
      {
        if (dir.empty()) {
          return {};
        }
        if (auto made = sandbox_create_directories(dir); !made) {
          return std::unexpected(make_error(dir, FileOp::mkdir, made.error()));
        }
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
          return std::unexpected(FileError {
              .path = dir.string(),
              .op = FileOp::mkdir,
              .errnum = ENOTDIR,
              .detail = fio_errno_text(ENOTDIR),
          });
        }
        return {};
      });
}

Result<DiskSpace> disk_space(const fs::path& path) noexcept
{
  return fio_guarded(
      path,
      FileOp::stat,
      [&] -> Result<DiskSpace>
      {
#if GTOPT_PLATFORM_POSIX
        struct statvfs st {};
        if (::statvfs(path.c_str(), &st) != 0) {
          const int err = errno;
          return std::unexpected(FileError {
              .path = path.string(),
              .op = FileOp::stat,
              .errnum = err,
              .detail = fio_errno_text(err),
          });
        }
        const auto frsize = static_cast<std::uint64_t>(
            st.f_frsize != 0 ? st.f_frsize : st.f_bsize);
        return DiskSpace {
            .available_bytes = static_cast<std::uint64_t>(st.f_bavail) * frsize,
            .capacity_bytes = static_cast<std::uint64_t>(st.f_blocks) * frsize,
        };
#else
        // GetDiskFreeSpaceExW through the standard library
        std::error_code ec;
        const auto sp = fs::space(path, ec);
        if (ec) {
          return std::unexpected(FileError {
              .path = path.string(),
              .op = FileOp::stat,
              .errnum = ec.value(),
              .detail = ec.message(),
          });
        }
        return DiskSpace {
            .available_bytes = static_cast<std::uint64_t>(sp.available),
            .capacity_bytes = static_cast<std::uint64_t>(sp.capacity),
        };
#endif
      });
}

Result<PreflightReport> preflight_output_dir(
    const fs::path& dir, std::uint64_t min_free_bytes) noexcept
{
  return fio_guarded(
      dir,
      FileOp::probe,
      [&] -> Result<PreflightReport>
      {
        if (auto made = ensure_dir(dir); !made) {
          return std::unexpected(made.error());
        }
        if (auto ok = check_writable_dir(dir); !ok) {
          return std::unexpected(make_error(dir, FileOp::probe, ok.error()));
        }
        PreflightReport report {};
        if (auto space = disk_space(dir); space) {
          report.space = *space;
          report.low_space =
              min_free_bytes > 0 && space->available_bytes < min_free_bytes;
        } else {
          report.space_unknown = true;
        }
        return report;
      });
}

Result<fs::path> temp_dir(const fs::path& fallback) noexcept
{
  return fio_guarded(
      fallback,
      FileOp::probe,
      [&] -> Result<fs::path>
      {
        std::string first_error;
        fs::path tmp;
        if (const char* env =
                std::getenv("TMPDIR");  // NOLINT(concurrency-mt-unsafe)
            env != nullptr && *env != '\0')
        {
          tmp = env;
        } else {
          std::error_code ec;
          tmp = fs::temp_directory_path(ec);
          if (ec) {
            first_error = ec.message();
          }
        }
        if (!tmp.empty()) {
          std::error_code ec;
          if (fs::is_directory(tmp, ec)) {
            auto ok = check_writable_dir(tmp);
            if (ok) {
              return tmp;
            }
            first_error = ok.error();
          } else {
            first_error = std::format("{}: not a directory", tmp.string());
          }
        }
        if (!fallback.empty()) {
          auto ok = preflight_output_dir(fallback, 0);
          if (ok) {
            SPDLOG_WARN(
                "temporary directory {} is not usable ({}); using {} "
                "instead",
                tmp.string(),
                first_error,
                fallback.string());
            return fallback;
          }
          return std::unexpected(
              make_error(fallback,
                         FileOp::probe,
                         std::format("no usable temporary directory: {} ({}); "
                                     "fallback: {}",
                                     tmp.string(),
                                     first_error,
                                     ok.error().message())));
        }
        return std::unexpected(make_error(
            tmp,
            FileOp::probe,
            std::format("no usable temporary directory: {}", first_error)));
      });
}

// ── no traces ────────────────────────────────────────────────────────────

namespace
{

/// A staged native file `.<name>.<pid>.n<k>.tmp.lp` / `.tmp.mps`
/// (`StagedNativeFile`) without its trailing model extension; any other
/// name unchanged.
[[nodiscard]] std::string_view fio_strip_native_ext(
    std::string_view file) noexcept
{
  for (const std::string_view ext : {".tmp.lp", ".tmp.mps"}) {
    if (file.ends_with(ext)) {
      return file.substr(0, file.size() - ext.size() + 4);  // keep ".tmp"
    }
  }
  return file;
}

/// pid of a named atomic temporary `.<name>.<pid>.<suffix>.tmp`, or 0.
[[nodiscard]] pid_t fio_temp_pid(std::string_view file) noexcept
{
  constexpr std::string_view tmp_ext = ".tmp";
  file = fio_strip_native_ext(file);
  if (!file.starts_with('.') || !file.ends_with(tmp_ext)) {
    return 0;
  }
  auto rest = file.substr(1, file.size() - 1 - tmp_ext.size());
  const auto last = rest.rfind('.');  // before <suffix>
  if (last == std::string_view::npos || last == 0) {
    return 0;
  }
  const auto suffix = rest.substr(last + 1);
  rest = rest.substr(0, last);
  const auto prev = rest.rfind('.');  // before <pid>
  if (prev == std::string_view::npos || suffix.empty()) {
    return 0;
  }
  const auto digits = rest.substr(prev + 1);
  pid_t pid = 0;
  const auto [ptr, ec] =
      std::from_chars(digits.data(), digits.data() + digits.size(), pid);
  if (ec != std::errc {} || ptr != digits.data() + digits.size() || pid <= 0) {
    return 0;
  }
  return pid;
}

/// pid of a cascade directory `gtopt_cascade_<pid>_XXXXXX`, or 0.
[[nodiscard]] pid_t fio_cascade_pid(std::string_view name) noexcept
{
  constexpr std::string_view prefix = "gtopt_cascade_";
  if (!name.starts_with(prefix)) {
    return 0;
  }
  const auto rest = name.substr(prefix.size());
  const auto us = rest.find('_');
  if (us == std::string_view::npos) {
    return 0;
  }
  const auto digits = rest.substr(0, us);
  pid_t pid = 0;
  const auto [ptr, ec] =
      std::from_chars(digits.data(), digits.data() + digits.size(), pid);
  if (ec != std::errc {} || ptr != digits.data() + digits.size() || pid <= 0) {
    return 0;
  }
  return pid;
}

/// True only when @p pid is certainly dead (ESRCH): a live process of
/// another user (EPERM) is alive.
[[nodiscard]] bool fio_pid_dead(std::int64_t pid) noexcept
{
  return pid != platform::current_pid() && !platform::process_may_be_alive(pid);
}

}  // namespace

bool lock_output_dir(const fs::path& dir) noexcept
{
  try {
    static std::mutex mutex;
    static std::set<std::string> held;  // dirs locked, never released
    const std::scoped_lock lock {mutex};
    std::error_code ec;
    const auto key = fs::weakly_canonical(dir, ec).string();
    if (held.contains(key)) {
      return true;
    }
    if (!platform::lock_directory_for_process(dir)) {
      return false;
    }
    held.insert(key);
    return true;
  } catch (...) {
    return false;
  }
}

Result<std::vector<fs::path>> sweep_stale(const fs::path& dir,
                                          const SweepOptions& options) noexcept
{
  return fio_guarded(
      dir,
      FileOp::remove,
      [&] -> Result<std::vector<fs::path>>
      {
        std::vector<fs::path> removed;
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
          return removed;
        }
        const auto consider = [&](const fs::directory_entry& e)
        {
          const auto name = e.path().filename().string();
          std::error_code rec;
          if (temp_registry::is_tracked(e.path())) {
            return;  // ours, live
          }
          if (e.is_directory(rec)) {
            if (options.cascade_dirs) {
              if (const auto pid = fio_cascade_pid(name);
                  pid > 0 && fio_pid_dead(pid))
              {
                if (fs::remove_all(e.path(), rec) > 0 && !rec) {
                  removed.push_back(e.path());
                }
              }
            }
            return;
          }
          if (!e.is_regular_file(rec) || !name.starts_with('.')
              || !fio_strip_native_ext(name).ends_with(".tmp"))
          {
            return;
          }
          const auto pid = fio_temp_pid(name);
          const bool stale =
              pid > 0 ? fio_pid_dead(pid) : options.staging_files;
          if (stale && fs::remove(e.path(), rec) && !rec) {
            removed.push_back(e.path());
          }
        };
        if (options.recursive) {
          fs::recursive_directory_iterator it {
              dir, fs::directory_options::skip_permission_denied, ec};
          for (; !ec && it != fs::recursive_directory_iterator {};
               it.increment(ec))
          {
            consider(*it);
            if (it->is_directory(ec) && !ec
                && fio_cascade_pid(it->path().filename().string()) > 0)
            {
              it.disable_recursion_pending();
            }
          }
        } else {
          fs::directory_iterator it {
              dir, fs::directory_options::skip_permission_denied, ec};
          for (; !ec && it != fs::directory_iterator {}; it.increment(ec)) {
            consider(*it);
          }
        }
        return removed;
      });
}

// ── compressed files, staged native writes ──────────────────────────────

namespace
{

[[nodiscard]] std::atomic<FileCodec>& fio_lp_codec_slot() noexcept
{
  static std::atomic<FileCodec> codec {FileCodec::zstd};
  return codec;
}

[[nodiscard]] std::atomic<int>& fio_compress_fault() noexcept
{
  static std::atomic<int> err {0};
  return err;
}

/// zstd level of every compressed file: the library default, a good
/// balance of speed and ratio for LP text.
constexpr int kFioZstdLevel = 3;
constexpr std::size_t kFioChunk = std::size_t {1} << 20U;

/// Stream @p src through @p codec into the descriptor @p fd.
[[nodiscard]] std::expected<void, std::string> fio_compress_stream(
    std::ifstream& src, int fd, FileCodec codec, std::string_view what)
{
  std::vector<char> in(kFioChunk);
  if (codec == FileCodec::zstd) {
    const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> cctx {
        ZSTD_createCCtx(), &ZSTD_freeCCtx};
    if (!cctx) {
      return std::unexpected(std::string {"ZSTD_createCCtx failed"});
    }
    (void)ZSTD_CCtx_setParameter(
        cctx.get(), ZSTD_c_compressionLevel, kFioZstdLevel);
    std::vector<char> out(ZSTD_CStreamOutSize());
    bool last = false;
    while (!last) {
      src.read(in.data(), static_cast<std::streamsize>(in.size()));
      const auto n = static_cast<std::size_t>(src.gcount());
      if (src.bad()) {
        return std::unexpected(std::string {"read error"});
      }
      last = !src;
      ZSTD_inBuffer ib {.src = in.data(), .size = n, .pos = 0};
      const auto mode = last ? ZSTD_e_end : ZSTD_e_continue;
      bool done = false;
      while (!done) {
        ZSTD_outBuffer ob {.dst = out.data(), .size = out.size(), .pos = 0};
        const auto rem = ZSTD_compressStream2(cctx.get(), &ob, &ib, mode);
        if (ZSTD_isError(rem) != 0U) {
          return std::unexpected(
              std::format("zstd: {}", ZSTD_getErrorName(rem)));
        }
        if (auto w = write_all_fd(fd, {out.data(), ob.pos}, what); !w) {
          return w;
        }
        done = last ? rem == 0 : ib.pos == ib.size;
      }
    }
    return {};
  }
  if (codec == FileCodec::gzip) {
    z_stream zs {};
    // windowBits 15 + 16 = gzip wrapper.
    constexpr int kGzipWindow = 15 + 16;
    constexpr int kGzipMemLevel = 8;
    if (deflateInit2(&zs,
                     Z_DEFAULT_COMPRESSION,
                     Z_DEFLATED,
                     kGzipWindow,
                     kGzipMemLevel,
                     Z_DEFAULT_STRATEGY)
        != Z_OK)
    {
      return std::unexpected(std::string {"deflateInit2 failed"});
    }
    std::vector<unsigned char> out(kFioChunk);
    std::expected<void, std::string> result {};
    bool last = false;
    while (!last && result) {
      src.read(in.data(), static_cast<std::streamsize>(in.size()));
      const auto n = static_cast<uInt>(src.gcount());
      if (src.bad()) {
        result = std::unexpected(std::string {"read error"});
        break;
      }
      last = !src;
      // zlib's API takes a non-const input pointer.
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      zs.next_in = reinterpret_cast<Bytef*>(in.data());
      zs.avail_in = n;
      const int flush = last ? Z_FINISH : Z_NO_FLUSH;
      for (bool more = true; more;) {
        zs.next_out = out.data();
        zs.avail_out = static_cast<uInt>(out.size());
        const int rc = deflate(&zs, flush);
        if (rc == Z_STREAM_ERROR) {
          result = std::unexpected(std::string {"deflate failed"});
          break;
        }
        const auto have = out.size() - zs.avail_out;
        if (const auto w = write_all_fd(
                fd,
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
                {reinterpret_cast<const char*>(out.data()), have},
                what);
            !w)
        {
          result = w;
          break;
        }
        more = zs.avail_out == 0;
      }
    }
    deflateEnd(&zs);
    return result;
  }
  // none: plain copy.
  while (src) {
    src.read(in.data(), static_cast<std::streamsize>(in.size()));
    const auto n = static_cast<std::size_t>(src.gcount());
    if (src.bad()) {
      return std::unexpected(std::string {"read error"});
    }
    if (auto w = write_all_fd(fd, {in.data(), n}, what); !w) {
      return w;
    }
  }
  return {};
}

/// Decode the zstd frames of @p bytes.
/// The error of a decoded text that grew past @p max_bytes.
[[nodiscard]] std::string fio_cap_error(std::string_view codec,
                                        std::uint64_t max_bytes)
{
  return std::format(
      "{}: decompressed content exceeds the {} byte input cap "
      "(resource_limits.max_input_file_size; a decompression bomb?)",
      codec,
      max_bytes);
}

/// The cap error of @p codec when appending @p n bytes to @p text would
/// pass @p max_bytes, else nullopt.
[[nodiscard]] std::optional<std::string> fio_cap_violation(
    const std::string& text,
    std::size_t n,
    std::optional<std::uint64_t> max_bytes,
    std::string_view codec)
{
  if (max_bytes.has_value()
      && static_cast<std::uint64_t>(text.size()) + n > *max_bytes)
  {
    return fio_cap_error(codec, *max_bytes);
  }
  return std::nullopt;
}

[[nodiscard]] std::expected<std::string, std::string> fio_decode_zstd(
    std::string_view bytes, std::optional<std::uint64_t> max_bytes)
{
  const std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)> stream {
      ZSTD_createDStream(), &ZSTD_freeDStream};
  if (!stream) {
    return std::unexpected(std::string {"zstd: ZSTD_createDStream failed"});
  }
  std::string text;
  std::vector<char> out(ZSTD_DStreamOutSize());
  ZSTD_inBuffer ib {.src = bytes.data(), .size = bytes.size(), .pos = 0};
  std::size_t rem = 0;
  while (ib.pos < ib.size) {
    ZSTD_outBuffer ob {.dst = out.data(), .size = out.size(), .pos = 0};
    rem = ZSTD_decompressStream(stream.get(), &ob, &ib);
    if (ZSTD_isError(rem) != 0U) {
      return std::unexpected(std::format("zstd: {}", ZSTD_getErrorName(rem)));
    }
    if (auto cap_error = fio_cap_violation(text, ob.pos, max_bytes, "zstd")) {
      return std::unexpected(std::move(*cap_error));
    }
    text.append(out.data(), ob.pos);
  }
  // A frame that ends mid-block leaves rem > 0; flush what is buffered.
  while (rem != 0) {
    ZSTD_outBuffer ob {.dst = out.data(), .size = out.size(), .pos = 0};
    rem = ZSTD_decompressStream(stream.get(), &ob, &ib);
    if (ZSTD_isError(rem) != 0U) {
      return std::unexpected(std::format("zstd: {}", ZSTD_getErrorName(rem)));
    }
    if (ob.pos == 0) {
      return std::unexpected(std::string {"zstd: truncated frame"});
    }
    if (auto cap_error = fio_cap_violation(text, ob.pos, max_bytes, "zstd")) {
      return std::unexpected(std::move(*cap_error));
    }
    text.append(out.data(), ob.pos);
  }
  return text;
}

/// Decode the gzip members of @p bytes (zlib streams are accepted too).
[[nodiscard]] std::expected<std::string, std::string> fio_decode_gzip(
    std::string& bytes, std::optional<std::uint64_t> max_bytes)
{
  z_stream zs {};
  // windowBits 15 + 32 = detect the gzip or zlib wrapper.
  constexpr int kAutoWindow = 15 + 32;
  if (inflateInit2(&zs, kAutoWindow) != Z_OK) {
    return std::unexpected(std::string {"gzip: inflateInit2 failed"});
  }
  const std::unique_ptr<z_stream, decltype(&inflateEnd)> guard {&zs,
                                                                &inflateEnd};
  std::string text;
  std::vector<char> out(kFioChunk);
  const std::span<char> input {bytes};
  std::size_t pos = 0;
  while (true) {
    if (zs.avail_in == 0 && pos < input.size()) {
      const auto n = std::min(input.size() - pos, kFioChunk);
      // zlib's API takes a non-const input pointer.
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      zs.next_in = reinterpret_cast<Bytef*>(input.subspan(pos).data());
      zs.avail_in = static_cast<uInt>(n);
      pos += n;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    const int rc = inflate(&zs, Z_NO_FLUSH);
    const auto produced = out.size() - zs.avail_out;
    if (auto cap_error = fio_cap_violation(text, produced, max_bytes, "gzip")) {
      return std::unexpected(std::move(*cap_error));
    }
    text.append(out.data(), produced);
    const bool input_done = zs.avail_in == 0 && pos == input.size();
    if (rc == Z_STREAM_END) {
      if (input_done) {
        return text;
      }
      // Another gzip member follows.
      if (inflateReset(&zs) != Z_OK) {
        return std::unexpected(std::string {"gzip: inflateReset failed"});
      }
      continue;
    }
    if (rc == Z_BUF_ERROR && input_done) {
      return std::unexpected(std::string {"gzip: truncated stream"});
    }
    if (rc != Z_OK && rc != Z_BUF_ERROR) {
      return std::unexpected(std::format(
          "gzip: {}", zs.msg != nullptr ? zs.msg : "inflate failed"));
    }
  }
}

[[nodiscard]] std::atomic<std::uint64_t>& fio_native_counter() noexcept
{
  static std::atomic<std::uint64_t> counter {0};
  return counter;
}

}  // namespace

std::string_view codec_extension(FileCodec codec) noexcept
{
  switch (codec) {
    case FileCodec::zstd:
      return ".zst";
    case FileCodec::gzip:
      return ".gz";
    case FileCodec::none:
      break;
  }
  return "";
}

FileCodec codec_from_name(std::string_view name) noexcept
{
  if (name == "gzip") {
    return FileCodec::gzip;
  }
  if (name == "none" || name == "uncompressed") {
    return FileCodec::none;
  }
  return FileCodec::zstd;
}

void set_lp_file_codec(FileCodec codec) noexcept
{
  fio_lp_codec_slot().store(codec, std::memory_order_relaxed);
}

FileCodec lp_file_codec() noexcept
{
  return fio_lp_codec_slot().load(std::memory_order_relaxed);
}

Result<> compress_file_atomic(const fs::path& src,
                              const fs::path& dst,
                              FileCodec codec,
                              FileClass cls,
                              AtomicFileOptions base) noexcept
{
  return fio_guarded(
      dst,
      FileOp::write,
      [&] -> Result<>
      {
        std::ifstream in(src, std::ios::binary);
        if (!in.is_open()) {
          const int err = errno != 0 ? errno : ENOENT;
          return std::unexpected(FileError {
              .path = src.string(),
              .op = FileOp::open,
              .errnum = err,
              .detail = fio_errno_text(err),
          });
        }
        const auto what = dst.string();
        auto written = with_atomic_fd(
            dst,
            [&](int fd) -> std::expected<void, std::string>
            {
              if (const int err =
                      fio_compress_fault().load(std::memory_order_acquire);
                  err != 0)
              {
                return std::unexpected(
                    std::format("injected fault: {}", fio_errno_text(err)));
              }
              return fio_compress_stream(in, fd, codec, what);
            },
            atomic_options(cls, base));
        if (!written) {
          auto e = make_error(dst, FileOp::write, std::move(written.error()));
          if (e.errnum == 0) {
            e.errnum = errno_in_text(e.detail);
          }
          return std::unexpected(std::move(e));
        }
        return {};
      });
}

Result<std::string> read_file_decompressed(
    const fs::path& path,
    FileCodec codec,
    std::optional<std::uint64_t> max_bytes) noexcept
{
  return fio_guarded(
      path,
      FileOp::read,
      [&] -> Result<std::string>
      {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
          const int err = errno != 0 ? errno : ENOENT;
          return std::unexpected(FileError {
              .path = path.string(),
              .op = FileOp::open,
              .errnum = err,
              .detail = fio_errno_text(err),
          });
        }
        // The stored size is capped too (a plain file,
        // or compressed data larger than the cap).
        std::error_code size_ec;
        const auto stored = fs::file_size(path, size_ec);
        if (!size_ec && max_bytes.has_value() && stored > *max_bytes) {
          return std::unexpected(FileError {
              .path = path.string(),
              .op = FileOp::read,
              .errnum = EFBIG,
              .detail =
                  std::format("file size {} exceeds the {} byte input cap",
                              stored,
                              *max_bytes),
          });
        }
        std::string bytes {std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>()};
        if (in.bad()) {
          const int err = errno != 0 ? errno : EIO;
          return std::unexpected(FileError {
              .path = path.string(),
              .op = FileOp::read,
              .errnum = err,
              .detail = fio_errno_text(err),
          });
        }
        std::expected<std::string, std::string> text {};
        switch (codec) {
          case FileCodec::zstd:
            text = fio_decode_zstd(bytes, max_bytes);
            break;
          case FileCodec::gzip:
            text = fio_decode_gzip(bytes, max_bytes);
            break;
          case FileCodec::none:
            return bytes;
        }
        if (!text) {
          return std::unexpected(FileError {
              .path = path.string(),
              .op = FileOp::read,
              .errnum = 0,
              .detail = std::move(text.error()),
          });
        }
        return std::move(*text);
      });
}

Result<> remove_file(const fs::path& path) noexcept
{
  return fio_guarded(path,
                     FileOp::remove,
                     [&] -> Result<>
                     {
                       std::error_code ec;
                       fs::remove(path, ec);
                       if (ec && ec != std::errc::no_such_file_or_directory) {
                         return std::unexpected(FileError {
                             .path = path.string(),
                             .op = FileOp::remove,
                             .errnum = ec.value(),
                             .detail = ec.message(),
                         });
                       }
                       return {};
                     });
}

StagedNativeFile::StagedNativeFile(fs::path final_path) noexcept
    : m_final_(std::move(final_path))
{
  try {
    const auto n = fio_native_counter().fetch_add(1, std::memory_order_relaxed);
    const auto name = std::format(".{}.{}.n{}.tmp{}",
                                  m_final_.filename().string(),
                                  ::getpid(),
                                  n,
                                  m_final_.extension().string());
    m_raw_ = m_final_.parent_path() / name;
    temp_registry::track(m_raw_);
  } catch (...) {
    m_raw_.clear();  // construction never throws; commit reports it
  }
}

StagedNativeFile::~StagedNativeFile() noexcept
{
  discard();
}

fs::path StagedNativeFile::raw_stem() const
{
  auto stem = m_raw_;
  stem.replace_extension();
  return stem;
}

void StagedNativeFile::discard() noexcept
{
  if (m_raw_.empty() || m_done_) {
    return;
  }
  m_done_ = true;
  if (auto r = remove_file(m_raw_); !r) {
    try {
      SPDLOG_WARN("{}", r.error().message());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }
  temp_registry::untrack(m_raw_);
}

Result<fs::path> StagedNativeFile::commit(FileCodec codec,
                                          FileClass cls) noexcept
{
  if (m_raw_.empty() || m_done_) {
    return std::unexpected(FileError {
        .path = m_final_.string(),
        .op = FileOp::write,
        .errnum = 0,
        .detail = "no staged file to commit",
    });
  }
  auto result = fio_guarded(
      m_final_,
      FileOp::write,
      [&] -> Result<fs::path>
      {
        auto dst = m_final_;
        dst += std::string {codec_extension(codec)};
        if (codec != FileCodec::none) {
          if (auto c = compress_file_atomic(m_raw_, dst, codec, cls); !c) {
            return std::unexpected(std::move(c.error()));
          }
          return dst;
        }
        // Plain: the raw file is complete -- fsync it when the policy asks
        // for it, then rename it over the final name (same directory).
        if (fsync_for(cls)) {
          if (const int err = fio_fsync_path(m_raw_); err != 0) {
            return std::unexpected(FileError {
                .path = m_raw_.string(),
                .op = FileOp::flush,
                .errnum = err,
                .detail = fio_errno_text(err),
            });
          }
        }
        std::error_code ec;
        fs::rename(m_raw_, dst, ec);
        if (ec) {
          return std::unexpected(FileError {
              .path = dst.string(),
              .op = FileOp::rename,
              .errnum = ec.value(),
              .detail = ec.message(),
          });
        }
        if (fsync_for(cls)) {
          fio_fsync_dir(dst.parent_path());
        }
        return dst;
      });
  discard();  // the raw file goes on every path (gone already after rename)
  return result;
}

// ── seams ────────────────────────────────────────────────────────────────

void fio_detail::set_stream_fault(int nth, int err) noexcept
{
  auto& fault = fio_stream_fault();
  fault.err.store(err, std::memory_order_release);
  fault.nth.store(nth, std::memory_order_release);
}

#if !GTOPT_USE_ARROW
OutputStreamPtr fio_detail::with_stream_fault(OutputStreamPtr stream)
{
  const auto& fault = fio_stream_fault();
  const int nth = fault.nth.load(std::memory_order_acquire);
  if (nth < 0) {
    return stream;
  }
  return std::make_shared<FioFaultySink>(
      std::move(stream), nth, fault.err.load(std::memory_order_acquire));
}
#endif

void fio_detail::set_compress_fault(int err) noexcept
{
  fio_compress_fault().store(err, std::memory_order_release);
}

}  // namespace gtopt::fio
