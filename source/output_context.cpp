/**
 * @file      output_context.cpp
 * @brief     Implementation of output context for Parquet/CSV writing
 * @date      Wed Mar 26 01:05:05 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the OutputContext class methods for writing LP
 * solution results to Parquet and CSV files using Arrow builders.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/array/util.h>
#  include <arrow/io/api.h>
#  include <arrow/io/compressed.h>
#  include <arrow/ipc/api.h>
#  include <arrow/ipc/writer.h>
#  include <arrow/util/byte_size.h>
#  include <arrow/util/compression.h>
#  include <arrow/util/key_value_metadata.h>
#endif
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/csv_writer.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/map_reserve.hpp>
#include <gtopt/output_cert.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/output_scene_sink.hpp>
#include <gtopt/output_write_status.hpp>
#if GTOPT_USE_ARROW
#  include <gtopt/path_sandbox_arrow.hpp>
#endif
#include <gtopt/path_sandbox.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/table_file_writer.hpp>
#if GTOPT_USE_ARROW
#  include <parquet/arrow/writer.h>
#endif
#if GTOPT_USE_ARROW
#  include <parquet/types.h>
#endif

namespace
{

using namespace gtopt;

// Zero-copy Arrow array over a moved `std::vector`: the vector's heap
// block becomes the array's value buffer (`Buffer::FromVector`), so the
// column is never copied into a builder.  No validity bitmap: every
// row of the long table is valid (the former builder path also
// produced null_count = 0 and no bitmap).
template<typename CType>
[[nodiscard]] auto long_vector_array(std::vector<CType>&& values) -> ArrowArray
{
#if GTOPT_USE_ARROW
  using ArrowType = arrow::CTypeTraits<CType>::ArrowType;
  const auto length = static_cast<int64_t>(values.size());
  return std::make_shared<arrow::NumericArray<ArrowType>>(
      length, arrow::Buffer::FromVector(std::move(values)));
#else
  // The native arrays own a std::vector each: the values move in (one
  // move of the block, no per-element copy).
  if constexpr (std::is_same_v<CType, double>) {
    return std::make_shared<DoubleArray>(std::move(values),
                                         std::vector<bool> {});
  } else if constexpr (std::is_same_v<CType, float>) {
    return std::make_shared<FloatArray>(std::move(values),
                                        std::vector<bool> {});
  } else {
    return std::make_shared<Int32Array>(std::move(values),
                                        std::vector<bool> {});
  }
#endif
}

// Slot → (scenario, stage, block) uid row labels for the long-form
// writer, built once per OutputContext from the FlatHelper uid grids.
// Absent axes stay empty and emit 0 in the long table (ST has no block
// column; T has neither scenario nor block), matching the historical
// Arrow-prelude-based writer.

[[nodiscard]] auto make_prelude(STBUids stb_uids) -> OutputContext::PreludeUids
{
  return {
      .scenario_uids = std::move(stb_uids.scenario_uids),
      .stage_uids = std::move(stb_uids.stage_uids),
      .block_uids = std::move(stb_uids.block_uids),
  };
}

[[nodiscard]] auto make_prelude(STUids st_uids) -> OutputContext::PreludeUids
{
  return {
      .scenario_uids = std::move(st_uids.scenario_uids),
      .stage_uids = std::move(st_uids.stage_uids),
      .block_uids = {},
  };
}

[[nodiscard]] auto make_prelude(TUids t_uids) -> OutputContext::PreludeUids
{
  return {
      .scenario_uids = {},
      .stage_uids = std::move(t_uids.stage_uids),
      .block_uids = {},
  };
}

// Round `v` to `digits` decimal places.  Inline / branch-free hot path
// — called per cell value when `output_round_decimals > 0`.  The bound
// `digits <= 15` covers every reasonable case (double has ~15-17
// significant decimal digits) and lets us precompute `10^digits` from
// a small lookup table to avoid a per-call `std::pow`.
[[nodiscard]] inline double round_to_digits(double v, int digits) noexcept
{
  if (digits <= 0) [[unlikely]] {
    return v;
  }
  static constexpr std::array<double, 16> kScales = {
      1.0,
      1e1,
      1e2,
      1e3,
      1e4,
      1e5,
      1e6,
      1e7,
      1e8,
      1e9,
      1e10,
      1e11,
      1e12,
      1e13,
      1e14,
      1e15,
  };
  const auto idx = static_cast<std::size_t>(digits < 15 ? digits : 15);
  const double scale = kScales[idx];
  return std::round(v * scale) / scale;
}

// The (only) solution-table writer.  Produces a 5-column long table:
//   `(scenario, stage, block, uid, value)`
// with one row per *non-zero* holder sample across every element field
// under the (class, field, suffix) key.  POC measurements on the
// `plp_2y` case (gtopt-cases) showed 5-7× smaller per-partition
// files on the heavy Generator streams (0.1 % cell density) and 2-3×
// on the LMP / line-flow streams.
//
// The field entries arrive SPARSE — `(grid-slot, value)` pairs ascending
// by slot, collected by `FlatHelper::flat_sparse` — so this pass just
// labels each sample with the slot's (scenario, stage, block) uids from
// the prelude and appends it.  There is no dense-grid intermediate and
// no full-grid rescan (the former wide→long conversion walked
// scenarios × blocks slots per element-field stream, i.e.
// O(cells × whole grid) per write-out flush).
//
// Sign convention: for primal (`_sol`) and cost (`_cost`) files an exact
// zero is dropped.  Absence of a row means "no contribution from this uid
// in this cell", which is the natural reader semantic (sums and min/max
// aggregations are invariant under dropped zeros).  Dual (`_dual`) files
// keep their zeros (`keep_zeros`): a zero marginal price is information
// (an uncongested bus, a slack constraint), and readers that average or
// count prices per (scenario, stage, block) must see every cell.  So do
// the `_sol` streams of integer / binary columns (`FieldEntry::dense`,
// `options.output_dense_integer`, default true): a 0 status is an off
// unit or an open line, and a missing row would hide it.
//
// Identifier columns use `int32_t`, the underlying type of `Uid`
// (`uid_t`), so every element / scenario / stage / block uid
// round-trips losslessly (they were `uint16_t` until 2026-11, which
// wrapped uids >= 65536).  The key columns keep parquet's default
// dictionary/RLE encoding, so constant runs cost almost nothing.
//
// Value-column type (2026-05-19):
//   * `round_digits ∈ [1, 7]` → `float` (4 bytes/value): round in
//     double first, then narrow — lands every value on the decimal
//     grid so BYTE_STREAM_SPLIT finds shared high bytes.
//   * `round_digits ≥ 8` → `double`, explicitly rounded.
//   * `round_digits ≤ 0` → `double`, no rounding.
// That is the rule with `output_precision` unset; `float32` forces the
// first, `full` the last, and `bits` stores a double whose mantissa is
// rounded to `output_mantissa_bits` (`output_stored_value`).
//
// Rows are emitted in the natural insertion order (uid, scenario,
// stage, block): a re-sort by (uid, stage, block) was measured on
// 2026-05-19 and INCREASED the 2-year case from 265 MB to 274 MB.
//
// Hot path (per cell × per stream): the kept rows are counted first,
// so every column is allocated once at its exact size and filled by
// index (no push_back growth, no over-capacity pinned while a
// `per_scene` cell waits in the sink); the filled vectors then become
// the Arrow value buffers without a copy (`long_vector_array`).  @p
// phase_uid (per_scene only) appends the int32 `phase` column, last.
template<typename FieldVector>
auto make_field_arrays_long(const FieldVector& field_vector,
                            const OutputValueRule& rule,
                            bool keep_zeros = false,
                            std::optional<Uid> phase_uid = std::nullopt)
    -> std::vector<ArrowArray>
{
  const bool use_float32 = output_value_float32(rule);

  // Pass 1: exact row count (same skip rules as pass 2).
  std::size_t n_rows_total = 0;
  for (const auto& field : field_vector) {
    if (field.entries.empty() || field.prelude == nullptr) [[unlikely]] {
      continue;
    }
    const auto n_rows = field.prelude->stage_uids.size();
    const bool keep_all = keep_zeros || field.dense;
    for (const auto& [slot, sample] : field.entries) {
      n_rows_total += static_cast<std::size_t>(
          slot < n_rows && (keep_all || output_keeps_sparse_row(sample, rule)));
    }
  }

  std::vector<int32_t> long_scenario(n_rows_total);
  std::vector<int32_t> long_stage(n_rows_total);
  std::vector<int32_t> long_block(n_rows_total);
  std::vector<int32_t> long_uid(n_rows_total);
  std::vector<double> long_value(use_float32 ? 0 : n_rows_total);
  std::vector<float> long_value_f32(use_float32 ? n_rows_total : 0);

  // Streams whose uid is -1 (no valid int32 `uid:<n>` label; see
  // `OutputContext::FieldEntry::uid`) are reported once per table.
  int bad_uid_fields = 0;
  std::string_view bad_uid_first;
  std::size_t row = 0;
  for (const auto& field : field_vector) {
    if (field.entries.empty() || field.prelude == nullptr) [[unlikely]] {
      continue;
    }

    const Uid uid_val = field.uid;
    if (uid_val < 0) [[unlikely]] {
      if (bad_uid_fields++ == 0) {
        bad_uid_first = field.name;
      }
    }

    const auto& scenario_uids = field.prelude->scenario_uids;
    const auto& stage_uids = field.prelude->stage_uids;
    const auto& block_uids = field.prelude->block_uids;
    const auto n_rows = stage_uids.size();
    const bool has_scenario = !scenario_uids.empty();
    const bool has_block = !block_uids.empty();
    const bool keep_all = keep_zeros || field.dense;

    for (const auto& [slot, sample] : field.entries) {
      // Slot beyond the prelude's row span — mirrors the historical
      // `min(values.size(), prelude rows)` truncation of the dense
      // writer.  Exact zeros (and, with `output_drop_rounded_zeros`,
      // values stored as 0) are dropped unless the stream keeps them
      // (duals, dense integer `_sol`); see the function docstring.
      if (slot >= n_rows
          || (!keep_all && !output_keeps_sparse_row(sample, rule)))
      {
        continue;
      }
      long_scenario[row] = has_scenario ? scenario_uids[slot] : Uid {0};
      long_stage[row] = stage_uids[slot];
      long_block[row] = has_block ? block_uids[slot] : Uid {0};
      long_uid[row] = uid_val;
      // The stored value (rounding / narrowing / mantissa trim of
      // `output_precision`); a float32 one is exactly representable.
      const double stored = output_stored_value(sample, rule);
      if (use_float32) {
        long_value_f32[row] = static_cast<float>(stored);
      } else {
        long_value[row] = stored;
      }
      ++row;
    }
  }

  if (bad_uid_fields > 0) [[unlikely]] {
    SPDLOG_WARN(
        "output: {} field(s) without a valid int32 'uid:<0..{}>' name suffix "
        "(first '{}') written with uid = -1",
        bad_uid_fields,
        std::numeric_limits<Uid>::max(),
        bad_uid_first);
  }

  std::vector<ArrowArray> arrays;
  arrays.reserve(6);
  arrays.push_back(long_vector_array(std::move(long_scenario)));
  arrays.push_back(long_vector_array(std::move(long_stage)));
  arrays.push_back(long_vector_array(std::move(long_block)));
  arrays.push_back(long_vector_array(std::move(long_uid)));
  arrays.push_back(use_float32 ? long_vector_array(std::move(long_value_f32))
                               : long_vector_array(std::move(long_value)));
  if (phase_uid.has_value()) {
    arrays.push_back(long_vector_array(
        std::vector<int32_t>(n_rows_total, static_cast<int32_t>(*phase_uid))));
  }
  return arrays;
}

// The long-table schema, built once per process per shape (value
// type × optional trailing `phase` column) instead of five
// `arrow::field` + one `arrow::schema` allocations per table.
#if GTOPT_USE_ARROW
[[nodiscard]] auto long_table_schema(bool use_float32, bool with_phase)
    -> const std::shared_ptr<arrow::Schema>&
{
  constexpr auto index = [](bool f32, bool phase) -> std::size_t
  { return (f32 ? std::size_t {2} : std::size_t {0}) + (phase ? 1 : 0); };
  static const std::array<std::shared_ptr<arrow::Schema>, 4> kSchemas = [index]
  {
    std::array<std::shared_ptr<arrow::Schema>, 4> out;
    for (const bool f32 : {false, true}) {
      for (const bool phase : {false, true}) {
        std::vector<ArrowField> fields {
            arrow::field("scenario", arrow::int32()),
            arrow::field("stage", arrow::int32()),
            arrow::field("block", arrow::int32()),
            arrow::field("uid", arrow::int32()),
            arrow::field("value", f32 ? arrow::float32() : arrow::float64()),
        };
        if (phase) {
          fields.push_back(arrow::field("phase", arrow::int32()));
        }
        out[index(f32, phase)] = arrow::schema(std::move(fields));
      }
    }
    return out;
  }();
  return kSchemas[index(use_float32, with_phase)];
}
#else
[[nodiscard]] auto long_table_schema_fields(bool use_float32, bool with_phase)
    -> const std::vector<Field>&
{
  constexpr auto index = [](bool f32, bool phase) -> std::size_t
  { return (f32 ? std::size_t {2} : std::size_t {0}) + (phase ? 1 : 0); };
  static const std::array<std::vector<Field>, 4> kSchemas = [index]
  {
    std::array<std::vector<Field>, 4> out;
    for (const bool f32 : {false, true}) {
      for (const bool phase : {false, true}) {
        std::vector<Field> fields {
            {.name = "scenario", .type = ColumnType::int32},
            {.name = "stage", .type = ColumnType::int32},
            {.name = "block", .type = ColumnType::int32},
            {.name = "uid", .type = ColumnType::int32},
            {.name = "value",
             .type = f32 ? ColumnType::float32 : ColumnType::float64},
        };
        if (phase) {
          fields.push_back({.name = "phase", .type = ColumnType::int32});
        }
        out[index(f32, phase)] = std::move(fields);
      }
    }
    return out;
  }();
  return kSchemas[index(use_float32, with_phase)];
}
#endif

template<typename FieldVector>
auto make_table(const FieldVector& field_vector,
                const OutputValueRule& rule,
                bool keep_zeros = false,
                std::optional<Uid> phase_uid = std::nullopt)
#if GTOPT_USE_ARROW
    -> arrow::Result<std::shared_ptr<arrow::Table>>
#else
    -> std::expected<ArrowTable, std::string>
#endif
{
  // Output is long-only: one row per (scenario, stage, block, uid) cell —
  // non-zero cells only unless `keep_zeros` (dual files).  Wide output is no
  // longer supported — convert long files externally if a wide shape is
  // needed.  `phase_uid` (per_scene): explicit int32 `phase` column, last
  // in the file.  A hive-dataset read of either layout yields the same
  // column SET (`scenario, stage, block, uid, value` + `scene`, `phase`):
  // under `per_phase` pyarrow appends `scene, phase` from the directory
  // names, under `per_scene` it appends `scene` after the file's `phase`.
  const bool use_float32 = output_value_float32(rule);
  const auto arrays =
      make_field_arrays_long(field_vector, rule, keep_zeros, phase_uid);
#if GTOPT_USE_ARROW
  return arrow::Table::Make(
      long_table_schema(use_float32, phase_uid.has_value()), arrays);
#else
  return gtopt::make_table(
      long_table_schema_fields(use_float32, phase_uid.has_value()), arrays);
#endif
}

#if GTOPT_USE_ARROW
// Translate a pre-validated codec name to a parquet::Compression enum value.
//
// The codec has already been probed for availability by probe_parquet_codec()
// at program startup and stored in Options::output_compression.  This
// function only does the name→enum translation (`parquet_codec_from_name`,
// table_file_writer.hpp); an unknown name writes uncompressed.
[[nodiscard]] auto resolve_parquet_codec(std::string_view zfmt)
{
  return parquet_codec_from_name(zfmt).value_or(
      arrow::Compression::UNCOMPRESSED);
}

/// Writer properties of every result-stream Parquet file.  @p per_scene
/// (the `per_scene` layout: one file per scene, one row group per phase)
/// keeps min/max statistics on the `phase` and `stage` key columns so a
/// reader filtering one phase or stage prunes whole row groups, and lifts
/// the row-group length cap so a phase is never split.
/// The level handed to Arrow for codec @p codec: `0` (or a codec
/// without levels) = the codec's default, else @p level clamped to the
/// codec's range (`output_compression_level`).
[[nodiscard]] auto output_codec_level(arrow::Compression::type codec, int level)
    -> int
{
  return table_codec_level(codec, level);
}

/// True when @p schema has a float32 `value` column.
[[nodiscard]] auto output_value_is_float32(const arrow::Schema& schema) -> bool
{
  const auto field = schema.GetFieldByName("value");
  return field != nullptr && field->type()->id() == arrow::Type::FLOAT;
}

/// The encoding of the `value` column: `auto` = plain for float32 (the
/// element-major rows repeat whole 4-byte words that zstd matches),
/// byte_stream_split for float64.
[[nodiscard]] auto output_value_parquet_encoding(const OutputEncoding& encoding,
                                                 bool float32) noexcept
    -> parquet::Encoding::type
{
  switch (encoding.value_encoding) {
    case OutputValueEncoding::plain:
      return parquet::Encoding::PLAIN;
    case OutputValueEncoding::byte_stream_split:
      return parquet::Encoding::BYTE_STREAM_SPLIT;
    case OutputValueEncoding::auto_select:
      break;
  }
  // The split only pays when the low mantissa bytes are zeroed (a
  // trimmed float64): measured on CEN 2y, see `OutputEncoding`.
  return !float32 && encoding.float64_bits <= OutputEncoding::kAutoSplitMaxBits
      ? parquet::Encoding::BYTE_STREAM_SPLIT
      : parquet::Encoding::PLAIN;
}

auto make_parquet_props(std::string_view zfmt,
                        bool per_scene,
                        const OutputEncoding& encoding,
                        bool float32_value)
    -> std::shared_ptr<parquet::WriterProperties>
{
  parquet::WriterProperties::Builder props_builder;
  const auto codec = resolve_parquet_codec(zfmt);
  props_builder.compression(codec);
  if (const auto level = output_codec_level(codec, encoding.compression_level);
      level != arrow::util::kUseDefaultCompressionLevel)
  {
    props_builder.compression_level(level);
  }

  // Trim per-column parquet footer metadata.  Two on-by-default features
  // add per-column footer bytes for no benefit here:
  //
  //   * `disable_statistics()` — drops per-column min/max +
  //     null-count stats (~100 bytes per column).
  //   * `set_page_index_enabled(false)` — drops the per-column
  //     `OffsetIndex` / `ColumnIndex` blobs (another ~100 bytes per
  //     column).
  //
  // No downstream consumer (gtopt's scripts, marginal_units,
  // check_output, results_summary, compare) uses parquet column stats or
  // page indexes for pruning, and pyarrow's reader transparently handles
  // their absence.
  props_builder.disable_statistics();
  props_builder.disable_write_page_index();

  // Long-form `value` column: switch to BYTE_STREAM_SPLIT encoding +
  // disable dictionary on this column specifically.  Rationale:
  //
  //   * BYTE_STREAM_SPLIT reorders the bytes of consecutive
  //     little-endian IEEE-754 doubles into 8 separate streams (all
  //     byte-0 first, all byte-1 second, …).  Consecutive doubles in
  //     gtopt output have very similar exponents and high mantissas,
  //     so the byte-0/byte-1 streams compress 3-5× better under zstd
  //     than the interleaved layout (which is what PLAIN encoding
  //     gives).  Dictionary encoding hurts the long-form `value`
  //     column because every row has a distinct float — every value
  //     produces its own dictionary entry, doubling the page size
  //     before the codec runs.
  //
  // The `encoding(path, ...)` call is a harmless no-op for any table that
  // happens to lack a `"value"` column (e.g. an index-only prelude), and
  // Arrow accepts the property silently.  See also `make_field_arrays_long`
  // for the matching round-to-1e-8 step that maximises the benefit (more
  // zero bytes in the mantissa tail → better zstd ratio).
  //
  // `output_value_encoding` (default `auto`) picks PLAIN for a float32
  // column instead: inside a phase the rows are element-major, so one
  // unit at the same output in consecutive blocks repeats whole 4-byte
  // words, long matches for zstd that the split cuts into four streams
  // (CEN 2y, float32: plain 10 % smaller).  The split stays for float64.
  props_builder.encoding(
      "value", output_value_parquet_encoding(encoding, float32_value));
  props_builder.disable_dictionary("value");

  // Key columns (`output_key_encoding = delta`): DELTA_BINARY_PACKED
  // instead of a dictionary page per column and row group.  Sorted or
  // slowly varying int32 runs pack into a few bits per row, with no
  // per-row-group dictionary to repeat.  A column a table lacks (`phase`
  // under per_phase) is a harmless no-op, as for `value` above.
  if (encoding.key_encoding == OutputKeyEncoding::delta) {
    for (const auto* key : {"scenario", "stage", "block", "uid", "phase"}) {
      props_builder.disable_dictionary(key);
      props_builder.encoding(key, parquet::Encoding::DELTA_BINARY_PACKED);
    }
  }

  if (per_scene) {
    props_builder.enable_statistics("phase");
    props_builder.enable_statistics("stage");
    // One row group per phase: never split a phase's rows (2^30).
    constexpr std::int64_t max_rows_per_group = 1'073'741'824;
    props_builder.max_row_group_length(max_rows_per_group);
  }
  return props_builder.build();
}
#endif  // GTOPT_USE_ARROW

/// The generic writer's options for one result-stream file: staged,
/// bulk, the parent directory already created by the caller.
[[nodiscard]] auto result_stream_options(bool confidential) -> TableWriteOptions
{
  return TableWriteOptions {
      .csv_quoting = TableCsvQuoting::arrow_default,
      .confidential = confidential,
      .critical = false,
      .create_parent = false,
  };
}

#if GTOPT_USE_ARROW
using StreamStatus = arrow::Status;
#else
/// The no-Arrow write status of the result-stream paths: ok + text (the
/// OFF writers are std::expected-based; this keeps the surrounding code
/// shape, including the two exception-guarded call sites).
struct WriteStatus
{
  std::string error {};
  [[nodiscard]] bool ok() const noexcept { return error.empty(); }
  [[nodiscard]] std::string ToString() const { return error; }
  static WriteStatus OK() { return {}; }
  static WriteStatus IOError(std::string e) { return {.error = std::move(e)}; }
};
using StreamStatus = WriteStatus;
#endif

#if GTOPT_USE_ARROW
/// `write_*_table_file` result as an Arrow status.
[[nodiscard]] auto as_arrow_status(
    const std::expected<std::filesystem::path, std::string>& written)
    -> arrow::Status
{
  return written ? arrow::Status::OK()
                 : arrow::Status::IOError(written.error());
}

auto parquet_write_table(const auto& fpath,
                         const auto& table,
                         const auto& zfmt,
                         const OutputEncoding& encoding,
                         bool confidential = false) -> arrow::Status
{
  const auto filename = std::format("{}.parquet", fpath.string());
  const auto props =
      make_parquet_props(zfmt,
                         /*per_scene=*/false,
                         encoding,
                         output_value_is_float32(*table->schema()));
  // Output certificate: the bytes are hashed while they are written (the
  // ciphertext when every output is sealed, confidential_mode.hpp).
  //
  // Run manifest: tag the file with the run that wrote it
  // (`gtopt.manifest_id` footer key-value metadata).  With the manifest
  // off the original one-call `WriteTable` path runs.
  auto options = result_stream_options(confidential);
  if (const auto id = active_manifest_id(); !id.empty()) {
    options.footer_metadata.emplace_back(
        std::string {RunManifest::metadata_key}, id);
  }
  const auto written =
      write_parquet_table_file(*table, filename, props, options);
  if (!written) {
    SPDLOG_CRITICAL(
        "Parquet file write failed for '{}': {}", filename, written.error());
  }
  return as_arrow_status(written);
}
#endif  // GTOPT_USE_ARROW

