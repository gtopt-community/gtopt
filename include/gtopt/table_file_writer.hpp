/**
 * @file      table_file_writer.hpp
 * @brief     Plain "table -> file" writer (Parquet / CSV), atomic
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One call writes one table to one file, with no notion of
 * scenes, stages or phases (no planning header is included here): the
 * writer of any program built on gtopt's infrastructure, and the layer
 * the scene / phase result streams of `output_context.cpp` sit on.
 *
 * - Parquet (Arrow ON only): codec by name (the `output_compression`
 *   names: `zstd`, the default, `snappy`, `gzip`, `brotli`, `lz4`, `lzo`,
 *   `none` / `uncompressed` / empty), `compression_level` clamped to the
 *   codec's range (0 = the codec's default), optional footer key-value
 *   metadata.  With Arrow OFF (issue #1053) asking for Parquet is a clear
 *   error.
 * - CSV: rendered by Arrow (`csv_table_writer.hpp`, `table_to_csv`: header
 *   unquoted, cells quoted only when needed) with Arrow ON, or by the
 *   rapidcsv writer (include/gtopt/csv_writer.hpp) with Arrow OFF — the
 *   same data and the same shortest round-trip doubles, but the quotes may
 *   differ; `zstd` / `gzip` give `.csv.zst` /
 *   `.csv.gz`, no codec a plain `.csv`.
 * - Atomic: the bytes go to the hidden staging name `.<name>.tmp` in the
 *   target's directory (`confidential_mode.hpp`, `open_staged_output_stream`)
 *   through the path sandbox and the output certificate's hashing stream,
 *   and are renamed to the final name only after a successful close
 *   (`fio::commit_staged`, fsync per the process `output_fsync` policy).
 *   A failed write never leaves a truncated file under the final name.
 *
 * Nothing throws: errors come back as text.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/arrow_types.hpp>

#if GTOPT_USE_ARROW
#  include <arrow/type_fwd.h>
#  include <arrow/util/type_fwd.h>
#endif

#if GTOPT_USE_ARROW
namespace parquet
{
class WriterProperties;
}  // namespace parquet
#endif

namespace gtopt
{

/// File format of `write_table_file`.
enum class TableFileFormat : std::uint8_t
{
  parquet = 0,
  csv = 1,
};

/// How Arrow quotes a CSV table; a build without Arrow has one quoting
/// (csv_writer.hpp) and ignores this.
enum class TableCsvQuoting : std::uint8_t
{
  /// `csv_table_writer.hpp` rules: header unquoted, a cell quoted only
  /// when it holds a delimiter, quote or line end (default).
  minimal = 0,
  /// Arrow's default layout: header and every text cell quoted (the layout
  /// of gtopt's CSV result streams).
  arrow_default = 1,
};

/// Stream codec of a compressed CSV file (the arrow::Compression subset
/// the CSV path uses).
#if GTOPT_USE_ARROW
using TableCsvCodec = arrow::Compression::type;
#else
enum class TableCsvCodec : std::uint8_t
{
  uncompressed = 0,
  gzip = 1,
  zstd = 2,
};
#endif

/// Options of `write_table_file`.
struct TableWriteOptions
{
  TableFileFormat format {TableFileFormat::parquet};
  /// Codec name (the `output_compression` names); default `zstd`.
  std::string compression {"zstd"};
  /// Codec level; 0 = the codec's default.  Ignored by codecs without
  /// levels (snappy, lz4).
  int compression_level {0};
  TableCsvQuoting csv_quoting {TableCsvQuoting::minimal};
  /// Parquet rows per row group (`parquet::arrow::WriteTable` chunk size).
  std::int64_t parquet_chunk_size {4L * 1024L * 1024L};
  /// Parquet footer key-value metadata (e.g. a run id); empty = none.
  std::vector<std::pair<std::string, std::string>> footer_metadata {};
  /// A confidential output: sealed or omitted under gtopt's confidential
  /// output policy whatever its name (no effect outside that mode).
  bool confidential {false};
  /// fsync the file whatever the `output_fsync` policy (a `critical`
  /// file); false = a bulk result file (fsync only under `all`).
  bool critical {false};
  /// Create the missing parent directories (through the path sandbox).
  bool create_parent {true};
};

#if GTOPT_USE_ARROW
/// The Arrow codec of Parquet codec name @p name, or nullopt when the
/// name is unknown.  `none` / `uncompressed` / "" give UNCOMPRESSED, `lz4`
/// the Hadoop-framed LZ4 Parquet writers accept.
[[nodiscard]] std::optional<arrow::Compression::type> parquet_codec_from_name(
    std::string_view name) noexcept;

/// The level handed to Arrow for @p codec: `0` (or a codec without
/// levels) = the codec's default, else @p level clamped to its range.
[[nodiscard]] int table_codec_level(arrow::Compression::type codec,
                                    int level) noexcept;
#endif

/// The file extension `write_table_file` appends for @p options:
/// `.parquet`, `.csv`, `.csv.zst` or `.csv.gz`; empty when the codec of a
/// compressed CSV is unknown.
[[nodiscard]] std::string table_file_extension(
    const TableWriteOptions& options);

/// Write @p table to `<stem><extension>` (see `table_file_extension`).
/// Returns the file written: that name, or `<name>.gtseal` when gtopt's
/// confidential mode seals every output (the name itself when the output
/// is omitted by that policy).
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_table_file(const TableRef& table,
                 const std::filesystem::path& stem,
                 const TableWriteOptions& options = {}) noexcept;

#if GTOPT_USE_ARROW
/// Lower level: write @p table as Parquet to the exact file @p path with
/// the caller's writer properties @p props (codec, encodings, statistics);
/// the Parquet / staging members of @p options apply, `format`,
/// `compression` and `compression_level` are ignored.  Arrow ON only.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_parquet_table_file(
    const TableRef& table,
    const std::filesystem::path& path,
    const std::shared_ptr<parquet::WriterProperties>& props,
    const TableWriteOptions& options = {}) noexcept;
#endif

/// Lower level: write @p table as CSV to the exact file @p path, through
/// the stream codec @p codec (uncompressed = plain CSV; the caller names
/// the file).  `csv_quoting` and the staging members of @p options apply.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_csv_table_file(const TableRef& table,
                     const std::filesystem::path& path,
                     TableCsvCodec codec,
                     const TableWriteOptions& options = {}) noexcept;

/// Compress CSV text with @p codec (the no-Arrow zlib / libzstd path;
/// Arrow ON compresses through its stream codecs instead).  Each call
/// produces one independent member / frame: concatenating the results of
/// per-phase calls yields a valid `.csv.zst` / `.csv.gz` file that the
/// readers decode in sequence.
[[nodiscard]] std::expected<std::string, std::string> compress_table_csv(
    std::string_view plain, TableCsvCodec codec, int level = 0);

/// How a Parquet file lays its values out; the default is Arrow's.
struct TableParquetLayout
{
  /// A dictionary page per column chunk: pays for columns that repeat
  /// values, costs time and space for measured or simulated reals.
  bool dictionary {true};
  /// Without a dictionary: float columns as BYTE_STREAM_SPLIT (the k-th
  /// bytes of all values together, lossless).  Smooth series compress
  /// better and faster than the plain layout.
  bool byte_stream_split {false};
  /// Min / max statistics and the page index.  They let a reader skip
  /// row groups; in a table of thousands of columns they are most of the
  /// footer, which every reader parses first.
  bool statistics {true};
};

#if GTOPT_USE_ARROW
/// The writer properties `write_table_file` uses for a Parquet file:
/// codec and level, @p layout, everything else Arrow's defaults.  nullptr
/// when the codec name is unknown.  Arrow ON only.
[[nodiscard]] std::shared_ptr<parquet::WriterProperties>
table_parquet_properties(std::string_view compression,
                         int level = 0,
                         const TableParquetLayout& layout = {});
#endif

/// One table file written batch by batch, so a long table never has to be
/// in memory: Parquet (a row group per batch) or CSV, staged under the
/// hidden `.<name>.tmp` and renamed to its name by `commit`.  A writer
/// dropped without `commit` (an error, an interrupted run) leaves no file
/// and does not touch an earlier one of that name.
///
/// With Arrow OFF a CSV is written by rapidcsv (compressed: one member /
/// frame per batch), a cell in need of quotes gets them in any batch, and
/// a Parquet file is an error of `open`.
class TableStreamWriter
{
public:
  /// Start the exact file @p path (no extension is appended) for batches
  /// of @p schema.  @p options as in `write_table_file`; a CSV takes the
  /// stream codec of its `compression`.  With Arrow and
  /// `TableCsvQuoting::minimal` a text cell that needs quotes is an error (the
  /// rows before it are already written); header names are quoted when one
  /// needs it.
  /// @p layout: Parquet only.
  [[nodiscard]] static std::expected<TableStreamWriter, std::string> open(
      const std::filesystem::path& path,
      const std::shared_ptr<SchemaRef>& schema,
      const TableWriteOptions& options = {},
      const TableParquetLayout& layout = {}) noexcept;

  TableStreamWriter(TableStreamWriter&&) noexcept;
  TableStreamWriter& operator=(TableStreamWriter&&) noexcept;
  TableStreamWriter(const TableStreamWriter&) = delete;
  TableStreamWriter& operator=(const TableStreamWriter&) = delete;
  ~TableStreamWriter();

  /// Append @p batch (its rows are encoded and handed to the file before
  /// the call returns).  A batch without rows is skipped.  After an error
  /// the writer only accepts being destroyed.
  [[nodiscard]] std::expected<void, std::string> write(
      const TableRef& batch) noexcept;

  /// Finish the file and rename it; returns the file written (as
  /// `write_table_file`).  Call once.
  [[nodiscard]] std::expected<std::filesystem::path, std::string>
  commit() noexcept;

private:
  struct Impl;
  explicit TableStreamWriter(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> m_impl_;
};

}  // namespace gtopt
