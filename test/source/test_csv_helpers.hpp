/**
 * @file      test_csv_helpers.hpp
 * @brief     Shared CSV output-reading helpers for integration tests
 * @date      2026-04-17
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides helpers to read single-row CSV output tables produced by
 * PlanningLP::write_out().  Arrow's CSV reader auto-detects column types,
 * so integer values (e.g. "250") become int64 columns, not double.
 * The helpers handle both cases transparently.
 *
 * This header is meant for inclusion in test .cpp files only.
 */

#pragma once

#include <filesystem>
#include <format>
#include <memory>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/csv_table_writer.hpp>

#include "output_stream_paths.hpp"

namespace gtopt::test_helpers
{

/// Extract the value at row @p i from an Arrow chunk as double (handles the
/// double / float / int64 / int32 column types Arrow's CSV reader
/// auto-detects).
inline auto chunk_value_at(const ArrowArray& chunk, int64_t i) -> double
{
  if (!chunk || i < 0 || i >= chunk->length()) {
    return 0.0;
  }
#if GTOPT_USE_ARROW
  switch (chunk->type_id()) {
    case arrow::Type::DOUBLE:
      return std::static_pointer_cast<arrow::DoubleArray>(chunk)->Value(i);
    case arrow::Type::FLOAT:
      return static_cast<double>(
          std::static_pointer_cast<arrow::FloatArray>(chunk)->Value(i));
    case arrow::Type::INT64:
      return static_cast<double>(
          std::static_pointer_cast<arrow::Int64Array>(chunk)->Value(i));
    case arrow::Type::INT32:
      return static_cast<double>(
          std::static_pointer_cast<arrow::Int32Array>(chunk)->Value(i));
    default:
      return 0.0;
  }
#else
  switch (chunk->type()) {
    case ColumnType::float64:
      return static_cast<const DoubleArray&>(*chunk).value(i);
    case ColumnType::float32:
      return static_cast<double>(
          static_cast<const FloatArray&>(*chunk).value(i));
    case ColumnType::int64:
      return static_cast<double>(
          static_cast<const Int64Array&>(*chunk).value(i));
    case ColumnType::int32:
      return static_cast<double>(
          static_cast<const Int32Array&>(*chunk).value(i));
    default:
      return 0.0;
  }
#endif
}

/// Read per-uid values for uid 1..count from a LONG-layout output table
/// (columns `scenario, stage, block, uid, value`).  The first row seen for
/// each uid wins, and uids with no row resolve to 0 — long output drops exact
/// zeros, so an all-zero field is a header-only (or unwritten) table that
/// reads back as every uid == 0.  Intended for single-period OPF cases.
///
/// Output tables are read with the general `read_csv_output_table` (not
/// the strict numeric INPUT reader `csv_read_table`): a header-only CSV
/// reads back as an empty table, i.e. every uid == 0.
inline auto read_uid_values_long(const std::filesystem::path& path, int count)
    -> std::vector<double>
{
  std::vector<double> out(static_cast<std::size_t>(count), 0.0);

  auto tbl = read_csv_output_table(path);
  if (!tbl.has_value()) {
    // Scene 0, phase 0 shard of either output layout: `_s0_p0`
    // (per_phase) or `_s0` (per_scene, phase 0's rows only).
    tbl = read_csv_output_table(gtopt::test::osp_csv_shard_stem(path));
#if GTOPT_USE_ARROW
    if (tbl.has_value()) {
      tbl = gtopt::test::osp_phase_rows(*tbl, 0);
    }
#endif
  }
  if (!tbl.has_value()) {
    return out;  // unwritten dataset → every uid is 0
  }
  const auto table = tbl.value_or(nullptr);
  if (!table) {
    return out;
  }

  auto uid_col = table->GetColumnByName("uid");
  auto val_col = table->GetColumnByName("value");
  if (!uid_col || !val_col || uid_col->num_chunks() == 0
      || val_col->num_chunks() == 0)
  {
    return out;
  }
  const auto uchunk = uid_col->chunk(0);
  const auto vchunk = val_col->chunk(0);
  std::vector<bool> seen(static_cast<std::size_t>(count) + 1, false);
  const int64_t n = std::min(uchunk->length(), vchunk->length());
  for (int64_t i = 0; i < n; ++i) {
    const auto uid = static_cast<int>(chunk_value_at(uchunk, i));
    if (uid < 1 || uid > count || seen[static_cast<std::size_t>(uid)]) {
      continue;
    }
    seen[static_cast<std::size_t>(uid)] = true;
    out[static_cast<std::size_t>(uid - 1)] = chunk_value_at(vchunk, i);
  }
  return out;
}

}  // namespace gtopt::test_helpers
