/**
 * @file      file_io.hpp
 * @brief     gtopt::fio -- the one file layer: atomic writes, staged Arrow
 *            outputs, fsync policy, directories, free space, pre-flight
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every file gtopt WRITES goes through this layer. It is
 * built on the two existing modules, never beside them:
 *
 *  - `atomic_file.hpp`: temporary in the target's directory, write loop,
 *    fsync, checked close, rename, cleanup (`write_file_atomic`,
 *    `with_atomic_fd`);
 *  - `path_sandbox.hpp` / `confidential_mode.hpp`: the sandbox checks, the
 *    confidential output policy (plain / sealed / omitted), the
 *    output-certificate hashing stream and THE staging name of a result
 *    file, `.<name>.tmp` (`staging_path_of`).
 *
 * Guarantees, for every function here:
 *
 *  - no truncated or partial file ever appears under the final name: the
 *    previous version stays, or there is none;
 *  - nothing throws and nothing aborts: every error is a `FileError`
 *    value (path, operation, errno, text), so a file problem fails that
 *    file or step cleanly and the caller decides (output files call
 *    `record_output_write_failure` -> exit 7);
 *  - the staging / temporary file always sits in the target's directory,
 *    so the final rename(2) never crosses a file system (no EXDEV);
 *  - fsync follows one process-wide policy (`output_fsync`): `critical`
 *    files get fsync(file) + fsync(dir, best effort), `bulk` result
 *    streams only under `all`.
 *
 * SIGXFSZ (a write past RLIMIT_FSIZE) is blocked by the signal manager of
 * the standalone binary, so such a write fails with EFBIG and is reported
 * here like ENOSPC.
 *
 * Raw `std::ofstream` / `fopen` / `arrow::io::FileOutputStream::Open`
 * outside this layer are refused by `tools/check_raw_file_io.py`.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/atomic_file.hpp>
#include <gtopt/planning_enums.hpp>

#if !GTOPT_USE_ARROW
#  include <gtopt/output_sink.hpp>
#endif

#if GTOPT_USE_ARROW
namespace arrow
{
class Status;
class Table;
namespace io
{
class OutputStream;
}  // namespace io
}  // namespace arrow

namespace parquet
{
class WriterProperties;
class ArrowWriterProperties;
}  // namespace parquet
#endif

namespace gtopt
{
struct StagedOutputStream;
}  // namespace gtopt

namespace gtopt::fio
{

/// The step of a file operation that failed.
enum class FileOp : std::uint8_t
{
  open,
  write,
  flush,  ///< fsync / final flush
  close,
  rename,
  mkdir,
  stat,
  probe,  ///< pre-flight probe write
  remove,
  read,
};

/// Name of @p op ("open", "write", ...).
[[nodiscard]] std::string_view op_name(FileOp op) noexcept;

/// A failed file operation.
struct FileError
{
  std::string path {};
  FileOp op {FileOp::write};
  /// errno of the failure (0 when unknown, e.g. a library status).
  int errnum {0};
  /// Text of the failure (the errno text and its symbolic name, or the
  /// library's message).
  std::string detail {};

  /// `cannot <op> <path>: <detail>` (just `detail` when it already names
  /// the path).
  [[nodiscard]] std::string message() const;
};

template<typename T = void>
using Result = std::expected<T, FileError>;

/// A `FileError` from a text error of a lower layer (atomic_file, Arrow):
/// the errno is recovered from `(ENOSPC)` / `[errno 28]` when present.
[[nodiscard]] FileError make_error(const std::filesystem::path& path,
                                   FileOp op,
                                   std::string detail) noexcept;

/// The errno named in @p text (`(EACCES)`, `[errno 13]`), or 0.
[[nodiscard]] int errno_in_text(std::string_view text) noexcept;

// ── fsync policy ─────────────────────────────────────────────────────────

/// How much a file matters for durability (see `OutputFsync`).
enum class FileClass : std::uint8_t
{
  bulk,  ///< result streams: fsync only under `output_fsync = all`
  critical,  ///< solution.csv, state JSON, manifest / cert, final cuts
};

/// Set the process-wide policy (from `options.output_fsync` at start-up).
void set_fsync_policy(OutputFsync policy) noexcept;
[[nodiscard]] OutputFsync fsync_policy() noexcept;

/// Whether a file of @p cls is fsync'ed under the current policy.
[[nodiscard]] bool fsync_for(FileClass cls) noexcept;

/// @p base with `sync_data` / `sync_directory` set for @p cls.
[[nodiscard]] AtomicFileOptions atomic_options(
    FileClass cls, AtomicFileOptions base = {}) noexcept;

/// `keep_partial_outputs` (default false): whether a result file cut short
/// by an interrupted write-out keeps its hidden staging name
/// `.<name>.tmp` (true) or is removed like every other temporary (false).
/// Never true in confidential mode.
void set_keep_partial_outputs(bool keep) noexcept;
[[nodiscard]] bool keep_partial_outputs() noexcept;

// ── writes ───────────────────────────────────────────────────────────────

/// Write @p bytes to @p path atomically (`write_file_atomic`).
[[nodiscard]] Result<> write_atomic(const std::filesystem::path& path,
                                    std::string_view bytes,
                                    FileClass cls = FileClass::critical,
                                    AtomicFileOptions base = {}) noexcept;

/// A case output whose bytes are at hand (already sealed or plain; no
/// confidential policy applied here): `write_atomic`, then its SHA-256
/// recorded for the output certificate.  The file is never certified
/// when the write failed.
[[nodiscard]] Result<> write_output_bytes(
    const std::filesystem::path& path,
    std::string_view bytes,
    FileClass cls = FileClass::bulk) noexcept;

#if GTOPT_USE_ARROW
/// Produces the bytes of an Arrow output into @p out (do not close it).
using ArrowProducer = std::function<arrow::Status(arrow::io::OutputStream&)>;
#endif

struct OutputWriteOptions
{
  /// A confidential market output (sealed or omitted in confidential
  /// mode whatever its name; see `open_staged_output_stream`).
  bool confidential {false};
  FileClass file_class {FileClass::bulk};
};

#if GTOPT_USE_ARROW
/// Write a case output through its staging name `.<name>.tmp`, the
/// confidential policy and the certificate's hashing stream; renamed to
/// the final name only after @p produce and the close succeeded.  Returns
/// the file written (`<path>` or `<path>.gtseal`; @p path for an omitted
/// output).  The parent directory is created.
[[nodiscard]] Result<std::filesystem::path> write_output_atomic(
    const std::filesystem::path& path,
    const ArrowProducer& produce,
    const OutputWriteOptions& options = {}) noexcept;
#endif

/// Commit a staged output whose stream closed successfully: fsync it when
/// @p cls asks for it, rename it over the final name, fsync the directory
/// (best effort).  On error the caller still owns the abandon.
[[nodiscard]] Result<> commit_staged(const StagedOutputStream& out,
                                     FileClass cls) noexcept;

#if GTOPT_USE_ARROW
/// Write @p table as Parquet to @p path atomically (the atomic writer's
/// temporary, handed to Arrow by descriptor).  Unconfined outputs only
/// (cut files, LP sidecars, spill files): no certificate, no sealing.
/// Arrow ON only; with Arrow OFF there is no Parquet (issue #1053).
[[nodiscard]] Result<> write_parquet_atomic(
    const std::filesystem::path& path,
    const arrow::Table& table,
    const std::shared_ptr<parquet::WriterProperties>& props,
    const std::shared_ptr<parquet::ArrowWriterProperties>& arrow_props,
    FileClass cls = FileClass::bulk,
    AtomicFileOptions base = {}) noexcept;
#endif

// ── directories, free space, pre-flight, temp ───────────────────────────

/// Create @p dir (and parents) through the sandbox; an existing directory
/// is fine, an existing non-directory is an error.
[[nodiscard]] Result<> ensure_dir(const std::filesystem::path& dir) noexcept;

/// statvfs(2) of the file system holding @p path.
struct DiskSpace
{
  std::uint64_t available_bytes {0};  ///< for an unprivileged user
  std::uint64_t capacity_bytes {0};
};
[[nodiscard]] Result<DiskSpace> disk_space(
    const std::filesystem::path& path) noexcept;

struct PreflightReport
{
  DiskSpace space {};
  /// `space.available_bytes < min_free_bytes` (a warning, never fatal).
  bool low_space {false};
  /// statvfs failed (some FUSE mounts): no free-space figure.
  bool space_unknown {false};
};

/// O(1) start-up check of an output directory: created (sandboxed), a
/// probe temporary written, fsync'ed, closed and removed
/// (`check_writable_dir`), then statvfs.  An error = not writable.
[[nodiscard]] Result<PreflightReport> preflight_output_dir(
    const std::filesystem::path& dir, std::uint64_t min_free_bytes) noexcept;

/// The directory for gtopt's own temporary files: `$TMPDIR` (else
/// `temp_directory_path()`) when it exists and is writable, else
/// @p fallback (the output directory: the host /tmp may be small) with a
/// WARNING, else an error naming both.
[[nodiscard]] Result<std::filesystem::path> temp_dir(
    const std::filesystem::path& fallback = {}) noexcept;

// ── compressed files, staged native writes ──────────────────────────────

/// Codec of a file written by `compress_file_atomic`.  gtopt compresses
/// with its two inline libraries only (libzstd, zlib): no external
/// program is ever run.
enum class FileCodec : std::uint8_t
{
  none,  ///< plain file
  zstd,  ///< `.zst`, libzstd level 3 (the default)
  gzip,  ///< `.gz`, zlib
};

/// Extension of @p codec: "", ".zst" or ".gz".
[[nodiscard]] std::string_view codec_extension(FileCodec codec) noexcept;

/// The codec of a codec name of the options (`lp_compression`):
/// "" / "auto" / "zstd" -> zstd, "gzip" -> gzip, "none" / "uncompressed"
/// -> none, any other name (lz4, bzip2, xz, ...) -> zstd.
[[nodiscard]] FileCodec codec_from_name(std::string_view name) noexcept;

/// Process-wide codec of every LP / MPS model file gtopt writes
/// (`lp_compression`, set at start-up; default zstd).
void set_lp_file_codec(FileCodec codec) noexcept;
[[nodiscard]] FileCodec lp_file_codec() noexcept;

/// Compress @p src into @p dst atomically (streamed; @p dst appears only
/// complete).  @p src is never modified.  `FileCodec::none` writes an
/// atomic plain copy.
[[nodiscard]] Result<> compress_file_atomic(
    const std::filesystem::path& src,
    const std::filesystem::path& dst,
    FileCodec codec,
    FileClass cls = FileClass::bulk,
    AtomicFileOptions base = {}) noexcept;

/// Read the whole file @p path and decode it with @p codec: the read side
/// of `compress_file_atomic`.  Concatenated gzip members and zstd frames
/// are decoded in sequence; a truncated or corrupt stream is an error
/// (`FileOp::read`), never a short text.  `FileCodec::none` returns the
/// bytes as they are.  A file that cannot be opened is `FileOp::open`.
///
/// @p max_bytes caps the DECOMPRESSED size (and the stored size of a
/// plain file): past it the read fails with `FileOp::read` naming the
/// cap, before more memory is taken, so a ~1 KB `.zst` that expands to
/// terabytes cannot exhaust memory.  The default is the gtopt input cap,
/// `k_default_max_decompressed_bytes` (8 GiB, the value of
/// `ResourceLimits::default_max_input_file_size`); `std::nullopt` = no
/// cap.
inline constexpr std::uint64_t k_default_max_decompressed_bytes =
    std::uint64_t {8} << 30U;

[[nodiscard]] Result<std::string> read_file_decompressed(
    const std::filesystem::path& path,
    FileCodec codec,
    std::optional<std::uint64_t> max_bytes =
        k_default_max_decompressed_bytes) noexcept;

/// Remove the file @p path; a missing file is not an error.
[[nodiscard]] Result<> remove_file(const std::filesystem::path& path) noexcept;

/// A file that a third-party library can only write BY NAME (a solver's
/// LP / MPS writer), staged in the final file's directory:
///
///  - the library writes `raw_path()` =
///    `<dir>/.<final name>.<pid>.n<counter>.tmp<final extension>`,
///    tracked by the temp registry from construction (a forced exit removes
///    it; after a SIGKILL `sweep_stale` recognises the pid);
///  - `commit(codec)` compresses it into `<final><codec extension>`
///    atomically (`none`: renames it there);
///  - the raw file is removed on EVERY path: commit success, commit
///    failure, and destruction without a commit.
class StagedNativeFile
{
public:
  /// @p final_path: the final name without the codec extension
  /// (`<dir>/model.lp`).
  explicit StagedNativeFile(std::filesystem::path final_path) noexcept;
  ~StagedNativeFile() noexcept;
  StagedNativeFile(const StagedNativeFile&) = delete;
  StagedNativeFile(StagedNativeFile&&) = delete;
  StagedNativeFile& operator=(const StagedNativeFile&) = delete;
  StagedNativeFile& operator=(StagedNativeFile&&) = delete;

  /// The raw file the library must create.
  [[nodiscard]] const std::filesystem::path& raw_path() const noexcept
  {
    return m_raw_;
  }
  /// The raw path without its extension (for writers that append it).
  [[nodiscard]] std::filesystem::path raw_stem() const;

  /// Publish the raw file as `<final><codec extension>` and remove it.
  /// Returns the final path.
  [[nodiscard]] Result<std::filesystem::path> commit(
      FileCodec codec, FileClass cls = FileClass::bulk) noexcept;

private:
  std::filesystem::path m_final_;
  std::filesystem::path m_raw_;
  bool m_done_ {false};

  void discard() noexcept;
};

// ── no traces: output-dir lock, stale-temporary sweep ──────────────────

/// Take an exclusive, non-blocking `flock` on the directory @p dir itself
/// (no lock file is created) and hold it until the process exits; the
/// kernel releases it on any death, SIGKILL included.  True when this
/// process holds it (also on a second call); false when another process
/// holds it or the file system refuses directory locks (NFS).
[[nodiscard]] bool lock_output_dir(const std::filesystem::path& dir) noexcept;

struct SweepOptions
{
  /// Descend into subdirectories (the output tree).
  bool recursive {false};
  /// Also remove pid-less staging files `.<name>.tmp`: only when this
  /// process holds the directory lock (no other gtopt writes there).
  bool staging_files {false};
  /// Also remove `gtopt_cascade_<pid>_XXXXXX` directories of dead pids.
  bool cascade_dirs {false};
};

/// Remove the temporaries a DEAD gtopt process left in @p dir (SIGKILL,
/// power loss): only gtopt's own name patterns, only when their recorded
/// pid is no longer alive (`kill(pid, 0)` = ESRCH), never a path this
/// process tracks.  Returns the paths removed.
[[nodiscard]] Result<std::vector<std::filesystem::path>> sweep_stale(
    const std::filesystem::path& dir, const SweepOptions& options) noexcept;

// ── test seams ───────────────────────────────────────────────────────────

namespace fio_detail
{

/// Make `write_output_atomic` fail: the @p nth Write (1-based) of the
/// next streams returns IOError with @p err; @p nth = 0 fails the Close
/// instead; @p nth < 0 disables the seam.  Process-wide, unit tests only.
void set_stream_fault(int nth, int err) noexcept;

#if !GTOPT_USE_ARROW
/// @p stream, wrapped to fail as `set_stream_fault` asks; @p stream itself
/// with the seam off (always outside the unit tests).
[[nodiscard]] OutputStreamPtr with_stream_fault(OutputStreamPtr stream);
#endif

/// Make the next `compress_file_atomic` calls fail with @p err (e.g.
/// ENOSPC) after the temporary was opened; 0 disables the seam.
/// Process-wide, unit tests only.
void set_compress_fault(int err) noexcept;

}  // namespace fio_detail

}  // namespace gtopt::fio