#if GTOPT_USE_ARROW
auto csv_write_table_plain(const auto& fpath,
                           const auto& table,
                           bool confidential = false)
{
  const auto filename = std::format("{}.csv", fpath.string());
  const auto written =
      write_csv_table_file(*table,
                           filename,
                           arrow::Compression::UNCOMPRESSED,
                           result_stream_options(confidential));
  if (!written) {
    SPDLOG_CRITICAL(
        "CSV file write failed for '{}': {}", filename, written.error());
  }
  return as_arrow_status(written);
}

auto csv_write_table_compressed(const auto& fpath,
                                const auto& table,
                                arrow::Compression::type compression,
                                const std::string& ext,
                                int level,
                                bool confidential = false)
{
  const auto filename = std::format("{}.csv.{}", fpath.string(), ext);
  auto options = result_stream_options(confidential);
  options.compression_level = level;
  return as_arrow_status(
      write_csv_table_file(*table, filename, compression, options));
}

auto csv_write_table(const auto& fpath,
                     const auto& table,
                     const auto& zfmt,
                     const OutputEncoding& encoding,
                     bool confidential = false)
{
  // The codec has already been validated by probe_parquet_codec() at startup.
  if (zfmt.empty() || zfmt == "none" || zfmt == "uncompressed") {
    return csv_write_table_plain(fpath, table, confidential);
  }
  if (zfmt == "zstd") {
    return csv_write_table_compressed(fpath,
                                      table,
                                      arrow::Compression::ZSTD,
                                      "zst",
                                      encoding.compression_level,
                                      confidential);
  }
  if (zfmt == "gzip") {
    return csv_write_table_compressed(fpath,
                                      table,
                                      arrow::Compression::GZIP,
                                      "gz",
                                      encoding.compression_level,
                                      confidential);
  }
  // Unknown codec — should not reach here after probe_parquet_codec().
  SPDLOG_WARN("CSV compression '{}' is not recognised; writing uncompressed",
              zfmt);
  return csv_write_table_plain(fpath, table, confidential);
}

