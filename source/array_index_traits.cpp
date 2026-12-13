/**
 * @file      array_index_traits.cpp
 * @brief     Input data access implementation
 * @date      Mon Mar 24 00:00:36 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements input data access using Arrow and Parquet
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/util/compression.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/compressed_text_file.hpp>
#include <gtopt/csv_dialect_sniff.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/input_options.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/path_sandbox_arrow.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>
#include <parquet/arrow/reader.h>

namespace gtopt
{

namespace
{

/// Closes an Arrow input at scope exit.  Arrow releases the OS file
/// handle only with the last reference, and a reader (or what it
/// returns) may hold one past the read; Windows cannot delete or rename a
/// file that still has an open handle.  Every read here therefore closes
/// its input as soon as it is done (Close is idempotent).
class ArrowInputCloser
{
public:
  explicit ArrowInputCloser(std::shared_ptr<arrow::io::FileInterface> file)
      : m_file_(std::move(file))
  {
  }
  ArrowInputCloser(const ArrowInputCloser&) = delete;
  ArrowInputCloser(ArrowInputCloser&&) = delete;
  ArrowInputCloser& operator=(const ArrowInputCloser&) = delete;
  ArrowInputCloser& operator=(ArrowInputCloser&&) = delete;
  ~ArrowInputCloser()
  {
    if (m_file_) {
      std::ignore = m_file_->Close();
    }
  }

private:
  std::shared_ptr<arrow::io::FileInterface> m_file_;
};

// Open a compressed file and return a decompressed InputStream.
[[nodiscard]] auto open_compressed_stream(const std::string& filename,
                                          arrow::Compression::type codec_type)
    -> arrow::Result<std::shared_ptr<arrow::io::InputStream>>
{
  ARROW_ASSIGN_OR_RAISE(const auto raw_file, sandbox_open_readable(filename));
  ARROW_ASSIGN_OR_RAISE(const auto codec,
                        arrow::util::Codec::Create(codec_type));
  return arrow::io::CompressedInputStream::Make(codec.get(), raw_file);
}

// Decompress a compressed file into a random-access buffer (needed for
// Parquet).
[[nodiscard]] auto decompress_to_buffer(
    const std::string& filename,
    arrow::Compression::type codec_type,
    std::optional<std::uint64_t> max_bytes = std::nullopt)
    -> arrow::Result<std::shared_ptr<arrow::io::RandomAccessFile>>
{
  ARROW_ASSIGN_OR_RAISE(const auto stream,
                        open_compressed_stream(filename, codec_type));
  const ArrowInputCloser close_stream {stream};

  // Read compressed stream in chunks into a buffer builder
  arrow::BufferBuilder builder;
  constexpr auto chunk_size = static_cast<int64_t>(1024 * 1024);  // 1 MB chunks
  while (true) {
    ARROW_ASSIGN_OR_RAISE(const auto chunk, stream->Read(chunk_size));
    if (chunk->size() == 0) {
      break;
    }
    if (max_bytes
        && std::cmp_greater(builder.length() + chunk->size(), *max_bytes))
    {
      return arrow::Status::CapacityError(
          std::format("{}: decompressed data exceeds "
                      "resource_limits.max_input_file_size ({} bytes)",
                      filename,
                      *max_bytes));
    }
    ARROW_RETURN_NOT_OK(builder.Append(chunk->data(), chunk->size()));
  }
  ARROW_ASSIGN_OR_RAISE(const auto buffer, builder.Finish());
  return std::make_shared<arrow::io::BufferReader>(buffer);
}

/// The codec of a `.gz` / `.zst` input variant, nullopt for a plain file.
[[nodiscard]] auto compression_of(const std::filesystem::path& path)
    -> std::optional<arrow::Compression::type>
{
  const auto ext = path.extension();
  if (ext == ".gz") {
    return arrow::Compression::GZIP;
  }
  if (ext == ".zst") {
    return arrow::Compression::ZSTD;
  }
  return std::nullopt;
}

/// The file try_read_table reads for @p fpath (first existing variant,
/// @p format first), for error messages; the stem when none exists.
[[nodiscard]] auto input_table_label(const std::filesystem::path& fpath,
                                     std::string_view format) -> std::string
{
  const bool parquet_first = format == "parquet";
  for (const auto* ext : {parquet_first ? ".parquet" : ".csv",
                          parquet_first ? ".csv" : ".parquet"})
  {
    if (const auto variants = existing_text_file_variants(fpath, ext);
        !variants.empty())
    {
      return variants.front().string();
    }
  }
  return fpath.string();
}

[[nodiscard]] auto has_null_cells(const arrow::Table& table) -> bool
{
  return std::ranges::any_of(table.columns(),
                             [](const auto& column)
                             { return column->null_count() > 0; });
}

}  // namespace

[[nodiscard]] auto csv_read_table(
    const std::filesystem::path& fpath,
    std::string_view record_role,
    std::optional<std::uint64_t> max_decompressed_bytes,
    const InputOptions& input_options) -> std::expected<ArrowTable, std::string>
{
  const auto record =
      [record_role](const std::string& file, std::string_view variant)
  {
    if (!record_role.empty()) {
      record_input_file(record_role, file, variant);
    }
  };
  // Confinement is checked on the stem so an escaping name fails loudly
  // instead of as "file not found" after trying every extension.
  if (auto ok = sandbox_check(fpath, SandboxAccess::read); !ok) {
    return std::unexpected(ok.error());
  }
  // Precedence `.csv`, `.csv.gz`, `.csv.zst` (csv_file_suffixes); a
  // stale twin is named in a warning instead of being silently ignored.
  // The first existing variant is THE file: when it cannot be read, that
  // is the error — a lower-precedence twin (likely stale) is never read
  // in its place.
  const auto variants = existing_csv_variants(fpath);
  if (variants.empty()) {
    return std::unexpected(
        std::format("none of {0}.csv, {0}.csv.gz or "
                    "{0}.csv.zst exists",
                    fpath.string()));
  }
  if (variants.size() > 1) {
    warn_shadowed_csv_variants(variants, variants.front());
  }
  const auto filename = variants.front().string();
  const auto codec = compression_of(variants.front());
  // `csv`, `csv.gz` or `csv.zst`: the run-manifest variant label.
  const auto variant = filename.substr(fpath.string().size() + 1);

  auto read_options = arrow::csv::ReadOptions::Defaults();
  read_options.autogenerate_column_names = false;

  auto parse_options = arrow::csv::ParseOptions::Defaults();

  auto convert_options = arrow::csv::ConvertOptions::Defaults();
  convert_options.column_types[std::string {Scenario::class_name}] =
      ArrowTraits<Uid>::type();
  convert_options.column_types[std::string {Stage::class_name}] =
      ArrowTraits<Uid>::type();
  convert_options.column_types[std::string {Block::class_name}] =
      ArrowTraits<Uid>::type();
  convert_options.include_missing_columns = true;

  const auto& io_context = arrow::io::default_io_context();

  // With a size limit a compressed CSV is expanded into a capped buffer
  // (a .csv.gz / .csv.zst bomb fails instead of exhausting memory);
  // without one it is streamed.
  const auto open_stream =
      [&] -> arrow::Result<std::shared_ptr<arrow::io::InputStream>>
  {
    if (!codec) {
      ARROW_ASSIGN_OR_RAISE(auto file, sandbox_open_readable(filename));
      return std::shared_ptr<arrow::io::InputStream>(std::move(file));
    }
    if (!max_decompressed_bytes) {
      return open_compressed_stream(filename, *codec);
    }
    ARROW_ASSIGN_OR_RAISE(
        auto buffer,
        decompress_to_buffer(filename, *codec, max_decompressed_bytes));
    return std::shared_ptr<arrow::io::InputStream>(std::move(buffer));
  };

  // The ``reject_non_numeric_columns`` guard fires AFTER a successful
  // Read — Arrow's CSV type-inference silently falls back to ``String``
  // on any non-numeric token (e.g. ``"1, foo, 3"``), so we surface that
  // as a hard failure instead of carrying a string column into the
  // numeric LP build.  Integer values (``"1, -5"``) are accepted: the
  // guard only rejects non-{integer, floating} columns.
  //
  // Before Arrow parses anything, the first bytes are sniffed for the
  // separator and decimal mark (`input_options.csv_delimiter` /
  // `csv_decimal`, default auto): a `;` file is read as the semicolon /
  // decimal-comma dialect with one warning; an undecidable separator, a
  // thousands separator or non-UTF-8 bytes are an error naming the file,
  // line and fix (csv_dialect_sniff.hpp).
  std::optional<std::string> sniff_error;
  const auto read_csv = [&] -> arrow::Result<ArrowTable>
  {
    constexpr int64_t sniff_bytes = int64_t {64} * 1024;
    ARROW_ASSIGN_OR_RAISE(auto raw, open_stream());
    const ArrowInputCloser close_raw {raw};
    ARROW_ASSIGN_OR_RAISE(
        auto stream,
        arrow::io::BufferedInputStream::Create(
            sniff_bytes, arrow::default_memory_pool(), std::move(raw)));
    ARROW_ASSIGN_OR_RAISE(const auto head, stream->Peek(sniff_bytes));
    const auto format =
        sniff_csv_format(head,
                         std::cmp_less(head.size(), sniff_bytes),
                         filename,
                         input_options.effective_csv_delimiter(),
                         input_options.effective_csv_decimal());
    if (!format) {
      sniff_error = format.error();
      return arrow::Status::Invalid(format.error());
    }
    parse_options.delimiter = format->delimiter;
    convert_options.decimal_point = format->decimal_point;
    ARROW_ASSIGN_OR_RAISE(const auto reader,
                          arrow::csv::TableReader::Make(io_context,
                                                        std::move(stream),
                                                        read_options,
                                                        parse_options,
                                                        convert_options));
    ARROW_ASSIGN_OR_RAISE(auto table, reader->Read());
    reject_non_numeric_columns(*table, filename);
    return table;
  };

  SPDLOG_DEBUG("csv_read_table: reading '{}'", filename);
  auto maybe_table = read_csv();
  if (!maybe_table.ok()) {
    if (sniff_error) {
      return std::unexpected(*sniff_error);
    }
    if (maybe_table.status().IsCapacityError()) {
      return std::unexpected(maybe_table.status().message());
    }
    return std::unexpected(std::format("Can't read CSV table from {}: {}",
                                       filename,
                                       maybe_table.status().message()));
  }
  SPDLOG_DEBUG("csv_read_table: successfully read '{}' ({} rows, {} cols)",
               filename,
               (*maybe_table)->num_rows(),
               (*maybe_table)->num_columns());
  record(filename, variant);
  return *maybe_table;
}

[[nodiscard]] auto parquet_read_table(
    const std::filesystem::path& fpath,
    std::string_view record_role,
    std::optional<std::uint64_t> max_decompressed_bytes)
    -> std::expected<ArrowTable, std::string>
{
  const auto record =
      [record_role](const std::string& file, std::string_view variant)
  {
    if (!record_role.empty()) {
      record_input_file(record_role, file, variant);
    }
  };
  // Confinement is checked on the stem so an escaping name fails loudly
  // instead of as "file not found" after trying every extension.
  if (auto ok = sandbox_check(fpath, SandboxAccess::read); !ok) {
    return std::unexpected(ok.error());
  }
  // Precedence `.parquet`, `.parquet.gz`, `.parquet.zst`.  The first
  // existing variant is THE file: when it cannot be read, that is the
  // error — a lower-precedence twin (likely stale) is never read in its
  // place.
  const auto variants = existing_text_file_variants(fpath, ".parquet");
  if (variants.empty()) {
    return std::unexpected(
        std::format("none of {0}.parquet, {0}.parquet.gz "
                    "or {0}.parquet.zst exists",
                    fpath.string()));
  }
  if (variants.size() > 1) {
    warn_shadowed_text_variants("Parquet", variants, variants.front());
  }
  const auto filename = variants.front().string();
  const auto codec = compression_of(variants.front());
  // `parquet`, `parquet.gz` or `parquet.zst`: the run-manifest label.
  const auto variant = filename.substr(fpath.string().size() + 1);

  auto* pool = arrow::default_memory_pool();

  const auto open_input =
      [&] -> arrow::Result<std::shared_ptr<arrow::io::RandomAccessFile>>
  {
    if (codec) {
      return decompress_to_buffer(filename, *codec, max_decompressed_bytes);
    }
    ARROW_ASSIGN_OR_RAISE(auto file, sandbox_open_readable(filename));
    return std::shared_ptr<arrow::io::RandomAccessFile>(std::move(file));
  };

  SPDLOG_DEBUG("parquet_read_table: reading '{}'", filename);
  auto maybe_input = open_input();
  if (!maybe_input.ok()) {
    if (maybe_input.status().IsCapacityError()) {
      return std::unexpected(maybe_input.status().message());
    }
    return std::unexpected(std::format("Arrow can't open file {}: {}",
                                       filename,
                                       maybe_input.status().ToString()));
  }

  const ArrowInputCloser close_input {*maybe_input};
  std::unique_ptr<parquet::arrow::FileReader> reader;
#if ARROW_VERSION_MAJOR >= 19
  auto&& ofile = parquet::arrow::OpenFile(*maybe_input, pool);
  if (!ofile.ok()) {
    return std::unexpected(std::format("Arrow can't read Parquet file {}: {}",
                                       filename,
                                       ofile.status().ToString()));
  }
  reader = std::move(ofile).ValueUnsafe();
#else
  if (auto st = parquet::arrow::OpenFile(*maybe_input, pool, &reader); !st.ok())
  {
    return std::unexpected(std::format(
        "Arrow can't read Parquet file {}: {}", filename, st.ToString()));
  }
#endif
  auto otable = reader->ReadTable();
  if (!otable.ok()) {
    return std::unexpected(std::format("Can't read Parquet table from {}: {}",
                                       filename,
                                       otable.status().ToString()));
  }
  ArrowTable table = std::move(otable).ValueUnsafe();
  SPDLOG_DEBUG("parquet_read_table: successfully read '{}' ({} rows, {} cols)",
               filename,
               table->num_rows(),
               table->num_columns());
  reject_nan_in_float_columns(*table, filename);
  record(filename, variant);
  return table;
}

std::optional<std::string> unsafe_table_ref(std::string_view cname,
                                            std::string_view fname)
{
  const auto pos = fname.find('@');
  const auto cls = pos == std::string_view::npos ? cname : fname.substr(0, pos);
  const auto fld =
      pos == std::string_view::npos ? fname : fname.substr(pos + 1);
  if (auto why = unsafe_relative_path(cls)) {
    return std::format("class directory '{}' {}", cls, *why);
  }
  if (auto why = unsafe_relative_path(fld)) {
    return std::format("table name '{}' {}", fld, *why);
  }
  return std::nullopt;
}

[[nodiscard]] std::filesystem::path build_table_path(std::string_view input_dir,
                                                     std::string_view cname,
                                                     std::string_view fname)
{
  // Both parts come from user JSON (`"<Class>@<field>"`): an absolute or
  // `..` part would read a table outside the input directory.
  if (auto why = unsafe_table_ref(cname, fname)) {
    throw std::runtime_error(std::format(
        "input table reference '{}' (class '{}'): {}; it must stay inside "
        "the input directory",
        fname,
        cname,
        *why));
  }
  auto fpath = std::filesystem::path(input_dir);

  if (const auto pos = fname.find('@'); pos != std::string_view::npos) {
    fpath /= fname.substr(0, pos);  // override class directory
    fpath /= fname.substr(pos + 1);  // field name
  } else {
    fpath /= cname;
    fpath /= fname;
  }

  return fpath;
}

[[nodiscard]] auto try_read_table(
    const std::filesystem::path& fpath,
    std::string_view format,
    std::optional<std::uint64_t> max_decompressed_bytes,
    const InputOptions& input_options) -> std::expected<ArrowTable, std::string>
{
  const bool parquet_first = format == "parquet";
  const bool has_parquet =
      !existing_text_file_variants(fpath, ".parquet").empty();
  const bool has_csv = !existing_csv_variants(fpath).empty();
  const auto read_parquet = [&]
  {
    return parquet_read_table(
        fpath, manifest_role::input_table, max_decompressed_bytes);
  };
  const auto read_csv = [&]
  {
    return csv_read_table(fpath,
                          manifest_role::input_table,
                          max_decompressed_bytes,
                          input_options);
  };

  // The format of `input_format` is read when the table exists in it; the
  // other format is only a fallback for a table that has no file in the
  // preferred one.  A file that exists but cannot be read is the error:
  // the other format's twin (likely stale) is never read in its place.
  if (has_parquet && has_csv) {
    SPDLOG_WARN(
        "input table '{}' exists as both Parquet and CSV: reading the {} "
        "file (input_format), ignoring the other; remove the stale one",
        fpath.string(),
        parquet_first ? "Parquet" : "CSV");
  }
  if (parquet_first ? has_parquet : has_csv) {
    return parquet_first ? read_parquet() : read_csv();
  }
  if (parquet_first ? has_csv : has_parquet) {
    SPDLOG_DEBUG("try_read_table: no {} file for '{}', reading the {} one",
                 parquet_first ? "Parquet" : "CSV",
                 fpath.string(),
                 parquet_first ? "CSV" : "Parquet");
    return parquet_first ? read_csv() : read_parquet();
  }
  return std::unexpected(std::format(
      "no input file: none of {0}.parquet, {0}.parquet.gz, {0}.parquet.zst, "
      "{0}.csv, {0}.csv.gz or {0}.csv.zst exists",
      fpath.string()));
}

namespace
{

// Assemble the wide table from pre-extracted long columns.  `CType` is the
// value C++ type (double or int32_t).  Index columns (≤ 3: a subset of
// scenario/stage/block) are packed into a fixed-size key so the pivot does
// no per-row heap allocation.
template<typename CType>
[[nodiscard]] auto assemble_wide(
    int64_t n_rows,
    const std::vector<std::string>& idx_names,
    const std::vector<std::shared_ptr<arrow::Int32Array>>& idx_arrs,
    const std::shared_ptr<arrow::Int32Array>& uid_arr,
    const std::vector<CType>& vals) -> ArrowTable
{
  const auto n_idx = idx_names.size();
  using key_t = std::array<int32_t, 3>;  // index cols ⊆ {scenario,stage,block}

  const auto row_key = [&](int64_t r) -> key_t
  {
    key_t key {};
    for (std::size_t j = 0; j < n_idx; ++j) {
      key.at(j) = idx_arrs[j]->IsNull(r) ? 0 : idx_arrs[j]->Value(r);
    }
    return key;
  };

  std::map<key_t, int64_t> key_row;
  std::vector<std::vector<int32_t>> idx_out(n_idx);
  std::map<int32_t, std::size_t> uid_col;
  std::vector<int32_t> uid_order;

  // Pass 1 — discover distinct keys (→ wide rows) and distinct uids (→ cols).
  for (int64_t r = 0; r < n_rows; ++r) {
    const auto [it, inserted] =
        key_row.try_emplace(row_key(r), static_cast<int64_t>(key_row.size()));
    if (inserted) {
      const auto key = it->first;
      for (std::size_t j = 0; j < n_idx; ++j) {
        idx_out[j].push_back(key.at(j));
      }
    }
    const int32_t u = uid_arr->IsNull(r) ? 0 : uid_arr->Value(r);
    if (uid_col.try_emplace(u, uid_order.size()).second) {
      uid_order.push_back(u);
    }
  }

  const auto n_keys = static_cast<int64_t>(key_row.size());
  std::vector<std::vector<CType>> val_out(
      uid_order.size(), std::vector<CType>(n_keys, CType {0}));

  // Pass 2 — scatter values into the (uid-col, key-row) grid.
  for (int64_t r = 0; r < n_rows; ++r) {
    const int64_t row = key_row.at(row_key(r));
    const int32_t u = uid_arr->IsNull(r) ? 0 : uid_arr->Value(r);
    val_out[uid_col.at(u)][static_cast<std::size_t>(row)] = vals[r];
  }

  std::vector<ArrowField> fields;
  std::vector<ArrowArray> arrays;
  fields.reserve(n_idx + uid_order.size());
  arrays.reserve(n_idx + uid_order.size());

  const auto finish = [](auto& builder) -> ArrowArray
  {
    ArrowArray out;
    if (!builder.Finish(&out).ok()) {
      throw std::runtime_error("pivot_long_to_wide: array build failed");
    }
    return out;
  };

  for (std::size_t j = 0; j < n_idx; ++j) {
    arrow::Int32Builder builder;
    if (!builder.AppendValues(idx_out[j]).ok()) {
      throw std::runtime_error("pivot_long_to_wide: index build failed");
    }
    fields.push_back(arrow::field(idx_names[j], arrow::int32()));
    arrays.push_back(finish(builder));
  }
  for (std::size_t c = 0; c < uid_order.size(); ++c) {
    typename arrow::CTypeTraits<CType>::BuilderType builder;
    if (!builder.AppendValues(val_out[c]).ok()) {
      throw std::runtime_error("pivot_long_to_wide: value build failed");
    }
    fields.push_back(arrow::field("uid:" + std::to_string(uid_order[c]),
                                  arrow::CTypeTraits<CType>::type_singleton()));
    arrays.push_back(finish(builder));
  }

  return arrow::Table::Make(arrow::schema(std::move(fields)), arrays);
}

}  // namespace

[[nodiscard]] auto is_long_layout(const ArrowTable& table) -> bool
{
  return table && table->GetColumnByName("uid") != nullptr
      && table->GetColumnByName("value") != nullptr;
}

[[nodiscard]] auto pivot_long_to_wide(const ArrowTable& table_in) -> ArrowTable
{
  // Collapse chunks so every column has a single contiguous chunk.
  ArrowTable table = table_in;
  if (auto combined = table_in->CombineChunks(); combined.ok()) {
    table = *combined;
  } else {
    // Without one chunk per column, chunk(0) is shorter than num_rows and
    // the row loops below would read past it.
    throw std::runtime_error(
        std::format("pivot_long_to_wide: cannot combine chunks: {}",
                    combined.status().ToString()));
  }

  const int64_t n_rows = table->num_rows();
  // An empty long file is degenerate; hand it back untouched and let the
  // wide path raise its usual "can't find element" diagnostic.
  if (n_rows == 0) {
    return table_in;
  }

  const auto first_chunk = [n_rows](const ArrowChunkedArray& col)
  {
    return col->num_chunks() == 1 && col->chunk(0)->length() == n_rows
        ? col->chunk(0)
        : nullptr;
  };

  const auto uid_arr =
      as_int32_array(first_chunk(table->GetColumnByName("uid")));
  if (!uid_arr) {
    throw std::runtime_error("pivot_long_to_wide: 'uid' column is not integer");
  }

  std::vector<std::string> idx_names;
  std::vector<std::shared_ptr<arrow::Int32Array>> idx_arrs;
  for (int c = 0; c < table->num_columns(); ++c) {
    const auto& name = table->schema()->field(c)->name();
    if (name == "uid" || name == "value") {
      continue;
    }
    auto arr = as_int32_array(first_chunk(table->column(c)));
    if (!arr) {
      throw std::runtime_error(std::format(
          "pivot_long_to_wide: index column '{}' is not integer", name));
    }
    idx_names.push_back(name);
    idx_arrs.push_back(std::move(arr));
  }

  const auto value_col = table->GetColumnByName("value");
  const auto value_chunk = first_chunk(value_col);
  const auto vtid = value_col->type()->id();

  if (is_compatible_double_type(vtid)) {
    const auto va = cast_to_double_array(value_chunk);
    if (!va) {
      throw std::runtime_error("pivot_long_to_wide: 'value' column is empty");
    }
    std::vector<double> vals(static_cast<std::size_t>(n_rows));
    for (int64_t r = 0; r < n_rows; ++r) {
      vals[static_cast<std::size_t>(r)] = va->IsNull(r) ? 0.0 : va->Value(r);
    }
    return assemble_wide<double>(n_rows, idx_names, idx_arrs, uid_arr, vals);
  }

  if (const auto va = as_int32_array(value_chunk)) {
    std::vector<int32_t> vals(static_cast<std::size_t>(n_rows));
    for (int64_t r = 0; r < n_rows; ++r) {
      vals[static_cast<std::size_t>(r)] = va->IsNull(r) ? 0 : va->Value(r);
    }
    return assemble_wide<int32_t>(n_rows, idx_names, idx_arrs, uid_arr, vals);
  }

  throw std::runtime_error(std::format(
      "pivot_long_to_wide: 'value' column has unsupported type '{}'",
      value_col->type()->ToString()));
}

[[nodiscard]] ArrowTable ArrayIndexBase::read_arrow_table(
    const SystemContext& sc, std::string_view cname, std::string_view fname)
{
  const auto fpath =
      build_table_path(sc.options().input_directory(), cname, fname);

  SPDLOG_DEBUG("Reading input table: class='{}' field='{}' path='{}'",
               cname,
               fname,
               fpath.string());

  // Opt-in size limit (options.resource_limits.max_input_file_size): reject
  // an oversized candidate before any reader touches it, whichever format
  // would have been tried first.
  if (const auto max_bytes =
          sc.options().resource_limits().effective_max_input_file_size())
  {
    for (const auto* ext : {".parquet",
                            ".parquet.gz",
                            ".parquet.zst",
                            ".csv",
                            ".csv.gz",
                            ".csv.zst"})
    {
      if (auto err = check_input_file_size(fpath.string() + ext, max_bytes)) {
        const auto msg =
            std::format("Can't read table for class '{}' field '{}': {}",
                        cname,
                        fname,
                        *err);
        SPDLOG_CRITICAL(msg);
        throw std::runtime_error(msg);
      }
    }
  }

  const auto result = try_read_table(
      fpath,
      sc.options().input_format(),
      sc.options().resource_limits().effective_max_input_file_size(),
      sc.options().input_options());
  if (!result) {
    const auto msg =
        std::format("Can't read table for class '{}' field '{}': {}",
                    cname,
                    fname,
                    result.error());
    SPDLOG_CRITICAL(msg);
    throw std::runtime_error(msg);
  }

  SPDLOG_DEBUG("Loaded table for class='{}' field='{}': {} rows, {} columns",
               cname,
               fname,
               (*result)->num_rows(),
               (*result)->num_columns());

  // A null cell (empty CSV field, `NA` / `NaN`, Parquet null) has no
  // value; the schedule readers would see 0 or whatever the null slot
  // holds.  Strict by default (`input_options.null_cells`).
  if (sc.options().input_options().effective_null_cells()
          == NullCellPolicy::error
      && has_null_cells(**result))
  {
    try {
      reject_null_cells(**result,
                        input_table_label(fpath, sc.options().input_format()));
    } catch (const std::runtime_error& e) {
      SPDLOG_CRITICAL(e.what());
      throw;
    }
  }

  // Every integer column of any width (pandas and Arrow CSV default to
  // int64) becomes int32 here, once, range-checked: the readers below
  // only ever see int32.  Otherwise the table is returned unchanged:
  // get_arrow_index owns the long/wide decision (long input is indexed
  // directly, and only pivoted to wide as a fallback for arities without
  // a long-direct index builder).
  return normalize_integer_columns_to_int32(*result,
                                            std::format("{}/{}", cname, fname));
}

namespace
{

// int32 value column → double (input tables are normalised to int32 at
// read time, so no other integer width reaches this point).
[[nodiscard]] auto int_to_double_array(const ArrowArray& a)
    -> std::shared_ptr<arrow::DoubleArray>
{
  const auto ints = as_int32_array(a);
  if (!ints) {
    return nullptr;
  }
  arrow::DoubleBuilder builder;
  if (!builder.Reserve(ints->length()).ok()) {
    return nullptr;
  }
  for (int64_t i = 0; i < ints->length(); ++i) {
    if (ints->IsNull(i)) {
      builder.UnsafeAppendNull();
    } else {
      builder.UnsafeAppend(static_cast<double>(ints->Value(i)));
    }
  }
  std::shared_ptr<arrow::Array> out;
  if (!builder.Finish(&out).ok()) {
    return nullptr;
  }
  return std::static_pointer_cast<arrow::DoubleArray>(out);
}

[[noreturn]] void throw_value_column_error(std::string_view cname,
                                           std::string_view fname,
                                           std::string_view detail)
{
  const auto msg = std::format(
      "Input table '{}/{}': 'value' column {}", cname, fname, detail);
  SPDLOG_CRITICAL(msg);
  throw std::runtime_error(msg);
}

/// Whole-number double → int32, or a clear error naming the file and row.
[[nodiscard]] auto real_to_int32_array(const arrow::DoubleArray& dbl,
                                       int64_t row_base,
                                       std::string_view cname,
                                       std::string_view fname)
    -> std::shared_ptr<arrow::Int32Array>
{
  arrow::Int32Builder builder;
  if (!builder.Reserve(dbl.length()).ok()) {
    return nullptr;
  }
  for (int64_t i = 0; i < dbl.length(); ++i) {
    if (dbl.IsNull(i)) {
      builder.UnsafeAppendNull();
      continue;
    }
    const double v = dbl.Value(i);
    const auto iv = checked_integral<std::int32_t>(v);
    if (!iv) {
      throw_value_column_error(
          cname,
          fname,
          std::format("holds {} at row {}, but this field is an integer "
                      "schedule (e.g. `active`: 0/1) and needs whole numbers "
                      "in the int32 range",
                      v,
                      row_base + i));
    }
    builder.UnsafeAppend(*iv);
  }
  std::shared_ptr<arrow::Array> out;
  if (!builder.Finish(&out).ok()) {
    return nullptr;
  }
  return std::static_pointer_cast<arrow::Int32Array>(out);
}

}  // namespace

void check_long_table_holes(const arrow::Table& table,
                            MissingRowsPolicy policy,
                            std::string_view cname,
                            std::string_view fname)
{
  if (policy == MissingRowsPolicy::zero || table.num_rows() == 0) {
    return;
  }
  // Index columns: every column but `uid` / `value` (int32 once read).
  std::vector<std::shared_ptr<arrow::Int32Array>> idx;
  for (int c = 0; c < table.num_columns(); ++c) {
    const auto& col_name = table.schema()->field(c)->name();
    if (col_name == "uid" || col_name == "value") {
      continue;
    }
    if (table.column(c)->num_chunks() != 1 || idx.size() == 3) {
      return;  // not a single-chunk (scenario, stage, block) table
    }
    auto arr = as_int32_array(table.column(c)->chunk(0));
    if (!arr) {
      return;
    }
    idx.push_back(std::move(arr));
  }
  const auto uid_col = table.GetColumnByName("uid");
  if (idx.empty() || !uid_col || uid_col->num_chunks() != 1) {
    return;
  }
  const auto uids = as_int32_array(uid_col->chunk(0));
  if (!uids) {
    return;
  }

  std::set<std::array<std::int32_t, 3>> keys;
  std::map<std::int32_t, std::size_t> rows_per_uid;
  for (int64_t r = 0; r < table.num_rows(); ++r) {
    std::array<std::int32_t, 3> key {};
    for (std::size_t j = 0; j < idx.size(); ++j) {
      key.at(j) = idx[j]->Value(r);
    }
    keys.insert(key);
    ++rows_per_uid[uids->Value(r)];
  }

  std::size_t holed = 0;
  std::int32_t example_uid = 0;
  std::size_t example_rows = 0;
  for (const auto& [uid, rows] : rows_per_uid) {
    if (rows >= keys.size()) {
      continue;
    }
    if (holed++ == 0) {
      example_uid = uid;
      example_rows = rows;
    }
  }
  if (holed == 0) {
    return;
  }
  const auto msg = std::format(
      "Input table '{}/{}': {} of {} element(s) have fewer rows than the "
      "file's {} index keys (e.g. uid {}: {} of {}).  Their absent cells "
      "read as 0 (the long format drops exact zeros).  Write the missing "
      "rows; input_options.missing_rows = \"zero\" accepts the holes "
      "silently, \"error\" rejects them",
      cname,
      fname,
      holed,
      rows_per_uid.size(),
      keys.size(),
      example_uid,
      example_rows,
      keys.size());
  if (policy == MissingRowsPolicy::error) {
    SPDLOG_CRITICAL(msg);
    throw std::runtime_error(msg);
  }
  SPDLOG_WARN(msg);
}

namespace
{
/// `ArrayIndexBase::long_table_loads()` (test hook).
[[nodiscard]] auto long_table_load_counter() noexcept
    -> std::atomic<std::uint64_t>&
{
  static std::atomic<std::uint64_t> counter {0};
  return counter;
}
}  // namespace

void ArrayIndexBase::throw_missing_long_uid(std::string_view name,
                                            Uid uid,
                                            std::string_view fname)
{
  const auto msg = std::format(
      "Can't find element '{}:{}' in long input table '{}'", name, uid, fname);
  SPDLOG_CRITICAL(msg);
  throw std::runtime_error(msg);
}

auto ArrayIndexBase::long_index_build(const SystemContext& sc) -> LongIndexBuild
{
  return sc.options().input_options().effective_long_index_build();
}

auto ArrayIndexBase::long_table_loads() noexcept -> std::uint64_t
{
  return long_table_load_counter().load(std::memory_order_relaxed);
}

auto ArrayIndexBase::load_long_table(const SystemContext& sc,
                                     std::string_view cname,
                                     std::string_view fname,
                                     std::string_view name) -> ArrowTable
{
  long_table_load_counter().fetch_add(1, std::memory_order_relaxed);
  auto loaded = read_arrow_table(sc, cname, fname);

  if (!is_long_layout(loaded)) [[unlikely]] {
    const auto msg = std::format(
        "Input table '{}/{}' is not in long layout (it has no `uid` + "
        "`value` columns).  Wide-format input is no longer supported — "
        "convert the file to long layout (rows of scenario, stage, block, "
        "uid, value) before running, e.g. with the gtopt Python tooling.",
        cname,
        fname);
    SPDLOG_CRITICAL(msg);
    throw std::runtime_error(msg);
  }

  // Collapse to a single chunk so the per-uid row indices built by the
  // caller address `value_col->chunk(0)` directly.
  if (auto combined = loaded->CombineChunks(); combined.ok()) {
    loaded = *combined;
  }
  if (!loaded) [[unlikely]] {
    const auto msg =
        std::format("Can't read long table for '{}:{}'", fname, name);
    SPDLOG_CRITICAL(msg);
    throw std::runtime_error(msg);
  }
  check_long_table_holes(*loaded,
                         sc.options().input_options().effective_missing_rows(),
                         cname,
                         fname);
  return loaded;
}

auto ArrayIndexBase::long_value_column(const ArrowTable& table,
                                       ValueKind kind,
                                       std::string_view cname,
                                       std::string_view fname)
    -> ArrowChunkedArray
{
  const auto value_col = table->GetColumnByName("value");
  if (!value_col) [[unlikely]] {
    const auto msg = std::format(
        "Long input table for '{}/{}' has no 'value' column", cname, fname);
    SPDLOG_CRITICAL(msg);
    throw std::runtime_error(msg);
  }
  return coerce_value_column(value_col, kind, cname, fname);
}

auto ArrayIndexBase::coerce_value_column(const ArrowChunkedArray& col,
                                         ValueKind kind,
                                         std::string_view cname,
                                         std::string_view fname)
    -> ArrowChunkedArray
{
  if (!col || kind == ValueKind::other) {
    return col;
  }
  const auto& type = col->type();
  const auto tid = type->id();
  if ((kind == ValueKind::integer && tid == arrow::Type::INT32)
      || (kind == ValueKind::real && tid == arrow::Type::DOUBLE))
  {
    return col;
  }

  const auto* const kind_name =
      kind == ValueKind::integer ? "an integer" : "a real";
  const auto unsupported = [&]
  {
    throw_value_column_error(
        cname,
        fname,
        std::format("has type '{}', which cannot be read as {} schedule",
                    type->ToString(),
                    kind_name));
  };

  arrow::ArrayVector out;
  out.reserve(static_cast<std::size_t>(col->num_chunks()));
  int64_t row_base = 0;
  for (const auto& chunk : col->chunks()) {
    ArrowArray converted;
    if (kind == ValueKind::integer) {
      if (is_compatible_double_type(tid)) {
        if (const auto dbl = cast_to_double_array(chunk)) {
          converted = real_to_int32_array(*dbl, row_base, cname, fname);
        }
      } else {
        converted = as_int32_array(chunk);
      }
    } else if (tid == arrow::Type::FLOAT) {
      converted = cast_to_double_array(chunk);
    } else {
      converted = int_to_double_array(chunk);
    }
    if (!converted) {
      unsupported();
    }
    row_base += chunk->length();
    out.push_back(std::move(converted));
  }
  return std::make_shared<arrow::ChunkedArray>(
      std::move(out),
      kind == ValueKind::integer ? arrow::int32() : arrow::float64());
}

}  // namespace gtopt
