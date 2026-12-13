/**
 * @file      table_file_writer.cpp
 * @brief     Plain "Arrow table -> file" writer (Parquet / CSV), atomic
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See table_file_writer.hpp.  The staged write below is the one the scene
 * / phase result streams of output_context.cpp always used (moved here
 * unchanged), so their bytes are those of the former writer.
 */

#include <algorithm>
#include <array>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/util/compression.h>
#include <arrow/util/key_value_metadata.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/table_file_writer.hpp>
#include <parquet/arrow/writer.h>
#include <parquet/properties.h>

namespace gtopt
{

namespace
{

/// Write one whole file through a staged stream: @p fill
/// writes the bytes; on success the stream is closed and the file renamed
/// to @p filename, on any failure the staging file is deleted, so no
/// truncated file is ever left under the final name.
template<typename Fill>
[[nodiscard]] std::expected<std::filesystem::path, std::string>
table_write_staged(const std::filesystem::path& path,
                   const TableWriteOptions& options,
                   Fill&& fill)
{
  if (options.create_parent) {
    if (const auto parent = path.parent_path(); !parent.empty()) {
      std::error_code ec;
      // false also means "already there": only the error code tells.
      (void)sandbox_create_directories(parent, ec);
      if (ec) {
        return std::unexpected(std::format(
            "cannot create '{}': {}", parent.string(), ec.message()));
      }
    }
  }
  auto staged = open_staged_output_stream(path.string(), options.confidential);
  if (!staged) {
    return std::unexpected(std::move(staged.error()));
  }
  auto status = std::forward<Fill>(fill)(staged->stream);
  if (status.ok() && !staged->stream->closed()) {
    status = staged->stream->Close();
  }
  if (status.ok()) {
    const auto cls =
        options.critical ? fio::FileClass::critical : fio::FileClass::bulk;
    if (auto done = fio::commit_staged(*staged, cls); !done) {
      status = arrow::Status::IOError(done.error().message());
    } else {
      return std::filesystem::path {staged->path};
    }
  }
  abandon_staged_output(*staged);
  return std::unexpected(status.ToString());
}

/// The CSV bytes of @p table into @p out (not closed).
[[nodiscard]] arrow::Status table_write_csv_stream(const arrow::Table& table,
                                                   TableCsvQuoting quoting,
                                                   arrow::io::OutputStream* out)
{
  if (quoting == TableCsvQuoting::arrow_default) {
    return arrow::csv::WriteCSV(
        table, arrow::csv::WriteOptions::Defaults(), out);
  }
  auto text = table_to_csv(table);
  if (!text) {
    return arrow::Status::Invalid(text.error());
  }
  return out->Write(text->data(), static_cast<std::int64_t>(text->size()));
}

/// The stream codec and file suffix of a compressed CSV, nullopt for a
/// plain CSV, an error text for an unknown codec.
struct CsvCodec
{
  arrow::Compression::type codec {arrow::Compression::UNCOMPRESSED};
  std::string_view suffix {".csv"};
};

[[nodiscard]] std::optional<CsvCodec> csv_codec_from_name(
    std::string_view name) noexcept
{
  if (name.empty() || name == "none" || name == "uncompressed") {
    return CsvCodec {};
  }
  if (name == "zstd") {
    return CsvCodec {
        .codec = arrow::Compression::ZSTD,
        .suffix = ".csv.zst",
    };
  }
  if (name == "gzip") {
    return CsvCodec {
        .codec = arrow::Compression::GZIP,
        .suffix = ".csv.gz",
    };
  }
  return std::nullopt;
}

}  // namespace

std::optional<arrow::Compression::type> parquet_codec_from_name(
    std::string_view name) noexcept
{
  // Keep in lock-step with `probe_parquet_codec` (output_context.cpp) and
  // with the JSON-side `CompressionCodec` enum in `planning_enums.hpp`.
  static constexpr std::
      array<std::pair<std::string_view, arrow::Compression::type>, 9>
          codec_map {
              {
                  {"", arrow::Compression::UNCOMPRESSED},
                  {"none", arrow::Compression::UNCOMPRESSED},
                  {"uncompressed", arrow::Compression::UNCOMPRESSED},
                  {"snappy", arrow::Compression::SNAPPY},
                  {"gzip", arrow::Compression::GZIP},
                  {"brotli", arrow::Compression::BROTLI},
                  {"zstd", arrow::Compression::ZSTD},
                  // Parquet rejects `LZ4_FRAME` (an Arrow-level frame
                  // wrapper) — use `LZ4` (the legacy Hadoop variant) for
                  // the JSON/CLI keyword `lz4`, which parquet writers
                  // accept.
                  {"lz4", arrow::Compression::LZ4},
                  {"lzo", arrow::Compression::LZO},
              },
          };
  for (const auto& [n, codec] : codec_map) {
    if (n == name) {
      return codec;
    }
  }
  return std::nullopt;
}

int table_codec_level(arrow::Compression::type codec, int level) noexcept
{
  if (level == 0 || !arrow::util::Codec::SupportsCompressionLevel(codec)) {
    return arrow::util::kUseDefaultCompressionLevel;
  }
  const auto lo = arrow::util::Codec::MinimumCompressionLevel(codec);
  const auto hi = arrow::util::Codec::MaximumCompressionLevel(codec);
  if (lo.ok() && hi.ok()) {
    return std::clamp(level, *lo, *hi);
  }
  return level;
}

std::string table_file_extension(const TableWriteOptions& options)
{
  if (options.format == TableFileFormat::parquet) {
    return parquet_codec_from_name(options.compression).has_value()
        ? std::string {".parquet"}
        : std::string {};
  }
  const auto csv = csv_codec_from_name(options.compression);
  return csv ? std::string {csv->suffix} : std::string {};
}

std::shared_ptr<parquet::WriterProperties> table_parquet_properties(
    std::string_view compression, int level)
{
  const auto codec = parquet_codec_from_name(compression);
  if (!codec) {
    return nullptr;
  }
  parquet::WriterProperties::Builder builder;
  builder.compression(*codec);
  if (const auto lvl = table_codec_level(*codec, level);
      lvl != arrow::util::kUseDefaultCompressionLevel)
  {
    builder.compression_level(lvl);
  }
  return builder.build();
}

std::expected<std::filesystem::path, std::string> write_parquet_table_file(
    const arrow::Table& table,
    const std::filesystem::path& path,
    const std::shared_ptr<parquet::WriterProperties>& props,
    const TableWriteOptions& options) noexcept
{
  try {
    const auto& used =
        props != nullptr ? props : parquet::default_writer_properties();
    // Footer metadata: parquet::arrow drops Arrow schema metadata unless
    // `store_schema` is set, so the keys go into the footer through
    // `FileWriter::AddKeyValueMetadata`.  Without metadata the one-call
    // `WriteTable` path runs.
    return table_write_staged(
        path,
        options,
        [&](const std::shared_ptr<arrow::io::OutputStream>& output)
            -> arrow::Status
        {
          if (options.footer_metadata.empty()) {
            return parquet::arrow::WriteTable(table,
                                              arrow::default_memory_pool(),
                                              output,
                                              options.parquet_chunk_size,
                                              used);
          }
          ARROW_ASSIGN_OR_RAISE(
              auto writer,
              parquet::arrow::FileWriter::Open(
                  *table.schema(), arrow::default_memory_pool(), output, used));
          ARROW_RETURN_NOT_OK(
              writer->WriteTable(table, options.parquet_chunk_size));
          std::vector<std::string> keys;
          std::vector<std::string> values;
          keys.reserve(options.footer_metadata.size());
          values.reserve(options.footer_metadata.size());
          for (const auto& [k, v] : options.footer_metadata) {
            keys.push_back(k);
            values.push_back(v);
          }
          ARROW_RETURN_NOT_OK(
              writer->AddKeyValueMetadata(arrow::KeyValueMetadata::Make(
                  std::move(keys), std::move(values))));
          return writer->Close();
        });
  } catch (const std::exception& e) {
    return std::unexpected("'" + path.string() + "': " + e.what());
  } catch (...) {
    return std::unexpected("'" + path.string() + "': unknown exception");
  }
}

std::expected<std::filesystem::path, std::string> write_csv_table_file(
    const arrow::Table& table,
    const std::filesystem::path& path,
    arrow::Compression::type codec,
    const TableWriteOptions& options) noexcept
{
  try {
    return table_write_staged(
        path,
        options,
        [&](const std::shared_ptr<arrow::io::OutputStream>& file_output)
            -> arrow::Status
        {
          if (codec == arrow::Compression::UNCOMPRESSED) {
            return table_write_csv_stream(
                table, options.csv_quoting, file_output.get());
          }
          ARROW_ASSIGN_OR_RAISE(
              const auto stream_codec,
              arrow::util::Codec::Create(
                  codec, table_codec_level(codec, options.compression_level)));
          ARROW_ASSIGN_OR_RAISE(const auto compressed_output,
                                arrow::io::CompressedOutputStream::Make(
                                    stream_codec.get(), file_output));
          ARROW_RETURN_NOT_OK(table_write_csv_stream(
              table, options.csv_quoting, compressed_output.get()));
          return compressed_output->Close();
        });
  } catch (const std::exception& e) {
    return std::unexpected("'" + path.string() + "': " + e.what());
  } catch (...) {
    return std::unexpected("'" + path.string() + "': unknown exception");
  }
}

std::expected<std::filesystem::path, std::string> write_table_file(
    const arrow::Table& table,
    const std::filesystem::path& stem,
    const TableWriteOptions& options) noexcept
{
  try {
    if (options.format == TableFileFormat::parquet) {
      const auto props = table_parquet_properties(options.compression,
                                                  options.compression_level);
      if (props == nullptr) {
        return std::unexpected(
            std::format("'{}': unknown Parquet compression '{}'",
                        stem.string(),
                        options.compression));
      }
      return write_parquet_table_file(
          table, stem.string() + ".parquet", props, options);
    }
    const auto csv = csv_codec_from_name(options.compression);
    if (!csv) {
      return std::unexpected(
          std::format("'{}': unknown CSV compression '{}' (zstd, gzip, none)",
                      stem.string(),
                      options.compression));
    }
    return write_csv_table_file(
        table, stem.string() + std::string {csv->suffix}, csv->codec, options);
  } catch (const std::exception& e) {
    return std::unexpected("'" + stem.string() + "': " + e.what());
  } catch (...) {
    return std::unexpected("'" + stem.string() + "': unknown exception");
  }
}

}  // namespace gtopt