auto write_table(std::string_view fmt,
                 const auto& fpath,
                 const auto& table,
                 std::string_view zfmt,
                 const OutputEncoding& encoding,
                 bool confidential = false)
{
  arrow::Status status;
  if (fmt == "parquet") {
    status = parquet_write_table(fpath, table, zfmt, encoding, confidential);
  } else {
    status = csv_write_table(fpath, table, zfmt, encoding, confidential);
  }

  return status;
}
#else  // GTOPT_USE_ARROW — native CSV writers (issue #1053)
[[nodiscard]] auto as_write_status(
    const std::expected<std::filesystem::path, std::string>& written)
    -> WriteStatus
{
  return written ? WriteStatus::OK() : WriteStatus::IOError(written.error());
}

auto csv_write_table(const auto& fpath,
                     const auto& table,
                     const auto& zfmt,
                     const OutputEncoding& encoding,
                     bool confidential = false)
{
  auto options = result_stream_options(confidential);
  options.compression_level = encoding.compression_level;
  if (zfmt == "zstd") {
    return as_write_status(
        write_csv_table_file(*table,
                             std::format("{}.csv.zst", fpath.string()),
                             TableCsvCodec::zstd,
                             options));
  }
  if (zfmt == "gzip") {
    return as_write_status(
        write_csv_table_file(*table,
                             std::format("{}.csv.gz", fpath.string()),
                             TableCsvCodec::gzip,
                             options));
  }
  if (!zfmt.empty() && zfmt != "none" && zfmt != "uncompressed") {
    SPDLOG_WARN("CSV compression '{}' is not recognised; writing uncompressed",
                zfmt);
  }
  return as_write_status(
      write_csv_table_file(*table,
                           std::format("{}.csv", fpath.string()),
                           TableCsvCodec::uncompressed,
                           options));
}

auto write_table(std::string_view fmt,
                 const auto& fpath,
                 const auto& table,
                 std::string_view zfmt,
                 const OutputEncoding& encoding,
                 bool confidential = false)
{
  if (fmt == "parquet") {
    return WriteStatus::IOError(std::format(
        "'{}': Parquet output requires Arrow; this build has "
        "GTOPT_USE_ARROW=OFF (issue #1053).  Use output_format = 'csv'",
        fpath.string()));
  }
  return csv_write_table(fpath, table, zfmt, encoding, confidential);
}
#endif

auto create_tables(std::string_view fmt,
                   SceneUid scene_uid,
                   PhaseUid phase_uid,
                   auto&& output_directory,
                   auto&& field_vector_map,
                   const OutputValueRule& rule,
                   bool per_scene = false)
{
  using PathTable = std::pair<std::filesystem::path, ArrowTable>;

  std::vector<PathTable> path_tables;

  const auto dirpath = std::filesystem::path(output_directory);
  const auto scene_part = std::format("scene={}", scene_uid);
  const auto phase_part = std::format("phase={}", phase_uid);
  // `per_scene` drops the phase from the path (one file per scene, the
  // phase becomes a column and a row group).
  const auto csv_shard_suffix = per_scene
      ? std::format("_s{}", scene_uid)
      : std::format("_s{}_p{}", scene_uid, phase_uid);

  for (auto&& [class_fname, vfields] : field_vector_map) {
    // Key is std::array<std::string_view, 3> = (cname, fname, sname).
    // The file-name stem is `fname_sname` — composed once here instead
    // of at every `add_field` call (previously `as_label(fname, sname)`
    // allocated per element).
    const auto& cname = class_fname[0];
    const auto fname_stem =
        std::format("{}_{}", class_fname[1], class_fname[2]);
    // Dual files are dense: every (scenario, stage, block, uid) cell of
    // a row that exists in the LP is written, zeros included.
    const bool keep_zeros = class_fname[2] == "dual";
    auto mtable = make_table(
        vfields,
        rule,
        keep_zeros,
        per_scene ? std::optional<Uid> {Uid {phase_uid}} : std::nullopt);

    const auto cname_dir = dirpath / cname;

    // Parquet: hive-partitioned directory
    //   per_phase: {cname}/{fname_stem}.parquet/scene=<N>/phase=<M>/part
    //   per_scene: {cname}/{fname_stem}.parquet/scene=<N>/part
    // CSV: shard in the class directory
    //   per_phase: {cname}/{fname_stem}_s<N>_p<M>{.csv,.csv.zst,.csv.gz}
    //   per_scene: {cname}/{fname_stem}_s<N>{.csv,.csv.zst,.csv.gz}
    std::filesystem::path dir_to_create;
    std::filesystem::path fpath;
    if (fmt == "parquet") {
      dir_to_create = cname_dir / (fname_stem + ".parquet") / scene_part;
      if (!per_scene) {
        dir_to_create /= phase_part;
      }
      fpath = dir_to_create / "part";
    } else {
      fpath = cname_dir / (fname_stem + csv_shard_suffix);
      // A field-name stem may itself contain a path separator (e.g. a
      // `UserModel` capture filed under `<tag>/<name>`), so create the
      // shard's PARENT rather than just `cname_dir`.  With a plain stem
      // `parent_path()` IS `cname_dir`, so existing single-level outputs are
      // unaffected.
      dir_to_create = fpath.parent_path();
    }

    // per_scene: the scene's writer creates the directory once, when it
    // opens the file; creating it here would cost one mkdir per stream
    // per cell (~52x the files).
    std::error_code ec;
    if (!per_scene) {
      sandbox_create_directories(dir_to_create, ec);
    }
    if (ec) {
      gtopt::record_output_write_failure(
          dir_to_create.string(),
          std::format("cannot create the output directory: {}", ec.message()));
      continue;
    }

#if GTOPT_USE_ARROW
    if (!mtable.ok()) {
      gtopt::record_output_write_failure(
          std::format("{}/{}", cname, fname_stem),
          std::format("cannot build the table: {}",
                      mtable.status().ToString()));
      continue;
    }
    path_tables.emplace_back(std::move(fpath), *mtable);
#else
    path_tables.emplace_back(std::move(fpath), *mtable);
#endif
  }

  return path_tables;
}

}  // namespace

namespace gtopt
{

double trim_mantissa(double v, int bits) noexcept
{
  constexpr int kDoubleBits = 53;  // significant bits of a double
  const int keep = std::clamp(bits, 1, kDoubleBits);
  if (keep == kDoubleBits || !std::isfinite(v)) {
    return v;
  }
  const auto drop = static_cast<unsigned>(kDoubleBits - keep);
  const auto raw = std::bit_cast<std::uint64_t>(v);
  const std::uint64_t unit = std::uint64_t {1} << drop;
  const std::uint64_t mask = unit - 1;
  const std::uint64_t half = unit >> 1U;
  const std::uint64_t rest = raw & mask;
  std::uint64_t out = raw & ~mask;
  // Round to nearest, ties to even (on the kept last bit).  The
  // sign / exponent / mantissa bit pattern is monotone in |v|, so the
  // carry into the exponent is the correct round-up to the next binade.
  if (rest > half || (rest == half && (out & unit) != 0)) {
    out += unit;
  }
  const auto trimmed = std::bit_cast<double>(out);
  return std::isfinite(trimmed) ? trimmed : std::bit_cast<double>(raw & ~mask);
}

bool output_value_float32(const OutputValueRule& rule) noexcept
{
  if (rule.precision.has_value()) {
    return *rule.precision == OutputPrecision::float32;
  }
  return rule.round_digits >= 1 && rule.round_digits <= 7;
}

double output_stored_value(double v, const OutputValueRule& rule) noexcept
{
  if (rule.precision == OutputPrecision::full) {
    return v;
  }
  if (rule.precision == OutputPrecision::bits) {
    const double trimmed = trim_mantissa(v, rule.mantissa_bits);
    // `output_round_decimals` as the absolute zero floor: noise below
    // half the decimal grid is stored as 0.
    if (rule.round_digits > 0
        && std::abs(trimmed) < 0.5 * std::pow(10.0, -rule.round_digits))
    {
      return 0.0;
    }
    return trimmed;
  }
  const double rounded = round_to_digits(v, rule.round_digits);
  return output_value_float32(rule)
      ? static_cast<double>(static_cast<float>(rounded))
      : rounded;
}

bool output_keeps_sparse_row(double v, const OutputValueRule& rule) noexcept
{
  if (v == 0.0) {
    return false;
  }
  return !rule.drop_rounded_zeros || output_stored_value(v, rule) != 0.0;
}

auto detail::parse_uid_suffix(std::string_view fname) noexcept -> Uid
{
  constexpr std::string_view kPrefix {"uid:"};
  if (!fname.starts_with(kPrefix) || fname.size() <= kPrefix.size()) {
    return Uid {-1};
  }
  const auto digits = fname.substr(kPrefix.size());
  if (!std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; }))
  {
    return Uid {-1};
  }
  Uid out {};
  const auto [ptr, ec] =
      std::from_chars(digits.data(), digits.data() + digits.size(), out);
  return ec == std::errc {} && ptr == digits.data() + digits.size() ? out
                                                                    : Uid {-1};
}

#if GTOPT_USE_ARROW
arrow::Status write_output_table(std::string_view format,
                                 const std::filesystem::path& stem,
                                 const ArrowTable& table,
                                 std::string_view compression,
                                 bool confidential,
                                 const OutputEncoding& encoding)
{
  std::error_code ec;
  // false also means "already there": only the error code tells a failure.
  (void)sandbox_create_directories(stem.parent_path(), ec);
  if (ec) {
    return arrow::Status::IOError(
        std::format("cannot create '{}'", stem.parent_path().string()));
  }
  return write_table(format, stem, table, compression, encoding, confidential);
}
#else
std::expected<void, std::string> write_output_table(
    std::string_view format,
    const std::filesystem::path& stem,
    const ArrowTable& table,
    std::string_view compression,
    bool confidential,
    const OutputEncoding& encoding)
{
  std::error_code ec;
  (void)sandbox_create_directories(stem.parent_path(), ec);
  if (ec) {
    return std::unexpected(
        std::format("cannot create '{}'", stem.parent_path().string()));
  }
  const auto status =
      write_table(format, stem, table, compression, encoding, confidential);
  if (!status.ok()) {
    return std::unexpected(status.ToString());
  }
  return {};
}
#endif

