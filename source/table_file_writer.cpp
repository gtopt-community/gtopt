/**
 * @file      table_file_writer.cpp
 * @brief     Plain "table -> file" writer (Parquet / CSV), atomic
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See table_file_writer.hpp.  The staged write below is the one the scene
 * / phase result streams of output_context.cpp always used (moved here
 * unchanged), so their bytes are those of the former writer.  Two
 * backends, selected by GTOPT_USE_ARROW:
 *
 *   * ON (default): Apache Arrow — parquet via parquet::arrow, CSV via
 *     `arrow::csv`, compressed streams via Arrow codecs.
 *   * OFF (issue #1053): the rapidcsv writer (csv_writer.hpp) and
 *     zlib / libzstd compression; Parquet output fails with a clear
 *     error.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/csv_writer.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/staged_output.hpp>
#include <gtopt/table_file_writer.hpp>
#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/csv/api.h>
#  include <arrow/io/api.h>
#  include <arrow/io/compressed.h>
#  include <arrow/util/compression.h>
#  include <arrow/util/key_value_metadata.h>
#  include <parquet/arrow/writer.h>
#  include <parquet/properties.h>
#else
#  include <zlib.h>
#  include <zstd.h>
#endif

namespace gtopt
{

namespace
{

/// The staged stream of @p path, its parent directory created on request.
[[nodiscard]] std::expected<StagedOutputStream, std::string> table_open_staged(
    const std::filesystem::path& path, const TableWriteOptions& options)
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
  return open_staged_output_stream(path.string(), options.confidential);
}

/// Write one whole file through a staged stream (internal #830): @p fill
/// writes the bytes; on success the stream is closed and the file renamed
/// to @p filename, on any failure the staging file is deleted, so no
/// truncated file is ever left under the final name.
template<typename Fill>
[[nodiscard]] std::expected<std::filesystem::path, std::string>
table_write_staged(const std::filesystem::path& path,
                   const TableWriteOptions& options,
                   Fill&& fill)
{
  auto staged = table_open_staged(path, options);
  if (!staged) {
    return std::unexpected(std::move(staged.error()));
  }
#if GTOPT_USE_ARROW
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
#else
  std::expected<void, std::string> written =
      std::forward<Fill>(fill)(staged->stream);
  if (written.has_value() && !staged->stream->closed()) {
    written = staged->stream->close();
  }
  if (written.has_value()) {
    const auto cls =
        options.critical ? fio::FileClass::critical : fio::FileClass::bulk;
    if (auto done = fio::commit_staged(*staged, cls); !done) {
      written = std::unexpected(done.error().message());
    } else {
      return std::filesystem::path {staged->path};
    }
  }
  abandon_staged_output(*staged);
  return std::unexpected(std::move(written.error()));
#endif
}

#if GTOPT_USE_ARROW

/// The CSV bytes of @p table into @p out (not closed).
[[nodiscard]] arrow::Status table_write_csv_stream(const arrow::Table& table,
                                                   TableCsvQuoting quoting,
                                                   arrow::io::OutputStream* out)
{
  if (quoting == TableCsvQuoting::arrow_default) {
    return write_csv_stream(
        table, CsvStreamQuoting::text, /*header=*/true, *out);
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

#else  // GTOPT_USE_ARROW — native CSV helpers (issue #1053)

/// The stream codec and file suffix of a compressed CSV, nullopt for a
/// plain CSV, an error text for an unknown codec.
struct CsvCodec
{
  TableCsvCodec codec {TableCsvCodec::uncompressed};
  std::string_view suffix {".csv"};
};

[[nodiscard]] std::optional<CsvCodec> csv_codec_from_name(
    std::string_view name) noexcept
{
  if (name.empty() || name == "none" || name == "uncompressed") {
    return CsvCodec {};
  }
  if (name == "zstd") {
    return CsvCodec {.codec = TableCsvCodec::zstd, .suffix = ".csv.zst"};
  }
  if (name == "gzip") {
    return CsvCodec {.codec = TableCsvCodec::gzip, .suffix = ".csv.gz"};
  }
  return std::nullopt;
}

