// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      lp_name_spill.cpp
 * @brief     Async, Parquet-backed LP col/row label-metadata store (see
 * header).
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Persistence reuses gtopt's existing Apache Arrow / Parquet stack: each cell's
 * label metadata is written as a long-format table
 * (`kind: int8`, `class_ptr: int64`, `class_len: uint8`, `name_ptr: int64`,
 * `name_len: uint8`, `uid: int32`,
 * `context: fixed_size_binary(sizeof(LpContext))`) via
 * `parquet::arrow::WriteTable`, and read back with the canonical
 * `parquet_read_table` helper.  The name string_views are stored as raw
 * `(pointer, length)` because they point at static `constexpr` name constants
 * (see header) and the file is read within the same running process.  No
 * bespoke byte serialisation.
 */
#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/io/api.h>
#endif
#include <gtopt/array_index_traits.hpp>  // parquet_read_table / csv_read_table
#include <gtopt/file_io.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>  // LpContext
#include <gtopt/lp_name_spill.hpp>
#if GTOPT_USE_ARROW
#  include <gtopt/path_sandbox_arrow.hpp>
#  include <parquet/arrow/writer.h>
#else
#  include <gtopt/csv_table_writer.hpp>  // read_csv_table_file
#endif
#include <gtopt/table_file_writer.hpp>