std::string probe_parquet_codec(std::string_view requested)
{
  // Uncompressed / empty / "none": nothing to probe.
  if (requested.empty() || requested == "none" || requested == "uncompressed") {
    return std::string(requested);
  }

#if !GTOPT_USE_ARROW
  // The no-Arrow build compresses CSV with zlib / libzstd directly
  // (issue #1053): every codec this build can WRITE is always available.
  // Parquet names only matter for the parquet format, which errors at the
  // writer with a clear message; the CSV writers below accept zstd/gzip.
  if (requested == "zstd" || requested == "gzip") {
    SPDLOG_INFO("Output compression codec: {}", requested);
    return std::string(requested);
  }
  SPDLOG_WARN("Output compression '{}' is unknown; falling back to gzip",
              requested);
  return "gzip";
#else
  // Map known codec names to Arrow compression types.
  using arrow::Compression;
  static const std::unordered_map<std::string_view, Compression::type>
      codec_map {
          {"gzip", Compression::GZIP},
          {"zstd", Compression::ZSTD},
          {"lzo", Compression::LZO},
          {"snappy", Compression::SNAPPY},
          {"brotli", Compression::BROTLI},
          {"lz4", Compression::LZ4_FRAME},
      };

  const auto it = codec_map.find(requested);
  if (it == codec_map.end()) {
    SPDLOG_WARN("Output compression '{}' is unknown; falling back to gzip",
                requested);
    if (arrow::util::Codec::IsAvailable(Compression::GZIP)) {
      return "gzip";
    }
    return "";
  }

  // arrow::util::Codec::IsAvailable() is the correct runtime check: it tests
  // whether the codec was actually compiled into the linked Arrow library,
  // unlike parquet::IsCodecSupported() which only validates the enum value.
  if (arrow::util::Codec::IsAvailable(it->second)) {
    SPDLOG_INFO("Output compression codec: {}", requested);
    return std::string(requested);
  }

  // Requested codec is absent from this Arrow build — fall back to gzip.
  SPDLOG_WARN(
      "Output compression '{}' is not supported by the linked Arrow library "
      "(codec not compiled in); falling back to gzip",
      requested);
  if (it->second != Compression::GZIP
      && arrow::util::Codec::IsAvailable(Compression::GZIP))
  {
    return "gzip";
  }

  SPDLOG_WARN(
      "Output compression '{}' and gzip are both unavailable; "
      "writing uncompressed output",
      requested);
  return "";
#endif
}

namespace
{

/// Remove one leaf (and its sealed twin) of the other layout; true when a
/// file was removed.  Errors are ignored: a leaf that cannot be removed is
/// reported by the reader's mixed-layout check.
bool remove_layout_leaf(const std::filesystem::path& file) noexcept
{
  bool removed = false;
  for (const auto* suffix : {"", ".gtseal"}) {
    std::error_code ec;
    removed = std::filesystem::remove(file.string() + suffix, ec) || removed;
  }
  return removed;
}

/// `<base><ext>` for every CSV extension gtopt writes.
bool remove_csv_leaves(const std::string& base) noexcept
{
  bool removed = false;
  for (const auto* ext : {".csv", ".csv.zst", ".csv.gz"}) {
    removed = remove_layout_leaf(base + ext) || removed;
  }
  return removed;
}

/// Remove the file of @p stem (`.parquet` or `.csv[.zst|.gz]`, sealed
/// or not) that an earlier run left, so a stream that is empty in this
/// run (`output_write_empty = false`: no file) leaves no stale data.
bool remove_stale_output_leaf(std::string_view format,
                              const std::filesystem::path& stem) noexcept
{
  return format == "parquet" ? remove_layout_leaf(stem.string() + ".parquet")
                             : remove_csv_leaves(stem.string());
}

/// Index of the `_p<digits>` suffix of a per_phase CSV stem, or npos.
std::size_t per_phase_suffix(std::string_view name) noexcept
{
  const auto pos = name.rfind("_p");
  if (pos == std::string_view::npos || pos + 2 == name.size()) {
    return std::string_view::npos;
  }
  const auto digits = name.substr(pos + 2);
  return std::ranges::all_of(digits,
                             [](char c) { return c >= '0' && c <= '9'; })
      ? pos
      : std::string_view::npos;
}

/// Files of the other layout removed so far (`other_layout_leaves_removed`).
std::atomic<std::size_t>& other_layout_removed_counter() noexcept
{
  static std::atomic<std::size_t> removed {0};
  return removed;
}

}  // namespace

PerSceneFdBudget per_scene_fd_budget(std::size_t streams,
                                     std::size_t scene_slots,
                                     std::size_t cap,
                                     std::size_t max_expansion) noexcept
{
  PerSceneFdBudget out;
  out.streams_budget = streams + (streams / 4) + 8;
  out.open_scenes = std::min(
      scene_slots, (cap + 1) * std::max<std::size_t>(max_expansion, 1));
  out.needed = (static_cast<std::uint64_t>(out.streams_budget)
                * static_cast<std::uint64_t>(out.open_scenes))
      + per_scene_reserved_fds;
  return out;
}

std::vector<std::size_t> per_scene_probe_cells(
    std::span<const std::uint8_t> skipped, std::size_t num_phases)
{
  std::vector<std::size_t> probes;
  const auto first = std::ranges::find(skipped, std::uint8_t {0});
  if (first == skipped.end() || num_phases == 0) {
    return probes;
  }
  const auto i = static_cast<std::size_t>(first - skipped.begin());
  probes.push_back(i);
  // Scene-major: the probe scene's cells are [row, row + num_phases).
  const auto row = i - (i % num_phases);
  const auto end = std::min(row + num_phases, skipped.size());
  for (auto k = end; k-- > i + 1;) {
    if (skipped[k] == 0) {
      probes.push_back(k);
      break;
    }
  }
  return probes;
}

std::size_t other_layout_leaves_removed() noexcept
{
  return other_layout_removed_counter().load(std::memory_order_relaxed);
}

namespace
{

void clear_other_layout_leaves_impl(std::string_view format,
                                    const std::filesystem::path& stem,
                                    bool per_scene,
                                    std::span<const Uid> phase_uids)
{
  std::size_t removed = 0;
  if (format == "parquet") {
    if (per_scene) {
      // <field>.parquet/scene=<S>/part -> scene=<S>/phase=*/part.parquet
      const auto scene_dir = stem.parent_path();
      std::error_code ec;
      std::vector<std::filesystem::path> phase_dirs;
      for (const auto& entry :
           std::filesystem::directory_iterator(scene_dir, ec))
      {
        if (entry.path().filename().string().starts_with("phase=")) {
          phase_dirs.push_back(entry.path());
        }
      }
      for (const auto& dir : phase_dirs) {
        if (remove_layout_leaf(dir / "part.parquet")) {
          ++removed;
        }
        std::error_code rm_ec;
        std::filesystem::remove(dir, rm_ec);  // only when now empty
      }
    } else if (remove_layout_leaf(stem.parent_path().parent_path()
                                  / "part.parquet"))
    {
      // <field>.parquet/scene=<S>/phase=<P>/part -> scene=<S>/part.parquet
      ++removed;
    }
  } else if (per_scene) {
    // <field>_s<S> -> <field>_s<S>_p<P>.csv[.zst|.gz] of every phase
    const auto base = stem.string();
    for (const auto uid : phase_uids) {
      if (remove_csv_leaves(std::format("{}_p{}", base, uid))) {
        ++removed;
      }
    }
  } else {
    // <field>_s<S>_p<P> -> <field>_s<S>.csv[.zst|.gz]
    const auto name = stem.filename().string();
    if (const auto pos = per_phase_suffix(name);
        pos != std::string_view::npos
        && remove_csv_leaves(
            (stem.parent_path() / name.substr(0, pos)).string()))
    {
      ++removed;
    }
  }
  if (removed > 0) {
    other_layout_removed_counter().fetch_add(removed,
                                             std::memory_order_relaxed);
    SPDLOG_DEBUG(
        "  output: removed {} file(s) of the {} layout left by an earlier "
        "run for '{}'",
        removed,
        per_scene ? "per_phase" : "per_scene",
        stem.string());
  }
}

}  // namespace

void clear_other_layout_leaves(std::string_view format,
                               const std::filesystem::path& stem,
                               bool per_scene,
                               std::span<const Uid> phase_uids) noexcept
{
  try {
    clear_other_layout_leaves_impl(format, stem, per_scene, phase_uids);
  } catch (const std::exception& ex) {
    try {
      SPDLOG_WARN("  output: cannot clear the other layout of '{}': {}",
                  stem.string(),
                  ex.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch): logging is best effort
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch): never throws
  }
}

void OutputContext::write(OutputSceneSink* sink) const
{
  const auto fmt = options().output_format();
  const auto zfmt = options().output_compression();
  const auto encoding = options().output_encoding();
  const auto value_rule = options().output_value_rule();
  // `per_scene` needs the run's sink to order the phases of each file;
  // a cell written without one (a direct `SystemLP::write_out()` call)
  // falls back to the `per_phase` files.
  const bool per_scene = sink != nullptr
      && options().output_partition() == OutputPartition::per_scene;
  // A nonanticipative scene merge solves several input scenes as ONE LP
  // scene; split this cell's rows back into the original scenes so the
  // `scene=<uid>` partitions (CSV `_s<uid>` shards) keep the layout of an
  // unmerged run.  Streams without a scenario axis (stage-only) go to every
  // original scene, as each scene LP would have written its own copy.
  const auto& scene_merge = sc.get().simulation().scene_merge();
  using PathTables = decltype(create_tables(fmt,
                                            m_scene_uid_,
                                            m_phase_uid_,
                                            options().output_directory(),
                                            field_vector_map,
                                            value_rule,
                                            per_scene));
  std::vector<std::pair<Uid, PathTables>> scene_tables;
  if (!scene_merge.has_value()
      || scene_merge->merged_scene.uid != m_scene_uid_.value())
  {
    scene_tables.emplace_back(Uid {m_scene_uid_},
                              create_tables(fmt,
                                            m_scene_uid_,
                                            m_phase_uid_,
                                            options().output_directory(),
                                            field_vector_map,
                                            value_rule,
                                            per_scene));
  } else {
    for (const auto& scene : scene_merge->original_scenes) {
      const auto keep = [&](Uid scenario_uid)
      {
        const auto it = scene_merge->scene_of_scenario.find(scenario_uid);
        return it != scene_merge->scene_of_scenario.end()
            && it->second == scene.uid;
      };
      FieldVectorMap scene_map;
      for (const auto& [key, fields] : field_vector_map) {
        FieldVector scene_fields;
        for (const auto& field : fields) {
          if (field.prelude == nullptr || field.prelude->scenario_uids.empty())
          {
            scene_fields.push_back(field);
            continue;
          }
          const auto& scenario_uids = field.prelude->scenario_uids;
          SparseEntries entries;
          for (const auto& entry : field.entries) {
            const auto slot = entry.first;
            if (slot < scenario_uids.size() && keep(scenario_uids[slot])) {
              entries.push_back(entry);
            }
          }
          if (!entries.empty()) {
            scene_fields.push_back(FieldEntry {
                .uid = field.uid,
                .entries = std::move(entries),
                .prelude = field.prelude,
                .dense = field.dense,
                .name = field.name,
            });
          }
        }
        if (!scene_fields.empty()) {
          scene_map.emplace(key, std::move(scene_fields));
        }
      }
      scene_tables.emplace_back(scene.uid,
                                create_tables(fmt,
                                              make_uid<Scene>(scene.uid),
                                              m_phase_uid_,
                                              options().output_directory(),
                                              scene_map,
                                              value_rule,
                                              per_scene));
    }
  }

  // `output_write_empty = false`: a stream without rows gets no file
  // (a Parquet file of a schema and a footer only, ~1 KB each); an
  // earlier run's file of the same leaf is removed instead.  The
  // per_scene sink applies the same rule per scene file.
  if (!per_scene && !encoding.write_empty) {
    for (auto& [scene_uid, tables] : scene_tables) {
      std::erase_if(tables,
                    [&](const auto& path_table)
                    {
                      const auto& [path, table] = path_table;
                      if (table->num_rows() > 0) {
                        return false;
                      }
                      clear_other_layout_leaves(fmt, path, /*per_scene=*/false);
                      std::ignore = remove_stale_output_leaf(fmt, path);
                      if (fmt == "parquet") {
                        // the `phase=<P>` directory, only when now empty
                        std::error_code ec;
                        std::filesystem::remove(path.parent_path(), ec);
                      }
                      return true;
                    });
    }
  }

  SPDLOG_DEBUG(
      "  Writing output tables of {} scene(s) to '{}' "
      "(scene={}, phase={}, format={}, compression={}, layout={})",
      scene_tables.size(),
      options().output_directory(),
      m_scene_uid_,
      m_phase_uid_,
      fmt,
      zfmt,
      per_scene ? "per_scene" : "per_phase");

  if (per_scene) {
    // Hand the tables to the run's sink: it writes them as this phase's
    // row group once every earlier phase of the scene is written.
    for (auto& [scene_uid, tables] : scene_tables) {
      std::vector<OutputShard> shards;
      shards.reserve(tables.size());
      for (auto& [path, table] : tables) {
        shards.push_back({.stem = std::move(path), .table = std::move(table)});
      }
      sink->add(scene_uid, Uid {m_phase_uid_}, std::move(shards));
    }
    return;
  }

  // Every file of the cell is written on the calling thread: the write-out
  // pool already runs one cell task per core.
  for (auto& [scene_uid, tables] : scene_tables) {
    for (const auto& [path, table] : tables) {
      SPDLOG_DEBUG("Writing table to '{}'", path.string());
      clear_other_layout_leaves(fmt, path, /*per_scene=*/false);
      if (const auto st = write_table(fmt, path, table, zfmt, encoding);
          !st.ok())
      {
        record_output_write_failure(path.string(), st.ToString());
      }
    }
  }
}