/// Parquet asked for @p path in a build without Arrow.
[[nodiscard]] std::string table_no_parquet(const std::filesystem::path& path)
{
  return std::format(
      "'{}': Parquet output requires Arrow; this build has "
      "GTOPT_USE_ARROW=OFF (issue #1053).  Use the CSV output "
      "(output_format = 'csv')",
      path.string());
}

#endif  // GTOPT_USE_ARROW

constexpr const char* table_stream_closed = "the file is already closed";

}  // namespace

#if GTOPT_USE_ARROW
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
#endif  // GTOPT_USE_ARROW

std::string table_file_extension(const TableWriteOptions& options)
{
  if (options.format == TableFileFormat::parquet) {
#if GTOPT_USE_ARROW
    return parquet_codec_from_name(options.compression).has_value()
        ? std::string {".parquet"}
        : std::string {};
#else
    return {};  // Parquet output is feature-off with Arrow OFF
#endif
  }
  const auto csv = csv_codec_from_name(options.compression);
  return csv ? std::string {csv->suffix} : std::string {};
}

#if GTOPT_USE_ARROW
std::shared_ptr<parquet::WriterProperties> table_parquet_properties(
    std::string_view compression, int level, const TableParquetLayout& layout)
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
  if (!layout.dictionary) {
    builder.disable_dictionary();
    if (layout.byte_stream_split) {
      builder.encoding(parquet::Encoding::BYTE_STREAM_SPLIT);
    }
  }
  if (!layout.statistics) {
    builder.disable_statistics();
    builder.disable_write_page_index();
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
#else  // GTOPT_USE_ARROW — CSV through rapidcsv (issue #1053)
std::expected<std::filesystem::path, std::string> write_csv_table_file(
    const Table& table,
    const std::filesystem::path& path,
    TableCsvCodec codec,
    const TableWriteOptions& options) noexcept
{
  try {
    return table_write_staged(path,
                              options,
                              [&](const OutputStreamPtr& file_output)
                                  -> std::expected<void, std::string>
                              {
                                std::string text = render_csv_table(table);
                                if (codec != TableCsvCodec::uncompressed) {
                                  auto compressed = compress_table_csv(
                                      text, codec, options.compression_level);
                                  if (!compressed) {
                                    return std::unexpected(compressed.error());
                                  }
                                  text = std::move(*compressed);
                                }
                                return file_output->write(text);
                              });
  } catch (const std::exception& e) {
    return std::unexpected("'" + path.string() + "': " + e.what());
  } catch (...) {
    return std::unexpected("'" + path.string() + "': unknown exception");
  }
}
#endif  // GTOPT_USE_ARROW

#if !GTOPT_USE_ARROW
/// Compress @p plain with @p codec (single-shot; the CSV tables gtopt
/// writes are bounded by the run's own output size).  Each call produces
/// one independent gzip member / zstd frame: concatenating per-phase
/// results yields a valid compressed file the readers decode in sequence.
[[nodiscard]] std::expected<std::string, std::string> compress_table_csv(
    std::string_view plain, TableCsvCodec codec, int level)
{
  if (codec == TableCsvCodec::gzip) {
    z_stream zs {};
    const int wbits = 15 + 16;  // gzip header
    if (deflateInit2(&zs,
                     level > 0 ? std::min(level, Z_BEST_COMPRESSION)
                               : Z_DEFAULT_COMPRESSION,
                     Z_DEFLATED,
                     wbits,
                     8,
                     Z_DEFAULT_STRATEGY)
        != Z_OK)
    {
      return std::unexpected(std::string {"gzip: deflateInit2 failed"});
    }
    // deflateBound counts the gzip header and trailer (18 bytes);
    // compressBound only the zlib ones (6), too few for a short table.
    std::string out(deflateBound(&zs, static_cast<uLong>(plain.size())), '\0');
    // avail_in / avail_out are 32 bits: feed both sides in pieces.
    constexpr std::size_t max_piece = std::numeric_limits<uInt>::max();
    std::string_view rest {plain};
    std::size_t offered = 0;  // bytes of `out` handed to deflate so far
    int rc = Z_OK;
    while (rc == Z_OK) {
      if (zs.avail_in == 0 && !rest.empty()) {
        const auto n = std::min(rest.size(), max_piece);
        // zlib's API takes a non-const input pointer; deflate never writes
        // through next_in.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast)
        zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(rest.data()));
        zs.avail_in = static_cast<uInt>(n);
        rest.remove_prefix(n);
      }
      if (zs.avail_out == 0) {
        const auto n = std::min(out.size() - offered, max_piece);
        if (n == 0) {
          rc = Z_BUF_ERROR;
          break;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        zs.next_out = reinterpret_cast<Bytef*>(out.data() + offered);
        zs.avail_out = static_cast<uInt>(n);
        offered += n;
      }
      rc = deflate(&zs, rest.empty() ? Z_FINISH : Z_NO_FLUSH);
    }
    const auto unused = static_cast<std::size_t>(zs.avail_out);
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
      return std::unexpected(std::string {"gzip: deflate failed"});
    }
    out.resize(offered - unused);
    return out;
  }
  const auto bound = ZSTD_compressBound(plain.size());
  std::string out(bound, '\0');
  const auto clevel = level > 0 ? std::min(level, ZSTD_maxCLevel()) : 3;
  const auto n =
      ZSTD_compress(out.data(), out.size(), plain.data(), plain.size(), clevel);
  if (ZSTD_isError(n) != 0U) {
    return std::unexpected(std::format("zstd: {}", ZSTD_getErrorName(n)));
  }
  out.resize(n);
  return out;
}
#endif  // !GTOPT_USE_ARROW

