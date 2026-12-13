/**
 * @file      table_file_writer.hpp
 * @brief     Plain "Arrow table -> file" writer (Parquet / CSV), atomic
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One call writes one `arrow::Table` to one file, with no notion of
 * scenes, stages or phases (no planning header is included here): the
 * writer of any program built on gtopt's infrastructure, and the layer
 * the scene / phase result streams of `output_context.cpp` sit on.
 *
 * - Parquet: codec by name (the `output_compression` names: `zstd`, the
 *   default, `snappy`, `gzip`, `brotli`, `lz4`, `lzo`, `none` /
 *   `uncompressed` / empty), `compression_level` clamped to the codec's
 *   range (0 = the codec's default), optional footer key-value metadata.
 * - CSV: rendered by Arrow (`csv_table_writer.hpp`, `table_to_csv`: header
 *   unquoted, cells quoted only when needed) or with Arrow's default
 *   options (header and text always quoted, the result-stream layout);
 *   `zstd` / `gzip` give `.csv.zst` / `.csv.gz`, no codec a plain `.csv`.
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

#include <arrow/util/type_fwd.h>

namespace arrow
{
class Table;
}  // namespace arrow

namespace parquet
{
class WriterProperties;
}  // namespace parquet

namespace gtopt
{

/// File format of `write_table_file`.
enum class TableFileFormat : std::uint8_t
{
  parquet = 0,
  csv = 1,
};

/// How a CSV table is quoted.
enum class TableCsvQuoting : std::uint8_t
{
  /// `csv_table_writer.hpp` rules: header unquoted, a cell quoted only
  /// when it holds a delimiter, quote or line end (default).
  minimal = 0,
  /// `arrow::csv::WriteOptions::Defaults()`: header and every text cell
  /// quoted (the layout of gtopt's CSV result streams).
  arrow_default = 1,
};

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

/// The Arrow codec of Parquet codec name @p name, or nullopt when the
/// name is unknown.  `none` / `uncompressed` / "" give UNCOMPRESSED, `lz4`
/// the Hadoop-framed LZ4 Parquet writers accept.
[[nodiscard]] std::optional<arrow::Compression::type> parquet_codec_from_name(
    std::string_view name) noexcept;

/// The level handed to Arrow for @p codec: `0` (or a codec without
/// levels) = the codec's default, else @p level clamped to its range.
[[nodiscard]] int table_codec_level(arrow::Compression::type codec,
                                    int level) noexcept;

/// The file extension `write_table_file` appends for @p options:
/// `.parquet`, `.csv`, `.csv.zst` or `.csv.gz`; empty when the codec of a
/// Parquet file or a compressed CSV is unknown.
[[nodiscard]] std::string table_file_extension(
    const TableWriteOptions& options);

/// Write @p table to `<stem><extension>` (see `table_file_extension`).
/// Returns the file written: that name, or `<name>.gtseal` when gtopt's
/// confidential mode seals every output (the name itself when the output
/// is omitted by that policy).
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_table_file(const arrow::Table& table,
                 const std::filesystem::path& stem,
                 const TableWriteOptions& options = {}) noexcept;

/// Lower level: write @p table as Parquet to the exact file @p path with
/// the caller's writer properties @p props (codec, encodings, statistics);
/// the Parquet / staging members of @p options apply, `format`,
/// `compression` and `compression_level` are ignored.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_parquet_table_file(
    const arrow::Table& table,
    const std::filesystem::path& path,
    const std::shared_ptr<parquet::WriterProperties>& props,
    const TableWriteOptions& options = {}) noexcept;

/// Lower level: write @p table as CSV to the exact file @p path, through
/// the stream codec @p codec (UNCOMPRESSED = plain CSV; the caller names
/// the file).  `csv_quoting` and the staging members of @p options apply.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_csv_table_file(const arrow::Table& table,
                     const std::filesystem::path& path,
                     arrow::Compression::type codec,
                     const TableWriteOptions& options = {}) noexcept;

/// The writer properties `write_table_file` uses for a Parquet file:
/// codec and level, everything else Arrow's defaults.  nullptr when the
/// codec name is unknown.
[[nodiscard]] std::shared_ptr<parquet::WriterProperties>
table_parquet_properties(std::string_view compression, int level = 0);

}  // namespace gtopt