namespace
{

/// Stage inverse cost factors of one scene: @p icost (probability 1)
/// divided by the probability the scene's stage-level costs carry.
[[nodiscard]] stage_factor_matrix_t scene_weighted_icost(
    stage_factor_matrix_t icost, const SceneLP& scene)
{
  if (const double prob = scene.probability_factor(); prob > 0.0) {
    for (auto& factor : icost) {
      factor /= prob;
    }
  }
  return icost;
}

}  // namespace

OutputContext::OutputContext(const SystemContext& psc,
                             LinearInterface& linear_interface,
                             SceneUid scene_uid,
                             PhaseUid phase_uid,
                             bool is_continuous_phase)
    : sc(psc)
    , m_scene_uid_(scene_uid)
    , m_phase_uid_(phase_uid)
    , m_is_continuous_phase_(is_continuous_phase)
    , m_output_selection_(psc.options().write_out())
    , col_sol_span(linear_interface.get_col_sol())
    , col_cost_span(linear_interface.get_col_cost())
    , row_dual_span(linear_interface.get_row_dual())
    , m_declared_integer_cols_(linear_interface.declared_integer_cols())
    , col_cost_scale_types(linear_interface.col_cost_scale_types())
    , row_cost_scale_types(linear_interface.row_cost_scale_types())
    , stb_prelude(make_prelude(psc.stb_uids()))
    , st_prelude(make_prelude(psc.st_uids()))
    , t_prelude(make_prelude(psc.t_uids()))
    , m_stage_factors_(
          scene_weighted_icost(psc.stage_icost_factors(), cell_scene()))
    , m_stage_factors_no_duration_(scene_weighted_icost(
          psc.stage_icost_factors_no_duration(), cell_scene()))
{
  // Pre-reserve buckets for field_vector_map: a typical cell emits
  // ~150 unique (class, fname, sname) keys on the large hydrothermal case (20+
  // element classes × ~7 fields/class).  Reserving up-front avoids ~4-5
  // incremental rehashes on the per-cell insertions.  Kept as
  // `unordered_map` (not flat_map) because downstream write_out
  // iterates keys in any order.
  constexpr std::size_t map_reserve_size = 256;
  map_reserve(field_vector_map, map_reserve_size);
}

OutputContext::OutputContext(const SystemContext& psc,
                             LinearInterface& linear_interface,
                             SceneUid scene_uid,
                             PhaseUid phase_uid,
                             bool is_continuous_phase,
                             OutputPlan& plan)
    : sc(psc)
    , m_scene_uid_(scene_uid)
    , m_phase_uid_(phase_uid)
    , m_is_continuous_phase_(is_continuous_phase)
    , m_output_selection_(psc.options().write_out())
    // No value spans: the LP is not solved yet, and under a deferred
    // initial load (low_memory) the backend does not exist.  The integer
    // list and scale types may not be loaded either; the plan records
    // references and resolves them at replay.
    , m_declared_integer_cols_(linear_interface.declared_integer_cols())
    , col_cost_scale_types(linear_interface.col_cost_scale_types())
    , row_cost_scale_types(linear_interface.row_cost_scale_types())
    , stb_prelude(make_prelude(psc.stb_uids()))
    , st_prelude(make_prelude(psc.st_uids()))
    , t_prelude(make_prelude(psc.t_uids()))
    , m_stage_factors_(
          scene_weighted_icost(psc.stage_icost_factors(), cell_scene()))
    , m_stage_factors_no_duration_(scene_weighted_icost(
          psc.stage_icost_factors_no_duration(), cell_scene()))
    , m_capture_(&plan)
{
}

const SceneLP& OutputContext::cell_scene() const noexcept
{
  return sc.get().system().scene();
}

const PhaseLP& OutputContext::cell_phase() const noexcept
{
  return sc.get().system().phase();
}

std::uint32_t OutputContext::capture_key(std::string_view cname,
                                         std::string_view fname,
                                         std::string_view sname)
{
  auto& plan = *m_capture_;
  const ClassFieldName probe {cname, fname, sname};
  if (const auto it = m_capture_keys_.find(probe); it != m_capture_keys_.end())
  {
    return it->second;
  }
  const auto index = static_cast<std::uint32_t>(plan.keys.size());
  const auto& owned = plan.keys.emplace_back(std::array<std::string, 3> {
      std::string {cname},
      std::string {fname},
      std::string {sname},
  });
  // Key the interning map by the OWNED strings (stable in the deque).
  m_capture_keys_.emplace(ClassFieldName {owned[0], owned[1], owned[2]}, index);
  return index;
}

void OutputContext::capture_identity(OutputPlan::Stream& stream, const Id& id)
{
  // Same rules as `make_field_entry`.
  const Uid uid = get_uid(id);
  auto& plan = *m_capture_;
  const auto add_name = [&](std::string label)
  {
    stream.name = static_cast<std::uint32_t>(plan.names.size());
    plan.names.push_back(std::move(label));
  };
  stream.uid = Uid {-1};
  if (uid >= 0) {
    stream.uid = uid;
  } else if (options().use_uid_fname()) {
    add_name(as_label<':'>("uid", uid));
  } else {
    add_name(as_label<':'>(get_name(id), uid));
  }
}

void OutputContext::capture_constant(std::string_view cname,
                                     std::string_view fname,
                                     std::string_view sname,
                                     const Id& id,
                                     const SparseEntries& entries,
                                     const PreludeUids* prelude)
{
  auto& plan = *m_capture_;
  OutputPlan::Stream stream {};
  stream.key = capture_key(cname, fname, sname);
  capture_identity(stream, id);
  stream.source = OutputPlan::Source::constant;
  stream.prelude = prelude_kind_of(prelude);
  stream.begin = static_cast<std::uint32_t>(plan.slots.size());
  stream.aux_begin = static_cast<std::uint32_t>(plan.values.size());
  for (const auto& [slot, value] : entries) {
    plan.slots.push_back(slot);
    plan.values.push_back(value);
  }
  stream.end = static_cast<std::uint32_t>(plan.slots.size());
  plan.streams.push_back(stream);
}

void OutputContext::replay(const OutputPlan& plan, std::size_t type_index)
{
  const auto& seg = plan.types[type_index];
  const auto& helper = sc.get();
  const bool dense_option = options().output_dense_integer();
  for (auto si = seg.stream_begin; si < seg.stream_end; ++si) {
    const auto& st = plan.streams[si];
    const ScaledView* span = nullptr;
    switch (st.source) {
      case OutputPlan::Source::col_sol:
        span = &col_sol_span;
        break;
      case OutputPlan::Source::col_cost:
        span = &col_cost_span;
        break;
      case OutputPlan::Source::row_dual:
        span = &row_dual_span;
        break;
      case OutputPlan::Source::constant:
        break;
    }
    // `add_field` emits nothing over an empty value span (no duals / rc
    // under the dual-recovery bail).
    if (span != nullptr && span->empty()) {
      continue;
    }

    const block_factor_matrix_t* block_f = nullptr;
    const scenario_stage_factor_matrix_t* ss_f = nullptr;
    const stage_factor_matrix_t* stage_f = nullptr;
    const auto scale_type = [&]
    {
      return detail::cost_scale_type_at(
          st.scale_ref_is_col ? col_cost_scale_types : row_cost_scale_types,
          Index {st.scale_ref});
    };
    switch (st.factor_mode) {
      case OutputPlan::FactorMode::none:
        break;
      case OutputPlan::FactorMode::block_power:
        block_f = &helper.block_icost_factors();
        break;
      case OutputPlan::FactorMode::block_discount:
        block_f = &helper.block_discount_icost_factors();
        break;
      case OutputPlan::FactorMode::family_block:
        block_f = &block_factor_for(scale_type());
        break;
      case OutputPlan::FactorMode::family_ss:
        ss_f = &ss_factor_for(scale_type());
        break;
      case OutputPlan::FactorMode::family_stage:
        stage_f = &stage_factor_for(scale_type());
        break;
    }
    if (block_f != nullptr && block_f->empty()) {
      block_f = nullptr;
    }
    if (ss_f != nullptr && ss_f->empty()) {
      ss_f = nullptr;
    }
    if (stage_f != nullptr && stage_f->empty()) {
      stage_f = nullptr;
    }

    const auto n = static_cast<std::size_t>(st.end - st.begin);
    SparseEntries entries;
    entries.reserve(n);
    for (std::size_t k = 0; k < n; ++k) {
      const auto slot = plan.slots[st.begin + k];
      double value = 0.0;
      if (span == nullptr) {
        value = plan.values[st.aux_begin + k];
      } else if (st.sum) {
        const auto start =
            static_cast<std::size_t>(plan.refs[st.aux_begin + k]);
        const auto stop = k + 1 < n
            ? static_cast<std::size_t>(plan.refs[st.aux_begin + k + 1])
            : static_cast<std::size_t>(st.sum_end);
        double sum = 0.0;
        for (auto c = start; c < stop; ++c) {
          sum += (*span)[static_cast<std::size_t>(plan.sum_cols[c])];
        }
        value = sum;
      } else {
        value = (*span)[static_cast<std::size_t>(plan.refs[st.aux_begin + k])];
      }
      // Constants were recorded with their (fixed) factor applied.
      if (span != nullptr) {
        if (block_f != nullptr) {
          const auto c = helper.decode_block_slot(slot);
          value = value * (*block_f)[c.si][c.stage_pos][c.bi];
        } else if (ss_f != nullptr) {
          const auto [s, t] = helper.decode_stage_slot(slot);
          value = value * (*ss_f)[s][t];
        } else if (stage_f != nullptr) {
          value = value * (*stage_f)[slot];
        }
      }
      if (st.snap) {
        value = std::round(value);
      }
      entries.emplace_back(slot, value);
    }
    if (entries.empty()) {
      continue;
    }
    const bool dense = st.force_dense
        || (st.dense_ref >= 0 && !m_declared_integer_cols_.empty()
            && dense_option
            && std::ranges::binary_search(m_declared_integer_cols_,
                                          Index {st.dense_ref}));
    const auto& key = plan.keys[st.key];
    field_vector_map[ClassFieldName {key[0], key[1], key[2]}].push_back(
        FieldEntry {
            .uid = st.uid,
            .entries = std::move(entries),
            .prelude = prelude_of(st.prelude),
            .dense = dense,
            .name =
                st.name == OutputPlan::kNoName ? Name {} : plan.names[st.name],
        });
  }
}