// ─── TableStreamWriter ───────────────────────────────────────────────────

#if GTOPT_USE_ARROW

struct TableStreamWriter::Impl
{
  std::shared_ptr<arrow::Schema> schema;
  TableWriteOptions options;
  StagedOutputStream staged;
  std::unique_ptr<parquet::arrow::FileWriter> parquet;
  /// CSV codec, used by `compressed` for the life of the file.
  std::unique_ptr<arrow::util::Codec> codec;
  std::shared_ptr<arrow::io::OutputStream> compressed;
  arrow::io::OutputStream* csv {nullptr};  ///< `compressed` or the file
  CsvStreamQuoting quoting {CsvStreamQuoting::none};
  bool open {false};  ///< the staging file exists

  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl() { abandon(); }

  [[nodiscard]] arrow::Status start(const std::shared_ptr<arrow::Schema>& of,
                                    const TableParquetLayout& layout)
  {
    schema = of;
    if (options.format == TableFileFormat::parquet) {
      const auto props = table_parquet_properties(
          options.compression, options.compression_level, layout);
      if (props == nullptr) {
        return arrow::Status::Invalid(
            "unknown Parquet compression '", options.compression, "'");
      }
      ARROW_ASSIGN_OR_RAISE(
          parquet,
          parquet::arrow::FileWriter::Open(
              *schema, arrow::default_memory_pool(), staged.stream, props));
      return arrow::Status::OK();
    }
    const auto named = csv_codec_from_name(options.compression);
    if (!named) {
      return arrow::Status::Invalid("unknown CSV compression '",
                                    options.compression,
                                    "' (zstd, gzip, none)");
    }
    // as `table_to_csv`: one name in need of quotes quotes the header
    if (options.csv_quoting == TableCsvQuoting::arrow_default
        || std::ranges::any_of(schema->fields(),
                               [](const auto& f)
                               { return csv_cell_needs_quotes(f->name()); }))
    {
      quoting = CsvStreamQuoting::text;
    }
    csv = staged.stream.get();
    if (named->codec != arrow::Compression::UNCOMPRESSED) {
      ARROW_ASSIGN_OR_RAISE(
          codec,
          arrow::util::Codec::Create(
              named->codec,
              table_codec_level(named->codec, options.compression_level)));
      ARROW_ASSIGN_OR_RAISE(
          compressed,
          arrow::io::CompressedOutputStream::Make(codec.get(), staged.stream));
      csv = compressed.get();
    }
    ARROW_ASSIGN_OR_RAISE(const auto empty, arrow::Table::MakeEmpty(schema));
    return write_csv_stream(*empty, quoting, /*header=*/true, *csv);
  }