namespace gtopt
{

namespace
{

/// Width of the opaque `context` blob column: the trivially-copyable
/// `LpContext` variant is memcpy'd in/out wholesale (mirrors the byte codec in
/// `linear_interface_labels_codec.cpp`).
constexpr int kContextWidth = static_cast<int>(sizeof(LpContext));

#if GTOPT_USE_ARROW
void check_status(const arrow::Status& status, const char* what)
{
  if (!status.ok()) {
    throw std::runtime_error(std::string(what) + ": " + status.ToString());
  }
}
#endif

/// `memcpy` through `void*` params so the (trivially-copyable but
/// non-trivially-assignable) `LpContext` variant does not trip
/// `-Wclass-memaccess` — same technique as `linear_interface_labels_codec.cpp`.
void copy_bytes(void* dst, const void* src, std::size_t n) noexcept
{
  std::memcpy(dst, src, n);
}

/// Encode a (static) name string_view as an integer.  The pointer is
/// bit-cast to `intptr_t` (always pointer-sized, so it also compiles on
/// 32-bit platforms where a pointer is narrower than int64_t) and then
/// widened; the round-trip is in-memory only.
[[nodiscard]] std::int64_t ptr_of(std::string_view sv) noexcept
{
  return static_cast<std::int64_t>(std::bit_cast<std::intptr_t>(sv.data()));
}

/// Inverse of `ptr_of`: rebuild the string_view from `(ptr, len)`.  A zero
/// length yields an empty view without dereferencing the (possibly null)
/// pointer.
[[nodiscard]] std::string_view view_of(std::int64_t ptr,
                                       std::size_t len) noexcept
{
  if (len == 0) {
    return {};
  }
  return {std::bit_cast<const char*>(static_cast<std::intptr_t>(ptr)), len};
}

/// Name lengths are stored in a single byte: every class / variable /
/// constraint name is a short static `constexpr` identifier, far under 256
/// bytes.  Guard against the (unexpected) overflow rather than truncate
/// silently — the worker catches the throw and skips that cell's spill.
[[nodiscard]] std::uint8_t encode_len(std::string_view sv)
{
  if (sv.size() > 0xFFU) {
    throw std::runtime_error("lp_name_spill: name exceeds 255 bytes: "
                             + std::string(sv.substr(0, 64)));
  }
  return static_cast<std::uint8_t>(sv.size());
}

/// Build the long-format Arrow table for one cell's label metadata.
#if GTOPT_USE_ARROW
[[nodiscard]] std::shared_ptr<arrow::Table> meta_to_table(
    const LpLabelMeta& meta)
{
  arrow::Int8Builder kind_builder;
  arrow::Int64Builder class_ptr_builder;
  arrow::UInt8Builder class_len_builder;
  arrow::Int64Builder name_ptr_builder;
  arrow::UInt8Builder name_len_builder;
  arrow::Int32Builder uid_builder;
  arrow::FixedSizeBinaryBuilder ctx_builder(
      arrow::fixed_size_binary(kContextWidth));

  const auto append = [&](std::int8_t kind,
                          std::string_view class_name,
                          std::string_view name,
                          std::int32_t uid,
                          const LpContext& context)
  {
    check_status(kind_builder.Append(kind), "kind append");
    check_status(class_ptr_builder.Append(ptr_of(class_name)), "class_ptr");
    check_status(class_len_builder.Append(encode_len(class_name)), "class_len");
    check_status(name_ptr_builder.Append(ptr_of(name)), "name_ptr");
    check_status(name_len_builder.Append(encode_len(name)), "name_len");
    check_status(uid_builder.Append(uid), "uid append");
    // memcpy the variant into a fixed-width byte buffer (no reinterpret_cast).
    std::array<char, kContextWidth> ctx_bytes {};
    copy_bytes(ctx_bytes.data(), &context, sizeof(context));
    check_status(
        ctx_builder.Append(std::string_view(ctx_bytes.data(), kContextWidth)),
        "context append");
  };

  for (const auto& c : meta.col_labels) {  // kind 0 = column
    append(0, c.class_name, c.variable_name, c.variable_uid, c.context);
  }
  for (const auto& r : meta.row_labels) {  // kind 1 = row
    append(1, r.class_name, r.constraint_name, r.variable_uid, r.context);
  }

  std::shared_ptr<arrow::Array> kind_array;
  std::shared_ptr<arrow::Array> class_ptr_array;
  std::shared_ptr<arrow::Array> class_len_array;
  std::shared_ptr<arrow::Array> name_ptr_array;
  std::shared_ptr<arrow::Array> name_len_array;
  std::shared_ptr<arrow::Array> uid_array;
  std::shared_ptr<arrow::Array> ctx_array;
  check_status(kind_builder.Finish(&kind_array), "kind finish");
  check_status(class_ptr_builder.Finish(&class_ptr_array), "class_ptr finish");
  check_status(class_len_builder.Finish(&class_len_array), "class_len finish");
  check_status(name_ptr_builder.Finish(&name_ptr_array), "name_ptr finish");
  check_status(name_len_builder.Finish(&name_len_array), "name_len finish");
  check_status(uid_builder.Finish(&uid_array), "uid finish");
  check_status(ctx_builder.Finish(&ctx_array), "context finish");

  const auto schema = arrow::schema({
      arrow::field("kind", arrow::int8()),
      arrow::field("class_ptr", arrow::int64()),
      arrow::field("class_len", arrow::uint8()),
      arrow::field("name_ptr", arrow::int64()),
      arrow::field("name_len", arrow::uint8()),
      arrow::field("uid", arrow::int32()),
      arrow::field("context", arrow::fixed_size_binary(kContextWidth)),
  });
  return arrow::Table::Make(schema,
                            {
                                kind_array,
                                class_ptr_array,
                                class_len_array,
                                name_ptr_array,
                                name_len_array,
                                uid_array,
                                ctx_array,
                            });
}
#else
// The no-Arrow spill table (issue #1053): the same logical columns; the
// fixed-width `context` byte block is hex text (raw bytes hold line ends
// and quotes, which a CSV cell does not carry), lengths are int32.

[[nodiscard]] std::string context_to_hex(const LpContext& context)
{
  constexpr std::string_view digits = "0123456789abcdef";
  std::array<unsigned char, kContextWidth> bytes {};
  copy_bytes(bytes.data(), &context, sizeof(context));
  std::string out;
  out.reserve(2 * bytes.size());
  for (const auto b : bytes) {
    out.push_back(digits[b >> 4U]);
    out.push_back(digits[b & 0x0FU]);
  }
  return out;
}

[[nodiscard]] LpContext context_from_hex(std::string_view hex)
{
  std::array<unsigned char, kContextWidth> bytes {};
  if (hex.size() != 2 * bytes.size()) {
    throw std::runtime_error("lp_name_spill: bad context width");
  }
  for (auto& b : bytes) {
    const auto pair = hex.substr(0, 2);
    const auto res =
        std::from_chars(pair.data(), pair.data() + pair.size(), b, 16);
    if (res.ec != std::errc {} || res.ptr != pair.data() + pair.size()) {
      throw std::runtime_error("lp_name_spill: bad context text");
    }
    hex.remove_prefix(2);
  }
  LpContext context {};
  copy_bytes(&context, bytes.data(), sizeof(context));
  return context;
}

[[nodiscard]] ArrowTable meta_to_table(const LpLabelMeta& meta)
{
  Int32Builder kind_builder;
  Int64Builder class_ptr_builder;
  Int32Builder class_len_builder;
  Int64Builder name_ptr_builder;
  Int32Builder name_len_builder;
  Int32Builder uid_builder;
  StringBuilder ctx_builder;

  const auto append = [&](std::int32_t kind,
                          std::string_view class_name,
                          std::string_view name,
                          std::int32_t uid,
                          const LpContext& context)
  {
    kind_builder.append(kind);
    class_ptr_builder.append(ptr_of(class_name));
    class_len_builder.append(encode_len(class_name));
    name_ptr_builder.append(ptr_of(name));
    name_len_builder.append(encode_len(name));
    uid_builder.append(uid);
    ctx_builder.append(context_to_hex(context));
  };

  for (const auto& c : meta.col_labels) {  // kind 0 = column
    append(0, c.class_name, c.variable_name, c.variable_uid, c.context);
  }
  for (const auto& r : meta.row_labels) {  // kind 1 = row
    append(1, r.class_name, r.constraint_name, r.variable_uid, r.context);
  }

  return make_table({{.name = "kind", .type = ColumnType::int32},
                     {.name = "class_ptr", .type = ColumnType::int64},
                     {.name = "class_len", .type = ColumnType::int32},
                     {.name = "name_ptr", .type = ColumnType::int64},
                     {.name = "name_len", .type = ColumnType::int32},
                     {.name = "uid", .type = ColumnType::int32},
                     {.name = "context", .type = ColumnType::string}},
                    {kind_builder.finish(),
                     class_ptr_builder.finish(),
                     class_len_builder.finish(),
                     name_ptr_builder.finish(),
                     name_len_builder.finish(),
                     uid_builder.finish(),
                     ctx_builder.finish()});
}
#endif

/// Write `table` to a Parquet file at `path`, tuned for fast read/write of a
/// throwaway temp file (same recipe as the SDDP cut writer):
///   * per-column min/max statistics disabled — never read back here;
///   * page index disabled — trims the footer;
///   * Arrow schema metadata NOT stored — the native types round-trip;
///   * zstd codec — the decomposed pointer / context columns are highly
///     redundant (few distinct class pointers), so a fast codec shrinks the
///     spilled bytes for free.
#if GTOPT_USE_ARROW
void spill_write_table(const std::filesystem::path& path,
                       const std::shared_ptr<arrow::Table>& table)
{
  parquet::WriterProperties::Builder props_builder;
  props_builder.compression(parquet::Compression::ZSTD);
  props_builder.disable_statistics();
  props_builder.disable_write_page_index();

  // Atomic: a spill file cut short by a full disk is never
  // left under its name to be read back as a valid table.
  if (auto w = fio::write_parquet_atomic(
          path, *table, props_builder.build(), nullptr, fio::FileClass::bulk);
      !w)
  {
    throw std::runtime_error("spill " + w.error().message());
  }
}
#else
void spill_write_table(const std::filesystem::path& path, const Table& table)
{
  // Same guarantees, the CSV backend's codec + staging (atomic: a spill
  // cut short is never read back as a valid table).
  if (auto w = write_csv_table_file(table,
                                    path,
                                    TableCsvCodec::zstd,
                                    TableWriteOptions {.compression = "zstd"});
      !w)
  {
    throw std::runtime_error("spill " + w.error());
  }
}
#endif

/// Split a long-format label-metadata table back into col/row label vectors.
#if GTOPT_USE_ARROW
[[nodiscard]] LpLabelMeta table_to_meta(const arrow::Table& table)
{
  const auto combined_result = table.CombineChunks();
  if (!combined_result.ok()) {
    throw std::runtime_error("combine chunks: "
                             + combined_result.status().ToString());
  }
  const auto& combined = *combined_result;

  LpLabelMeta out;
  const auto nrows = combined->num_rows();
  if (nrows == 0) {
    return out;  // empty set
  }

  const auto col = [&](const char* name)
  { return combined->GetColumnByName(name); };
  const auto kind_col = col("kind");
  const auto class_ptr_col = col("class_ptr");
  const auto class_len_col = col("class_len");
  const auto name_ptr_col = col("name_ptr");
  const auto name_len_col = col("name_len");
  const auto uid_col = col("uid");
  const auto ctx_col = col("context");
  if (!kind_col || !class_ptr_col || !class_len_col || !name_ptr_col
      || !name_len_col || !uid_col || !ctx_col)
  {
    throw std::runtime_error("lp_name_spill: missing metadata column");
  }

  const auto kinds =
      std::static_pointer_cast<arrow::Int8Array>(kind_col->chunk(0));
  const auto class_ptrs =
      std::static_pointer_cast<arrow::Int64Array>(class_ptr_col->chunk(0));
  const auto class_lens =
      std::static_pointer_cast<arrow::UInt8Array>(class_len_col->chunk(0));
  const auto name_ptrs =
      std::static_pointer_cast<arrow::Int64Array>(name_ptr_col->chunk(0));
  const auto name_lens =
      std::static_pointer_cast<arrow::UInt8Array>(name_len_col->chunk(0));
  const auto uids =
      std::static_pointer_cast<arrow::Int32Array>(uid_col->chunk(0));
  const auto ctxs =
      std::static_pointer_cast<arrow::FixedSizeBinaryArray>(ctx_col->chunk(0));

  for (std::int64_t i = 0; i < nrows; ++i) {
    const auto class_sv = view_of(class_ptrs->Value(i), class_lens->Value(i));
    const auto name_sv = view_of(name_ptrs->Value(i), name_lens->Value(i));
    const auto uid = Uid {uids->Value(i)};
    LpContext context {};
    copy_bytes(&context, ctxs->GetValue(i), sizeof(context));

    if (kinds->Value(i) == 0) {
      out.col_labels.push_back(SparseColLabel {
          .class_name = class_sv,
          .variable_name = name_sv,
          .variable_uid = uid,
          .context = context,
      });
    } else {
      out.row_labels.push_back(SparseRowLabel {
          .class_name = class_sv,
          .constraint_name = name_sv,
          .variable_uid = uid,
          .context = context,
      });
    }
  }
  return out;
}
#else
[[nodiscard]] LpLabelMeta table_to_meta(const Table& table)
{
  LpLabelMeta out;
  const auto nrows = table.num_rows();
  if (nrows == 0) {
    return out;  // empty set
  }

  const auto col = [&](const char* name) { return table.get_column(name); };
  const auto kind_col = col("kind");
  const auto class_ptr_col = col("class_ptr");
  const auto class_len_col = col("class_len");
  const auto name_ptr_col = col("name_ptr");
  const auto name_len_col = col("name_len");
  const auto uid_col = col("uid");
  const auto ctx_col = col("context");
  if (!kind_col || !class_ptr_col || !class_len_col || !name_ptr_col
      || !name_len_col || !uid_col || !ctx_col)
  {
    throw std::runtime_error("lp_name_spill: missing metadata column");
  }

  const auto kinds = std::static_pointer_cast<Int32Array>(kind_col->chunk(0));
  const auto class_ptrs =
      std::static_pointer_cast<Int64Array>(class_ptr_col->chunk(0));
  const auto class_lens =
      std::static_pointer_cast<Int32Array>(class_len_col->chunk(0));
  const auto name_ptrs =
      std::static_pointer_cast<Int64Array>(name_ptr_col->chunk(0));
  const auto name_lens =
      std::static_pointer_cast<Int32Array>(name_len_col->chunk(0));
  const auto uids = std::static_pointer_cast<Int32Array>(uid_col->chunk(0));
  const auto ctxs = std::static_pointer_cast<StringArray>(ctx_col->chunk(0));

  for (std::int64_t i = 0; i < nrows; ++i) {
    const auto class_sv = view_of(class_ptrs->value(i), class_lens->value(i));
    const auto name_sv = view_of(name_ptrs->value(i), name_lens->value(i));
    const auto uid = Uid {uids->value(i)};
    const auto context = context_from_hex(ctxs->value(i));

    if (kinds->value(i) == 0) {
      out.col_labels.push_back(SparseColLabel {
          .class_name = class_sv,
          .variable_name = name_sv,
          .variable_uid = uid,
          .context = context,
      });
    } else {
      out.row_labels.push_back(SparseRowLabel {
          .class_name = class_sv,
          .constraint_name = name_sv,
          .variable_uid = uid,
          .context = context,
      });
    }
  }
  return out;
}
#endif

}  // namespace

LpNameSpillStore::LpNameSpillStore(std::filesystem::path dir)
    : m_store_(std::move(dir))
{
}

LpNameSpillStore::~LpNameSpillStore() = default;

std::filesystem::path LpNameSpillStore::stem_for(const std::string& key) const
{
  return m_store_.dir() / key;  // parquet_read_table appends ".parquet"
}

void LpNameSpillStore::spill(std::string key, LpLabelMeta meta)
{
  // Heavy work (build Arrow table + Parquet encode + disk write) on the
  // spill manager's worker thread.
  auto writer = [key, meta = std::move(meta)](const std::filesystem::path& stem)
  {
    try {
      const auto table = meta_to_table(meta);
      auto path = stem;
#if GTOPT_USE_ARROW
      path.replace_extension(".parquet");
      spill_write_table(path, table);
#else
      path.replace_extension(".csv.zst");
      spill_write_table(path, *table);
#endif
    } catch (const std::exception& e) {
      SPDLOG_WARN("lp_name_spill: failed to write metadata for '{}': {}",
                  key,
                  e.what());
    }
  };
  m_store_.submit(std::move(key), std::move(writer));
}

const LpLabelMeta* LpNameSpillStore::load(const std::string& key)
{
  const std::scoped_lock lock(m_mtx_);
  if (const auto it = m_cache_.find(key); it != m_cache_.end()) {
    return &it->second;
  }
  // Wait for the worker to flush this key to disk, then read it back.
  if (!m_store_.wait(key)) {
    return nullptr;  // never spilled
  }

  LpLabelMeta meta;
  try {
#if GTOPT_USE_ARROW
    auto table_result = parquet_read_table(stem_for(key));
#else
    // Typed by name, never inferred: an empty table has no cell to infer
    // from, and `context` is text (the model-input reader takes numbers
    // only).
    auto path = stem_for(key);
    path.replace_extension(".csv.zst");
    auto table_result =
        read_csv_table_file(path,
                            {{.name = "kind", .type = ColumnType::int32},
                             {.name = "class_ptr", .type = ColumnType::int64},
                             {.name = "class_len", .type = ColumnType::int32},
                             {.name = "name_ptr", .type = ColumnType::int64},
                             {.name = "name_len", .type = ColumnType::int32},
                             {.name = "uid", .type = ColumnType::int32},
                             {.name = "context", .type = ColumnType::string}},
                            /*max_bytes=*/std::nullopt);
#endif
    if (!table_result.has_value()) {
      throw std::runtime_error(table_result.error());
    }
    meta = table_to_meta(**table_result);
  } catch (const std::exception& e) {
    SPDLOG_WARN(
        "lp_name_spill: failed to load metadata for '{}': {}", key, e.what());
    return nullptr;
  }
  const auto [it, _] = m_cache_.emplace(key, std::move(meta));
  return &it->second;
}

void LpNameSpillStore::drain()
{
  m_store_.drain();
}

}  // namespace gtopt