// ── OutputSceneSink ───────────────────────────────────────────────────────

/// One open result file of the `per_scene` layout (Parquet or CSV).
struct OutputSceneSink::StreamWriter
{
  /// The final file name (`.gtseal` appended when sealed); the bytes go
  /// to its hidden staging sibling until `close(commit=true)`.
  std::string filename;
  StagedOutputStream staged;
#if GTOPT_USE_ARROW
  std::shared_ptr<arrow::Schema> schema;
  std::shared_ptr<arrow::io::OutputStream> file;  ///< hashed / sealed
  /// CSV codec: owned here because `compressed` keeps using it for the
  /// whole life of the file (one write per phase), not only in `Make`.
  std::unique_ptr<arrow::util::Codec> codec;
  std::shared_ptr<arrow::io::OutputStream> compressed;  ///< CSV codec
  std::unique_ptr<parquet::arrow::FileWriter> parquet;
  arrow::io::OutputStream* csv {nullptr};  ///< `compressed` or `file`
#else
  /// The long-table fields (schema comparison between phases).
  std::vector<Field> schema_fields;
  /// CSV codec of the file: none / zstd / gzip.
  TableCsvCodec csv_codec {TableCsvCodec::uncompressed};
  int csv_level {0};
  /// The header line went out with the first phase's rows.
  bool header_written {false};
#endif
  /// Parquet: close a row group once it holds this many rows (whole
  /// phases only); `<= 0` = one row group per `write` (per phase).
  std::int64_t row_group_rows {0};
  /// Rows / Arrow bytes written into the open buffered row group.
  std::int64_t rg_rows {0};
  std::int64_t rg_bytes {0};
  /// The open row group reached `row_group_rows`: the next phase starts
  /// a new one.
  bool rg_full {false};
  /// Row groups started in this file.
  std::size_t row_groups_started {0};

  StreamWriter() = default;
  StreamWriter(const StreamWriter&) = delete;
  StreamWriter& operator=(const StreamWriter&) = delete;
  StreamWriter(StreamWriter&&) = delete;
  StreamWriter& operator=(StreamWriter&&) = delete;
  /// A writer never closed (a failure, `discard`) leaves nothing behind.
  ~StreamWriter() { abandon(); }

  static auto open(std::string_view format,
                   std::string_view compression,
                   const std::filesystem::path& stem,
#if GTOPT_USE_ARROW
                   const std::shared_ptr<arrow::Schema>& schema,
#else
                   const std::shared_ptr<Schema>& schema,
#endif
                   std::span<const Uid> phase_uids,
                   const OutputEncoding& encoding)
#if GTOPT_USE_ARROW
      -> arrow::Result<std::unique_ptr<StreamWriter>>
#else
      -> std::expected<std::unique_ptr<StreamWriter>, std::string>
#endif
  {
    auto w = std::make_unique<StreamWriter>();
#if GTOPT_USE_ARROW
    w->schema = schema;
#else
    w->schema_fields = schema->fields();
#endif
    w->row_group_rows = encoding.row_group_rows;
    std::string ext;
#if GTOPT_USE_ARROW
    arrow::Compression::type csv_codec = arrow::Compression::UNCOMPRESSED;
#endif
    if (format == "parquet") {
#if GTOPT_USE_ARROW
      ext = ".parquet";
#else
      return std::unexpected(std::format(
          "'{}': Parquet output requires Arrow; this build has "
          "GTOPT_USE_ARROW=OFF (issue #1053).  Use output_format = 'csv'",
          stem.string()));
#endif
    } else if (compression == "zstd") {
      ext = ".csv.zst";
#if GTOPT_USE_ARROW
      csv_codec = arrow::Compression::ZSTD;
#else
      w->csv_codec = TableCsvCodec::zstd;
      w->csv_level = encoding.compression_level;
#endif
    } else if (compression == "gzip") {
      ext = ".csv.gz";
#if GTOPT_USE_ARROW
      csv_codec = arrow::Compression::GZIP;
#else
      w->csv_codec = TableCsvCodec::gzip;
      w->csv_level = encoding.compression_level;
#endif
    } else {
      ext = ".csv";
    }
    std::error_code ec;
    (void)sandbox_create_directories(stem.parent_path(), ec);
    if (ec) {
#if GTOPT_USE_ARROW
      return arrow::Status::IOError(
          std::format("cannot create '{}'", stem.parent_path().string()));
#else
      return std::unexpected(
          std::format("cannot create '{}'", stem.parent_path().string()));
#endif
    }
    // A rerun into the same directory: drop the per_phase leaves an
    // earlier run left for this (stream, scene), so a reader never sees
    // both layouts of one stream.
    clear_other_layout_leaves(format, stem, /*per_scene=*/true, phase_uids);
    auto opened = gtopt::open_staged_output_stream(stem.string() + ext);
    if (!opened) {
#if GTOPT_USE_ARROW
      return arrow::Status::IOError(opened.error());
#else
      return std::unexpected(std::move(opened.error()));
#endif
    }
    w->staged = std::move(*opened);
    w->filename = w->staged.path;
#if GTOPT_USE_ARROW
    w->file = w->staged.stream;
    // Any failure below: the destructor drops the staging file.
    if (format == "parquet") {
      ARROW_ASSIGN_OR_RAISE(
          w->parquet,
          parquet::arrow::FileWriter::Open(
              *schema,
              arrow::default_memory_pool(),
              w->file,
              make_parquet_props(compression,
                                 /*per_scene=*/true,
                                 encoding,
                                 output_value_is_float32(*schema))));
      return w;
    }
    w->csv = w->file.get();
    if (csv_codec != arrow::Compression::UNCOMPRESSED) {
      ARROW_ASSIGN_OR_RAISE(
          w->codec,
          arrow::util::Codec::Create(
              csv_codec,
              output_codec_level(csv_codec, encoding.compression_level)));
      ARROW_ASSIGN_OR_RAISE(
          w->compressed,
          arrow::io::CompressedOutputStream::Make(w->codec.get(), w->file));
      w->csv = w->compressed.get();
    }
    // the header line, also of a file that never gets a row
    ARROW_ASSIGN_OR_RAISE(const auto empty, arrow::Table::MakeEmpty(schema));
    ARROW_RETURN_NOT_OK(write_csv_stream(
        *empty, CsvStreamQuoting::text, /*header=*/true, *w->csv));
#endif
    return w;
  }

  /// Write @p table as ONE row group (Parquet) / its rows (CSV).
#if GTOPT_USE_ARROW
  [[nodiscard]] arrow::Status write(const arrow::Table& table)
  {
    if (!table.schema()->Equals(*schema, /*check_metadata=*/false)) {
      return arrow::Status::Invalid(
          std::format("schema changed between phases: '{}' vs '{}'",
                      table.schema()->ToString(),
                      schema->ToString()));
    }
    if (table.num_rows() == 0) {
      return arrow::Status::OK();
    }
    if (parquet) {
      if (row_group_rows <= 0) {
        ++row_groups_started;
        return parquet->WriteTable(table, table.num_rows());
      }
      // Buffered row group: the phases are appended until it holds at
      // least `row_group_rows` rows; the next phase then starts a new
      // one (closing this one), so a row group always holds whole
      // phases and the `phase` / `stage` statistics still prune.
      if (rg_rows == 0 || rg_full) {
        // Closes the full row group (its pages leave the memory).
        ARROW_RETURN_NOT_OK(parquet->NewBufferedRowGroup());
        ++row_groups_started;
        rg_rows = 0;
        rg_bytes = 0;
        rg_full = false;
      }
      arrow::TableBatchReader reader(table);
      std::shared_ptr<arrow::RecordBatch> batch;
      while (true) {
        ARROW_RETURN_NOT_OK(reader.ReadNext(&batch));
        if (batch == nullptr) {
          break;
        }
        ARROW_RETURN_NOT_OK(parquet->WriteRecordBatch(*batch));
      }
      rg_rows += table.num_rows();
      rg_bytes += arrow::util::TotalBufferSize(table);
      // Full: still buffered until the next phase or the footer closes
      // it, so it stays counted in `rg_rows` / `rg_bytes`.
      rg_full = rg_rows >= row_group_rows;
      return arrow::Status::OK();
    }
    return write_csv_stream(
        table, CsvStreamQuoting::text, /*header=*/false, *csv);
  }
#else
  /// Write @p table's rows (CSV): the header goes out with the first
  /// phase; each phase's text is one independently compressed member, so
  /// the concatenated `.csv.zst` / `.csv.gz` file decodes in sequence.
  [[nodiscard]] WriteStatus write(const Table& table)
  {
    if (table.schema()->fields() != schema_fields) {
      return WriteStatus::IOError("schema changed between phases");
    }
    if (table.num_rows() == 0) {
      return WriteStatus::OK();
    }
    std::string text;
    if (!header_written) {
      text = render_csv_table(table);
      header_written = true;
    } else {
      text = render_csv_rows(table);
    }
    if (csv_codec != TableCsvCodec::uncompressed) {
      auto compressed = compress_table_csv(text, csv_codec, csv_level);
      if (!compressed) {
        return WriteStatus::IOError(compressed.error());
      }
      text = std::move(*compressed);
    }
    if (auto w = staged.stream->write(text); !w) {
      return WriteStatus::IOError(w.error());
    }
    rg_rows += table.num_rows();
    rg_bytes += static_cast<std::int64_t>(text.size());
    return WriteStatus::OK();
  }
#endif

  /// Finish the file (Parquet footer, CSV codec frame) and close it.
  /// @p commit: rename it to its final name (every phase is in it);
  /// false keeps the complete-but-partial file under its hidden staging
  /// name (an interrupted write-out). On an error the
  /// caller abandons the writer.
#if GTOPT_USE_ARROW
  [[nodiscard]] arrow::Status close(bool commit)
  {
    if (parquet) {
      std::vector<std::string> keys {"gtopt.output_partition"};
      std::vector<std::string> values {"per_scene"};
      if (const auto id = active_manifest_id(); !id.empty()) {
        keys.emplace_back(RunManifest::metadata_key);
        values.emplace_back(id);
      }
      ARROW_RETURN_NOT_OK(parquet->AddKeyValueMetadata(
          arrow::KeyValueMetadata::Make(std::move(keys), std::move(values))));
      ARROW_RETURN_NOT_OK(parquet->Close());
    } else if (compressed && !compressed->closed()) {
      ARROW_RETURN_NOT_OK(compressed->Close());
    }
    if (!file->closed()) {
      ARROW_RETURN_NOT_OK(file->Close());
    }
    if (commit) {
      // fsync only under `output_fsync = all` (bulk result stream)
      if (auto done = fio::commit_staged(staged, fio::FileClass::bulk); !done) {
        return arrow::Status::IOError(done.error().message());
      }
    } else if (fio::keep_partial_outputs()) {
      // `keep_partial_outputs = true`: the complete-but-partial file
      // stays under its hidden staging name
      if (auto kept = keep_staged_output(staged); !kept) {
        return arrow::Status::IOError(kept.error());
      }
    } else {
      // default: an interrupted file leaves no trace
      abandon_staged_output(staged);
    }
    staged.staging.clear();  // committed, kept or removed
    return arrow::Status::OK();
  }
#else
  [[nodiscard]] WriteStatus close(bool commit)
  {
    if (auto c = staged.stream->close(); !c) {
      return WriteStatus::IOError(c.error());
    }
    if (commit) {
      // fsync only under `output_fsync = all` (bulk result stream)
      if (auto done = fio::commit_staged(staged, fio::FileClass::bulk); !done) {
        return WriteStatus::IOError(done.error().message());
      }
    } else if (fio::keep_partial_outputs()) {
      if (auto kept = keep_staged_output(staged); !kept) {
        return WriteStatus::IOError(kept.error());
      }
    } else {
      abandon_staged_output(staged);
    }
    staged.staging.clear();
    return WriteStatus::OK();
  }
#endif