  [[nodiscard]] arrow::Status write(const arrow::Table& batch)
  {
    if (!batch.schema()->Equals(*schema, /*check_metadata=*/false)) {
      return arrow::Status::Invalid("the batch has another schema");
    }
    if (batch.num_rows() == 0) {
      return arrow::Status::OK();
    }
    return parquet ? parquet->WriteTable(batch, batch.num_rows())
                   : write_csv_stream(batch, quoting, /*header=*/false, *csv);
  }

  /// Close every layer (the file keeps its staging name).
  [[nodiscard]] arrow::Status finish()
  {
    if (parquet) {
      if (!options.footer_metadata.empty()) {
        std::vector<std::string> keys;
        std::vector<std::string> values;
        for (const auto& [k, v] : options.footer_metadata) {
          keys.push_back(k);
          values.push_back(v);
        }
        ARROW_RETURN_NOT_OK(parquet->AddKeyValueMetadata(
            arrow::KeyValueMetadata::Make(std::move(keys), std::move(values))));
      }
      ARROW_RETURN_NOT_OK(parquet->Close());
    } else if (compressed) {
      ARROW_RETURN_NOT_OK(compressed->Close());
    }
    return staged.stream->closed() ? arrow::Status::OK()
                                   : staged.stream->Close();
  }

  /// Drop the staging file; the layers go top first, each one once.
  void abandon() noexcept
  {
    if (!std::exchange(open, false)) {
      return;
    }
    csv = nullptr;
    if (compressed && !compressed->closed()) {
      std::ignore = compressed->Abort();
    }
    compressed.reset();
    parquet.reset();  // may write a footer: the file is deleted below
    abandon_staged_output(staged);
  }
};

#else  // GTOPT_USE_ARROW — native CSV (issue #1053)

namespace
{

/// The error text of a step, empty when it went well (`arrow::Status` as
/// far as the writer below uses it).
struct TableTextStatus
{
  std::string error {};

  [[nodiscard]] bool ok() const noexcept { return error.empty(); }
  [[nodiscard]] const std::string& ToString() const noexcept { return error; }
};

}  // namespace

struct TableStreamWriter::Impl
{
  std::shared_ptr<Schema> schema;
  TableWriteOptions options;
  StagedOutputStream staged;
  TableCsvCodec codec {TableCsvCodec::uncompressed};
  bool open {false};  ///< the staging file exists

  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl() { abandon(); }

  /// CSV only: `open` refuses Parquet.
  [[nodiscard]] TableTextStatus start(const std::shared_ptr<Schema>& of,
                                      const TableParquetLayout& /*layout*/)
  {
    schema = of;
    const auto named = csv_codec_from_name(options.compression);
    if (!named) {
      return {std::format("unknown CSV compression '{}' (zstd, gzip, none)",
                          options.compression)};
    }
    codec = named->codec;
    return put(render_csv_table(Table {schema, {}, 0}));
  }

  [[nodiscard]] TableTextStatus write(const Table& batch)
  {
    if (batch.schema()->fields() != schema->fields()) {
      return {"the batch has another schema"};
    }
    if (batch.num_rows() == 0) {
      return {};
    }
    return put(render_csv_rows(batch));
  }

