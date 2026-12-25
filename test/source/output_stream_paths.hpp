/**
 * @file      output_stream_paths.hpp
 * @brief     Layout-agnostic paths / rows of the result streams in tests
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt writes every result stream `<Class>/<field>_<kind>` in one of two
 * layouts (`output_partition`):
 *
 *  - `per_scene` (default): Parquet `<dataset>/scene=<S>/part.parquet`,
 *    CSV `<stem>_s<S>.csv[.gz|.zst]`, the rows of every phase in one file
 *    (one row group per phase, phase order) with an int32 `phase` column
 *    last;
 *  - `per_phase`: Parquet `<dataset>/scene=<S>/phase=<P>/part.parquet`,
 *    CSV `<stem>_s<S>_p<P>.csv[.gz|.zst]`, no `phase` column.
 *
 * Tests that read a stream for one (scene, phase) resolve the file with
 * these helpers (per_phase first, then per_scene) and keep only that
 * phase's rows with `osp_phase_rows`, so they pass under either layout.
 * Helper names carry the `osp_` prefix (unity builds).
 *
 * This header is meant for inclusion in test .cpp files only.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif

namespace gtopt::test
{

/// True when the CSV output stem @p stem (no extension) exists as
/// `.csv`, `.csv.gz` or `.csv.zst`.
[[nodiscard]] inline bool osp_csv_stem_exists(const std::filesystem::path& stem)
{
  return std::ranges::any_of(
      std::array<const char*, 3> {".csv", ".csv.gz", ".csv.zst"},
      [&stem](const char* ext)
      {
        auto file = stem;
        file += ext;
        return std::filesystem::exists(file);
      });
}

/// CSV shard stem (no extension) of stream @p stem (`<dir>/<field>_<kind>`)
/// for (@p scene, @p phase): `<stem>_s<S>_p<P>` when that shard exists
/// (per_phase), else `<stem>_s<S>` (per_scene; may not exist either).
[[nodiscard]] inline std::filesystem::path osp_csv_shard_stem(
    const std::filesystem::path& stem, int scene = 0, int phase = 0)
{
  auto per_phase = stem;
  per_phase += std::format("_s{}_p{}", scene, phase);
  if (osp_csv_stem_exists(per_phase)) {
    return per_phase;
  }
  auto per_scene = stem;
  per_scene += std::format("_s{}", scene);
  return per_scene;
}

/// Plain `.csv` shard FILE of stream @p stem for (@p scene, @p phase),
/// either layout (see `osp_csv_shard_stem`).
[[nodiscard]] inline std::filesystem::path osp_csv_shard_file(
    const std::filesystem::path& stem, int scene = 0, int phase = 0)
{
  auto file = osp_csv_shard_stem(stem, scene, phase);
  file += ".csv";
  return file;
}

/// True when a CSV shard of stream @p stem exists for (@p scene,
/// @p phase) in either layout (any compression).
[[nodiscard]] inline bool osp_csv_shard_exists(
    const std::filesystem::path& stem, int scene = 0, int phase = 0)
{
  return osp_csv_stem_exists(osp_csv_shard_stem(stem, scene, phase));
}

/// Parquet leaf stem (no extension, as `parquet_read_table` takes it) of
/// the dataset directory @p dataset_dir (`<dir>/<field>_<kind>.parquet`)
/// for (@p scene, @p phase): `scene=<S>/phase=<P>/part` when it exists
/// (per_phase), else `scene=<S>/part` (per_scene).
[[nodiscard]] inline std::filesystem::path osp_parquet_leaf_stem(
    const std::filesystem::path& dataset_dir, int scene = 0, int phase = 0)
{
  const auto scene_dir = dataset_dir / std::format("scene={}", scene);
  const auto per_phase = scene_dir / std::format("phase={}", phase) / "part";
  auto per_phase_file = per_phase;
  per_phase_file += ".parquet";
  if (std::filesystem::exists(per_phase_file)) {
    return per_phase;
  }
  return scene_dir / "part";
}

/// The `.parquet` leaf FILE of @p dataset_dir for (@p scene, @p phase),
/// either layout (see `osp_parquet_leaf_stem`).
[[nodiscard]] inline std::filesystem::path osp_parquet_leaf(
    const std::filesystem::path& dataset_dir, int scene = 0, int phase = 0)
{
  auto file = osp_parquet_leaf_stem(dataset_dir, scene, phase);
  file += ".parquet";
  return file;
}

#if GTOPT_USE_ARROW
/// Integer value of row @p i of an int32 / int64 chunk (the `phase`
/// column: int32 in Parquet, int64 when Arrow's CSV reader infers it).
[[nodiscard]] inline std::optional<std::int64_t> osp_int_at(
    const std::shared_ptr<arrow::Array>& chunk, std::int64_t i)
{
  if (!chunk || chunk->IsNull(i)) {
    return std::nullopt;
  }
  switch (chunk->type_id()) {
    case arrow::Type::INT32:
      return std::static_pointer_cast<arrow::Int32Array>(chunk)->Value(i);
    case arrow::Type::INT64:
      return std::static_pointer_cast<arrow::Int64Array>(chunk)->Value(i);
    default:
      return std::nullopt;
  }
}

/// The rows of @p table that belong to phase @p phase.  A table without a
/// `phase` column (per_phase file) is returned unchanged; a per_scene
/// table is sliced to the rows of that phase (they are contiguous: one
/// row group per phase, written in phase order), with the `phase` column
/// kept.  No row of that phase gives an empty slice.
[[nodiscard]] inline std::shared_ptr<arrow::Table> osp_phase_rows(
    const std::shared_ptr<arrow::Table>& table, int phase)
{
  if (!table) {
    return table;
  }
  const auto column = table->GetColumnByName("phase");
  if (!column) {
    return table;
  }
  std::int64_t first = -1;
  std::int64_t last = -1;
  std::int64_t offset = 0;
  for (const auto& chunk : column->chunks()) {
    for (std::int64_t i = 0; i < chunk->length(); ++i) {
      if (osp_int_at(chunk, i).value_or(-1) == phase) {
        if (first < 0) {
          first = offset + i;
        }
        last = offset + i;
      }
    }
    offset += chunk->length();
  }
  if (first < 0) {
    return table->Slice(0, 0);
  }
  return table->Slice(first, last - first + 1);
}

/// @p table without its `phase` column (unchanged when it has none):
/// compares a per_scene slice with a per_phase file.
[[nodiscard]] inline std::shared_ptr<arrow::Table> osp_drop_phase_column(
    const std::shared_ptr<arrow::Table>& table)
{
  if (!table) {
    return table;
  }
  const auto idx = table->schema()->GetFieldIndex("phase");
  if (idx < 0) {
    return table;
  }
  auto dropped = table->RemoveColumn(idx);
  return dropped.ok() ? *dropped : table;
}

#endif  // GTOPT_USE_ARROW

}  // namespace gtopt::test