  /// A failed stream: close without a footer and delete the staging
  /// file, so no partial file is left under any name.
  void abandon() noexcept
  {
    if (staged.staging.empty()) {
      return;
    }
#if GTOPT_USE_ARROW
    // Tear the writer chain down top-first, each layer exactly once: a
    // CompressedOutputStream left open would flush into the closed file
    // in its destructor ("Invalid operation on closed file").
    csv = nullptr;
    if (compressed && !compressed->closed()) {
      std::ignore = compressed->Abort();
    }
    compressed.reset();
    parquet.reset();  // may write a footer: the file is deleted below
#else
    if (staged.stream && !staged.stream->closed()) {
      staged.stream->abort();
    }
#endif
    abandon_staged_output(staged);
    staged.staging.clear();
  }
};

/// One (scene, stream) file of the `per_scene` layout and its queue of
/// phase tables.  `writer` and the encoding are touched only by the thread
/// that set `flushing` (one writer per file, phases in order).
struct OutputSceneSink::FileQueue
{
  std::filesystem::path stem;
  std::vector<std::vector<ArrowTable>> tables;  ///< per phase index
  std::size_t next {0};  ///< first phase index not yet written
  bool flushing {false};
  bool scheduled {false};  ///< handed to the flush executor, not yet run
  bool failed {false};
  bool closed {false};
  /// `output_write_empty = false`: the stale file of an earlier run was
  /// removed (once, at this stream's first empty phase).
  bool stale_cleared {false};
  std::unique_ptr<StreamWriter> writer;
};

/// The cells of one (original) scene: per phase index, whether the cell
/// is done, how many of its tables still wait, and its pending state.
struct OutputSceneSink::Scene
{
  std::vector<std::uint8_t> done;
  std::vector<std::size_t> unwritten;
  std::vector<std::uint8_t> counted;  ///< counted in m_pending_
  std::vector<std::uint8_t> buffered;  ///< counted in m_buffered_
  std::vector<std::uint8_t> retired;  ///< written: no longer pending
  /// When each phase's cell was marked done (queue-time statistics).
  std::vector<std::chrono::steady_clock::time_point> done_at;
  std::map<std::string, std::unique_ptr<FileQueue>> files;
  /// `finish` marked a phase done that no cell finished: the scene's
  /// files are partial and are not renamed to their final names.
  bool incomplete {false};
};

OutputSceneSink::OutputSceneSink(
    std::string format,
    std::string compression,
    std::vector<Uid> phase_uids,
    std::unordered_map<Uid, std::vector<Uid>> scene_expansion,
    bool hold,
    OutputEncoding encoding)
    : m_format_(std::move(format))
    , m_compression_(std::move(compression))
    , m_encoding_(encoding)
    , m_phase_uids_(std::move(phase_uids))
    , m_scene_expansion_(std::move(scene_expansion))
    , m_hold_(hold)
{
  for (std::size_t i = 0; i < m_phase_uids_.size(); ++i) {
    m_phase_index_.emplace(m_phase_uids_[i], i);
  }
}

OutputSceneSink::~OutputSceneSink()
{
  finish();
}

void OutputSceneSink::set_write_observer(
    std::function<void(std::string_view)> observer)
{
  const std::scoped_lock lock {m_mutex_};
  m_write_observer_ = std::move(observer);
}

void OutputSceneSink::set_flush_executor(FlushExecutor executor)
{
  const std::scoped_lock lock {m_mutex_};
  m_flush_executor_ = std::move(executor);
}

auto OutputSceneSink::scene_locked(Uid scene_uid) -> Scene&
{
  auto& slot = m_scenes_[scene_uid];
  if (!slot) {
    const auto n = m_phase_uids_.size();
    slot = std::make_unique<Scene>();
    slot->done.assign(n, 0);
    slot->unwritten.assign(n, 0);
    slot->counted.assign(n, 0);
    slot->buffered.assign(n, 0);
    slot->retired.assign(n, 0);
    slot->done_at.assign(n, std::chrono::steady_clock::time_point {});
  }
  return *slot;
}

std::size_t OutputSceneSink::phase_index(Uid phase_uid) const
{
  const auto it = m_phase_index_.find(phase_uid);
  return it == m_phase_index_.end() ? m_phase_uids_.size() : it->second;
}

std::vector<Uid> OutputSceneSink::targets(Uid lp_scene_uid) const
{
  const auto it = m_scene_expansion_.find(lp_scene_uid);
  return it != m_scene_expansion_.end() ? it->second
                                        : std::vector<Uid> {lp_scene_uid};
}

void OutputSceneSink::count_pending_locked(Scene& sc, std::size_t idx)
{
  if (sc.counted[idx] != 0 || sc.retired[idx] != 0) {
    return;
  }
  sc.counted[idx] = 1;
  ++m_pending_;
  m_stats_.max_pending_cells = std::max(m_stats_.max_pending_cells, m_pending_);
}

void OutputSceneSink::retire_locked(Scene& sc, std::size_t idx)
{
  if (sc.done[idx] == 0 || sc.unwritten[idx] != 0 || sc.retired[idx] != 0) {
    return;
  }
  sc.retired[idx] = 1;
  if (sc.counted[idx] != 0) {
    sc.counted[idx] = 0;
    --m_pending_;
  }
  if (sc.buffered[idx] != 0) {
    sc.buffered[idx] = 0;
    --m_buffered_;
  }
  m_room_.notify_all();
}

void OutputSceneSink::begin_cell(Uid scene_uid, Uid phase_uid)
{
  const auto idx = phase_index(phase_uid);
  if (idx >= m_phase_uids_.size()) {
    return;
  }
  const std::scoped_lock lock {m_mutex_};
  for (const auto target : targets(scene_uid)) {
    count_pending_locked(scene_locked(target), idx);
  }
}

void OutputSceneSink::add(Uid scene_uid,
                          Uid phase_uid,
                          std::vector<OutputShard> shards)
{
  const auto idx = phase_index(phase_uid);
  if (idx >= m_phase_uids_.size()) {
    record_output_write_failure(
        std::format("scene {} phase {}", scene_uid, phase_uid),
        std::format("not a planning phase; {} table(s) dropped",
                    shards.size()));
    const std::scoped_lock lock {m_mutex_};
    m_stats_.dropped_tables += shards.size();
    return;
  }
  std::unique_lock lock {m_mutex_};
  auto& sc = scene_locked(scene_uid);
  if (sc.done[idx] != 0) {
    m_stats_.dropped_tables += shards.size();
    lock.unlock();
    record_output_write_failure(
        std::format("scene {} phase {}", scene_uid, phase_uid),
        std::format("{} table(s) arrived after the cell was done; dropped",
                    shards.size()));
    return;
  }
  count_pending_locked(sc, idx);
  for (auto& shard : shards) {
    if (!shard.table) {
      continue;
    }
    auto& fq = sc.files[shard.stem.string()];
    if (!fq) {
      fq = std::make_unique<FileQueue>();
      fq->stem = shard.stem;
      fq->tables.resize(m_phase_uids_.size());
    }
    if (fq->failed) {
      ++m_stats_.dropped_tables;  // a failed stream is never reopened
      continue;
    }
    fq->tables[idx].push_back(std::move(shard.table));
    ++sc.unwritten[idx];
  }
}

void OutputSceneSink::cell_done(Uid scene_uid, Uid phase_uid)
{
  const auto idx = phase_index(phase_uid);
  if (idx >= m_phase_uids_.size()) {
    return;
  }
  std::unique_lock lock {m_mutex_};
  std::vector<Scene*> marked;
  for (const auto target : targets(scene_uid)) {
    auto& sc = scene_locked(target);
    if (sc.done[idx] != 0) {
      continue;  // already done: idempotent
    }
    count_pending_locked(sc, idx);
    sc.done[idx] = 1;
    sc.done_at[idx] = std::chrono::steady_clock::now();
    if (sc.unwritten[idx] > 0) {
      sc.buffered[idx] = 1;
      ++m_buffered_;
      m_stats_.max_buffered_cells =
          std::max(m_stats_.max_buffered_cells, m_buffered_);
    }
    retire_locked(sc, idx);
    marked.push_back(&sc);
  }
  if (m_hold_) {
    return;
  }
  for (auto* sc : marked) {
    drain_locked(lock, sc);
  }
}

void OutputSceneSink::drain()
{
  std::unique_lock lock {m_mutex_};
  if (m_hold_) {
    return;
  }
  drain_locked(lock, nullptr);
}

bool OutputSceneSink::can_advance_locked(const Scene& sc,
                                         const FileQueue& fq) const
{
  const auto num_phases = m_phase_uids_.size();
  return !fq.flushing && !fq.scheduled && !fq.closed
      && (fq.next == num_phases || sc.done[fq.next] != 0);
}

bool OutputSceneSink::drain_locked(std::unique_lock<std::mutex>& lock,
                                   Scene* only)
{
  const auto for_scenes = [&](const auto& fn)
  {
    if (only != nullptr) {
      fn(*only);
    } else {
      for (auto& entry : m_scenes_) {
        fn(*entry.second);
      }
    }
  };
  bool any = false;
  if (!m_flush_executor_) {
    // Every ready file on the calling thread, one after the other; files
    // another thread is writing are skipped.  std::map iterators stay
    // valid while the lock is released inside `flush_file_locked`
    // (nothing is ever erased before `finish`).
    bool progress = true;
    while (progress) {
      progress = false;
      for_scenes(
          [&](Scene& sc)
          {
            for (auto it = sc.files.begin(); it != sc.files.end(); ++it) {
              if (can_advance_locked(sc, *it->second)) {
                flush_file_locked(lock, sc, *it->second);
                progress = true;
              }
            }
          });
      any = any || progress;
    }
    return any;
  }
  // `output_flush_parallel`: every ready file is claimed (`scheduled`)
  // under the lock; all but one go to the executor BEFORE the calling
  // thread writes the one it kept, so the files are written in parallel.
  using Job = std::pair<Scene*, FileQueue*>;
  for (;;) {
    std::vector<Job> ready;
    for_scenes(
        [&](Scene& sc)
        {
          for (auto& [key, fq] : sc.files) {
            if (can_advance_locked(sc, *fq)) {
              fq->scheduled = true;
              ++m_scheduled_;
              ready.emplace_back(&sc, fq.get());
            }
          }
        });
    if (ready.empty()) {
      return any;
    }
    any = true;
    std::vector<Job> local {ready.front()};
    if (ready.size() > 1) {
      m_stats_.flush_tasks += ready.size() - 1;
      const auto executor = m_flush_executor_;
      lock.unlock();
      for (const auto& job : std::span {ready}.subspan(1)) {
        bool accepted = false;
        try {
          accepted =
              executor([this, job] { run_flush_job(*job.first, *job.second); });
        } catch (...) {  // NOLINT(bugprone-empty-catch): run it here instead
        }
        if (!accepted) {
          local.push_back(job);
        }
      }
      lock.lock();
      m_stats_.flush_tasks -= local.size() - 1;
    }
    for (const auto& [sc, fq] : local) {
      fq->scheduled = false;
      --m_scheduled_;
      if (can_advance_locked(*sc, *fq)) {
        flush_file_locked(lock, *sc, *fq);
      }
    }
    m_room_.notify_all();
  }
}

void OutputSceneSink::run_flush_job(Scene& sc, FileQueue& fq) noexcept
{
  try {
    std::unique_lock lock {m_mutex_};
    // Same lock hold as the flush's `++m_writing_`: `finish` never sees
    // both counters at zero while this file is still to be written.
    fq.scheduled = false;
    --m_scheduled_;
    if (can_advance_locked(sc, fq)) {
      flush_file_locked(lock, sc, fq);
    }
    m_room_.notify_all();
  } catch (const std::exception& ex) {
    record_output_write_failure(fq.stem.string(), ex.what());
  } catch (...) {  // noexcept boundary of a pool task
    record_output_write_failure(fq.stem.string(), "unknown error");
  }
}