  [[nodiscard]] TableTextStatus finish()
  {
    if (auto c = staged.stream->close(); !c) {
      return {std::move(c.error())};
    }
    return {};
  }

  void abandon() noexcept
  {
    if (std::exchange(open, false)) {
      abandon_staged_output(staged);
    }
  }

private:
  /// @p text as one member / frame of the file's codec.
  [[nodiscard]] TableTextStatus put(std::string text)
  {
    if (codec != TableCsvCodec::uncompressed) {
      auto packed = compress_table_csv(text, codec, options.compression_level);
      if (!packed) {
        return {std::move(packed.error())};
      }
      text = std::move(*packed);
    }
    if (auto w = staged.stream->write(text); !w) {
      return {std::move(w.error())};
    }
    return {};
  }
};

#endif  // GTOPT_USE_ARROW

TableStreamWriter::TableStreamWriter(std::unique_ptr<Impl> impl) noexcept
    : m_impl_(std::move(impl))
{
}
TableStreamWriter::TableStreamWriter(TableStreamWriter&&) noexcept = default;
TableStreamWriter& TableStreamWriter::operator=(TableStreamWriter&&) noexcept =
    default;
TableStreamWriter::~TableStreamWriter() = default;

std::expected<TableStreamWriter, std::string> TableStreamWriter::open(
    const std::filesystem::path& path,
    const std::shared_ptr<SchemaRef>& schema,
    const TableWriteOptions& options,
    const TableParquetLayout& layout) noexcept
{
  try {
#if !GTOPT_USE_ARROW
    if (options.format == TableFileFormat::parquet) {
      return std::unexpected(table_no_parquet(path));
    }
#endif
    auto impl = std::make_unique<Impl>();
    impl->options = options;
    auto staged = table_open_staged(path, options);
    if (!staged) {
      return std::unexpected(std::move(staged.error()));
    }
    impl->staged = std::move(*staged);
    impl->open = true;
    if (const auto st = impl->start(schema, layout); !st.ok()) {
      return std::unexpected("'" + path.string() + "': " + st.ToString());
    }
    return TableStreamWriter {std::move(impl)};
  } catch (const std::exception& e) {
    return std::unexpected("'" + path.string() + "': " + e.what());
  }
}

std::expected<void, std::string> TableStreamWriter::write(
    const TableRef& batch) noexcept
{
  auto& w = *m_impl_;
  const auto fail = [&](const std::string& why)
  {
    w.abandon();
    return std::unexpected("'" + w.staged.path + "': " + why);
  };
  try {
    if (!w.open) {
      return fail(table_stream_closed);
    }
    if (const auto st = w.write(batch); !st.ok()) {
      return fail(st.ToString());
    }
    return {};
  } catch (const std::exception& e) {
    return fail(e.what());
  }
}

std::expected<std::filesystem::path, std::string>
TableStreamWriter::commit() noexcept
{
  auto& w = *m_impl_;
  const auto fail = [&](const std::string& why)
  {
    w.abandon();
    return std::unexpected("'" + w.staged.path + "': " + why);
  };
  try {
    if (!w.open) {
      return fail(table_stream_closed);
    }
    if (const auto st = w.finish(); !st.ok()) {
      return fail(st.ToString());
    }
    const auto cls =
        w.options.critical ? fio::FileClass::critical : fio::FileClass::bulk;
    if (auto done = fio::commit_staged(w.staged, cls); !done) {
      return fail(done.error().message());
    }
    w.open = false;
    return std::filesystem::path {w.staged.path};
  } catch (const std::exception& e) {
    return fail(e.what());
  }
}

std::expected<std::filesystem::path, std::string> write_table_file(
    const TableRef& table,
    const std::filesystem::path& stem,
    const TableWriteOptions& options) noexcept
{
  try {
    if (options.format == TableFileFormat::parquet) {
#if GTOPT_USE_ARROW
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
#else
      return std::unexpected(table_no_parquet(stem));
#endif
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