void OutputSceneSink::flush_file_locked(std::unique_lock<std::mutex>& lock,
                                        Scene& sc,
                                        FileQueue& fq)
{
  const auto num_phases = m_phase_uids_.size();
  fq.flushing = true;
  ++m_writing_;
  m_stats_.max_parallel_writes =
      std::max(m_stats_.max_parallel_writes, m_writing_);
  const auto observer = m_write_observer_;

  while (fq.next < num_phases && sc.done[fq.next] != 0) {
    const auto idx = fq.next++;
    auto tables = std::move(fq.tables[idx]);
    fq.tables[idx].clear();
    if (tables.empty()) {
      continue;
    }
    const auto taken = tables.size();
    bool failed = fq.failed;
    const bool had_writer = fq.writer != nullptr;
    std::size_t row_groups = 0;
    std::size_t errors = 0;
    std::size_t dropped = 0;
    using Clock = std::chrono::steady_clock;
    const auto seconds_since = [](Clock::time_point t0)
    { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    if (sc.done_at[idx] != Clock::time_point {}) {
      const auto queued = seconds_since(sc.done_at[idx]);
      m_stats_.queue_seconds += queued;
      m_stats_.max_queue_seconds = std::max(m_stats_.max_queue_seconds, queued);
    }
    double open_s = 0.0;
    double encode_s = 0.0;
    // Change of the rows / bytes held in this file's open row group.
    std::int64_t buf_rows_delta = 0;
    std::int64_t buf_bytes_delta = 0;
    std::size_t rg_started = 0;
    lock.unlock();
    // ── no lock held: open / encode / write this phase of the file ──
    for (const auto& table : tables) {
      if (failed) {
        ++dropped;
        continue;
      }
      if (!fq.writer && table->num_rows() == 0 && !m_encoding_.write_empty) {
        // No rows yet: the file is opened by the first phase that has
        // some; a stream empty in every phase leaves no file.  An
        // earlier run's file of this stream must not survive it.
        if (!fq.stale_cleared) {
          fq.stale_cleared = true;
          clear_other_layout_leaves(
              m_format_, fq.stem, /*per_scene=*/true, m_phase_uids_);
          std::ignore = remove_stale_output_leaf(m_format_, fq.stem);
        }
        continue;
      }
      if (!fq.writer) {
        const auto t_open = Clock::now();
        // A throw here (OOM, a filesystem error from the staging open)
        // is a failed stream, not a reason to corrupt the sink state:
        // the catch keeps the run going exactly like a bad Status.
        try {
          auto opened = StreamWriter::open(m_format_,
                                           m_compression_,
                                           fq.stem,
                                           table->schema(),
                                           m_phase_uids_,
                                           m_encoding_);
          open_s += seconds_since(t_open);
#if GTOPT_USE_ARROW
          if (!opened.ok()) {
            // Marked failed for the run: never reopened (a reopen would
            // truncate whatever an earlier phase wrote).
            record_output_write_failure(fq.stem.string(),
                                        opened.status().ToString());
#else
          if (!opened.has_value()) {
            record_output_write_failure(fq.stem.string(), opened.error());
#endif
            failed = true;
            ++errors;
            ++dropped;
            continue;
          }
          fq.writer = std::move(*opened);
        } catch (const std::exception& e) {
          open_s += seconds_since(t_open);
          record_output_write_failure(fq.stem.string(),
                                      std::format("exception: {}", e.what()));
          failed = true;
          ++errors;
          ++dropped;
          continue;
        } catch (...) {
          open_s += seconds_since(t_open);
          record_output_write_failure(fq.stem.string(), "exception: unknown");
          failed = true;
          ++errors;
          ++dropped;
          continue;
        }
      }
      if (observer) {
        observer(fq.writer->filename);
      }
      const auto t_write = Clock::now();
      const auto rows_before = fq.writer->rg_rows;
      const auto bytes_before = fq.writer->rg_bytes;
      const auto started_before = fq.writer->row_groups_started;
      // The write is Status-based, but an exception (OOM, a throw
      // from the encoding path) must not escape with the mutex unlocked
      // and fq.flushing / m_writing_ pending: the sink state would be
      // corrupt and finish()/discard() would hang.  It is a failed write.
      StreamStatus st = StreamStatus::OK();
      try {
        st = fq.writer->write(*table);
      } catch (const std::exception& e) {
        st = StreamStatus::IOError(std::format("exception: {}", e.what()));
      } catch (...) {
        st = StreamStatus::IOError("exception: unknown");
      }
      encode_s += seconds_since(t_write);
      buf_rows_delta += fq.writer->rg_rows - rows_before;
      buf_bytes_delta += fq.writer->rg_bytes - bytes_before;
      rg_started += fq.writer->row_groups_started - started_before;
      if (!st.ok()) {
        record_output_write_failure(fq.writer->filename, st.ToString());
        failed = true;
        ++errors;
        ++dropped;
      } else if (table->num_rows() > 0) {
        ++row_groups;
      }
    }
    tables.clear();
    // A failed stream leaves no file at all: the staging file is deleted
    // now, never finished with a footer.
    bool abandoned = false;
    if (failed && fq.writer) {
      buf_rows_delta -= fq.writer->rg_rows;
      buf_bytes_delta -= fq.writer->rg_bytes;
      fq.writer->abandon();
      fq.writer.reset();
      abandoned = true;
    }
    lock.lock();
    // A full row group stays counted until the next phase or the
    // footer closes it (the writer holds its pages until then).
    m_rg_buffer_rows_ += buf_rows_delta;
    m_rg_buffer_bytes_ += buf_bytes_delta;
    m_stats_.max_row_group_buffer_rows =
        std::max(m_stats_.max_row_group_buffer_rows, m_rg_buffer_rows_);
    m_stats_.max_row_group_buffer_bytes =
        std::max(m_stats_.max_row_group_buffer_bytes, m_rg_buffer_bytes_);
    m_stats_.file_row_groups += rg_started;
    if (!had_writer && (fq.writer || abandoned)) {
      ++m_stats_.files;
      ++m_open_files_;
      m_stats_.max_open_files =
          std::max(m_stats_.max_open_files, m_open_files_);
    }
    if (abandoned) {
      --m_open_files_;
    }
    if (failed && !fq.failed) {
      fq.failed = true;
      ++m_stats_.failed_streams;
    }
    m_stats_.row_groups += row_groups;
    m_stats_.open_seconds += open_s;
    m_stats_.encode_seconds += encode_s;
    m_stats_.errors += errors;
    m_stats_.dropped_tables += dropped;
    sc.unwritten[idx] -= std::min(sc.unwritten[idx], taken);
    retire_locked(sc, idx);
  }

  if (fq.next == num_phases && !fq.closed) {
    fq.closed = true;
    if (auto writer = std::move(fq.writer); writer) {
      // Only a file whose every phase was really written gets its final
      // name; a scene that `finish` had to cut short (a fast stop, a cell
      // never finished) keeps it under the hidden staging name.
      const bool commit = !sc.incomplete;
      m_rg_buffer_rows_ -= writer->rg_rows;
      m_rg_buffer_bytes_ -= writer->rg_bytes;
      lock.unlock();
      const auto t_close = std::chrono::steady_clock::now();
      // close() is Status-based, but an exception escaping here would
      // leave the lock open and m_writing_ pending — finish() and
      // discard() would hang on the corrupted counters.
      auto st = StreamStatus::OK();
      try {
        st = writer->close(commit);
      } catch (const std::exception& e) {
        st = StreamStatus::IOError(std::format("exception: {}", e.what()));
      } catch (...) {
        st = StreamStatus::IOError("exception: unknown");
      }
      const auto close_s = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - t_close)
                               .count();
      std::string kept;
      if (!st.ok()) {
        record_output_write_failure(writer->filename, st.ToString());
        writer->abandon();
      } else if (!commit) {
        kept = staging_path_of(writer->filename).string();
        // listed in the log and the manifest whether kept or removed
        record_partial_output(fio::keep_partial_outputs() ? kept
                                                          : writer->filename
                                      + " (incomplete, removed)");
      }
      writer.reset();
      lock.lock();
      --m_open_files_;
      m_stats_.close_seconds += close_s;
      if (!st.ok()) {
        ++m_stats_.errors;
      } else if (!kept.empty()) {
        ++m_stats_.partial_files;
      }
    }
  }
  fq.flushing = false;
  --m_writing_;
  m_room_.notify_all();
}

void OutputSceneSink::wait_for_room(std::size_t cap)
{
  const auto limit = std::max<std::size_t>(cap, 1);
  std::unique_lock lock {m_mutex_};
  const auto room = [&] { return m_pending_ < limit || m_finished_; };
  if (room()) {
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  m_room_.wait(lock, room);
  ++m_stats_.wait_blocks;
  m_stats_.wait_seconds +=
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
}

std::size_t OutputSceneSink::pending_cells() const
{
  const std::scoped_lock lock {m_mutex_};
  return m_pending_;
}

std::size_t OutputSceneSink::max_streams_per_scene() const
{
  const std::scoped_lock lock {m_mutex_};
  std::size_t out = 0;
  for (const auto& [uid, sc] : m_scenes_) {
    out = std::max(out, sc->files.size());
  }
  return out;
}

void OutputSceneSink::release(bool drain)
{
  std::unique_lock lock {m_mutex_};
  m_hold_ = false;
  if (drain) {
    std::ignore = drain_locked(lock, nullptr);
  }
}

void OutputSceneSink::discard() noexcept
{
  std::size_t open_count = 0;
  try {
    std::unique_lock lock {m_mutex_};
    m_room_.wait(lock, [this] { return m_writing_ == 0 && m_scheduled_ == 0; });
    std::vector<std::unique_ptr<StreamWriter>> open;
    for (auto& [uid, sc] : m_scenes_) {
      for (auto& [key, fq] : sc->files) {
        for (auto& tables : fq->tables) {
          m_stats_.dropped_tables += tables.size();
          tables.clear();
        }
        fq->closed = true;
        if (fq->writer) {
          open.push_back(std::move(fq->writer));
        }
      }
      std::ranges::fill(sc->unwritten, std::size_t {0});
      std::ranges::fill(sc->counted, std::uint8_t {0});
      std::ranges::fill(sc->buffered, std::uint8_t {0});
      std::ranges::fill(sc->retired, std::uint8_t {1});
      std::ranges::fill(sc->done, std::uint8_t {1});
    }
    m_pending_ = 0;
    m_buffered_ = 0;
    m_hold_ = false;
    m_finished_ = true;
    m_room_.notify_all();
    lock.unlock();
    // Dropped output leaves no file behind.
    for (auto& writer : open) {
      writer->abandon();
    }
    open_count = open.size();
    open.clear();
    const std::scoped_lock relock {m_mutex_};
    m_open_files_ -= std::min(m_open_files_, open_count);
  } catch (const std::exception& ex) {
    record_output_write_failure("per-scene output files", ex.what());
  } catch (...) {  // noexcept boundary
    record_output_write_failure("per-scene output files", "unknown error");
  }
}

void OutputSceneSink::finish() noexcept
{
  try {
    const auto start = std::chrono::steady_clock::now();
    std::unique_lock lock {m_mutex_};
    if (m_finished_) {
      return;
    }
    m_hold_ = false;
    // Every remaining phase in order: cells never marked done (an
    // exception between `add` and `cell_done`, an unsolved cell) are
    // written with whatever they queued.
    for (auto& [uid, sc] : m_scenes_) {
      for (std::size_t idx = 0; idx < sc->done.size(); ++idx) {
        if (sc->done[idx] == 0) {
          sc->done[idx] = 1;
          sc->done_at[idx] = start;
          sc->incomplete = true;  // its files keep the staging name
          retire_locked(*sc, idx);
        }
      }
    }
    // A file another thread is still writing (or a handed-off flush not
    // run yet) finishes its run first; repeat until nothing is left.
    const auto idle = [this] { return m_writing_ == 0 && m_scheduled_ == 0; };
    for (;;) {
      m_room_.wait(lock, idle);
      if (!drain_locked(lock, nullptr)) {
        break;
      }
    }
    m_room_.wait(lock, idle);
    m_finished_ = true;
    m_stats_.finish_seconds +=
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    m_room_.notify_all();
  } catch (const std::exception& ex) {
    record_output_write_failure("per-scene output files", ex.what());
  } catch (...) {  // noexcept boundary
    record_output_write_failure("per-scene output files", "unknown error");
  }
}

OutputSceneSinkStats OutputSceneSink::stats() const
{
  const std::scoped_lock lock {m_mutex_};
  return m_stats_;
}

}  // namespace gtopt
