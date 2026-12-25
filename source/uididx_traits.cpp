/**
 * @file      uididx_traits.cpp
 * @brief     UID-to-index builders of uididx_traits.hpp
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Out of the header so that uididx_traits.hpp (reached by every LP element
 * through the schedule traits) needs neither the full Arrow API nor
 * simulation_lp.hpp.  All functions are members of explicit
 * specializations, i.e. ordinary functions.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/fmap.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/map_reserve.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/uididx_traits.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

#if GTOPT_USE_ARROW
static_assert(
    std::is_same_v<arrow::CTypeTraits<Uid>::ArrayType, arrow::Int32Array>,
    "UidColumn::make_uid_column returns the Uid column's Arrow array type");
#endif

namespace
{

/// Per-uid (key -> row) submaps of a long table, the result of every
/// `make_arrow_uids_idx_long` overload.
template<typename Map>
using LongGroups = gtopt::flat_map<Uid, std::shared_ptr<Map>>;

/// Legacy `LongIndexBuild::incremental`: one `emplace` per row.  A row
/// whose key sorts before the uid's last key shifts every later entry of
/// the sorted submap, so a table not written in (scenario, stage, block)
/// order per uid costs O(rows²/uids) moves (the PNCP inflow table:
/// ~20 TB of memmove, ~25 min under the build lock).  @p on_dup reports
/// the first duplicate in row order and throws.
template<typename Map, typename UidArray, typename KeyAt, typename OnDup>
[[nodiscard]] auto long_groups_incremental(ArrowIndex num_rows,
                                           const UidArray& uids,
                                           const KeyAt& key_at,
                                           const OnDup& on_dup)
    -> LongGroups<Map>
{
  LongGroups<Map> groups;
  for (ArrowIndex i = 0; i < num_rows; ++i) {
    const auto key = key_at(i);
    const Uid euid = uids.Value(i);
    auto& submap = groups[euid];
    if (!submap) {
      submap = std::make_shared<Map>();
    }
    if (!submap->emplace(key, i).second) [[unlikely]] {
      on_dup(key, euid, i);
    }
  }
  return groups;
}

/// `LongIndexBuild::sorted` (default): bucket the rows by uid (counting
/// sort, 8 bytes per row), sort each uid's (key, row) pairs once and
/// bulk-insert them into an exactly reserved submap: O(rows · log rows)
/// whatever the row order of the file.  The maps hold exactly the
/// entries `long_groups_incremental` builds, and a duplicate key reports
/// the same row (the first second occurrence in row order) through the
/// same @p on_dup.
template<typename Map, typename UidArray, typename KeyAt, typename OnDup>
[[nodiscard]] auto long_groups_sorted(ArrowIndex num_rows,
                                      const UidArray& uids,
                                      const KeyAt& key_at,
                                      const OnDup& on_dup) -> LongGroups<Map>
{
  using key_type = Map::key_type;
  using entry_t = std::pair<key_type, ArrowIndex>;

  // Pass 1: rows per uid.  Rows of one uid are usually contiguous, so the
  // last bucket is cached and the map is only searched when the uid
  // changes.
  gtopt::flat_map<Uid, std::size_t> counts;
  {
    std::size_t* last = nullptr;
    Uid last_uid {};
    for (ArrowIndex i = 0; i < num_rows; ++i) {
      const Uid euid = uids.Value(i);
      if (last == nullptr || euid != last_uid) {
        last = &counts[euid];  // valid until the next insert (next miss)
        last_uid = euid;
      }
      ++*last;
    }
  }

  // Pass 2: stable bucket fill (rows ascending within a bucket).
  gtopt::flat_map<Uid, std::size_t> cursor;
  map_reserve(cursor, counts.size());
  {
    std::size_t offset = 0;
    for (const auto& [euid, count] : counts) {
      cursor.emplace(euid, offset);
      offset += count;
    }
  }
  std::vector<ArrowIndex> rows(static_cast<std::size_t>(num_rows));
  {
    std::size_t* last = nullptr;
    Uid last_uid {};
    for (ArrowIndex i = 0; i < num_rows; ++i) {
      const Uid euid = uids.Value(i);
      if (last == nullptr || euid != last_uid) {
        last = &cursor.find(euid)->second;
        last_uid = euid;
      }
      rows[(*last)++] = i;
    }
  }

  // Pass 3: one sorted submap per uid.
  std::vector<std::pair<Uid, std::shared_ptr<Map>>> built;
  built.reserve(counts.size());
  std::vector<entry_t> entries;
  std::optional<std::tuple<ArrowIndex, key_type, Uid>> first_dup;
  std::size_t begin = 0;
  for (const auto& [euid, count] : counts) {
    entries.clear();
    entries.reserve(count);
    for (std::size_t r = begin; r < begin + count; ++r) {
      entries.emplace_back(key_at(rows[r]), rows[r]);
    }
    begin += count;
    // (key, row) order: equal keys stay in row order, so the second
    // entry of an equal-key run is that key's first duplicate row.
    std::ranges::sort(entries);
    for (std::size_t k = 1; k < entries.size(); ++k) {
      if (entries[k].first == entries[k - 1].first
          && (k == 1 || entries[k - 1].first != entries[k - 2].first)
          && (!first_dup || entries[k].second < std::get<0>(*first_dup)))
      {
        first_dup.emplace(entries[k].second, entries[k].first, euid);
      }
    }
    if (first_dup) {
      continue;  // the table is rejected below; skip building
    }
    auto submap = std::make_shared<Map>();
    map_reserve(*submap, entries.size());
    map_insert_sorted_unique(*submap, entries.begin(), entries.end());
    built.emplace_back(euid, std::move(submap));
  }
  if (first_dup) [[unlikely]] {
    const auto& [row, key, euid] = *first_dup;
    on_dup(key, euid, row);
  }

  LongGroups<Map> groups;
  map_reserve(groups, built.size());
  map_insert_sorted_unique(groups,
                           std::make_move_iterator(built.begin()),
                           std::make_move_iterator(built.end()));
  return groups;
}

/// Dispatch on `input_options.long_index_build`.
template<typename Map, typename UidArray, typename KeyAt, typename OnDup>
[[nodiscard]] auto long_groups(LongIndexBuild build,
                               ArrowIndex num_rows,
                               const UidArray& uids,
                               const KeyAt& key_at,
                               const OnDup& on_dup) -> LongGroups<Map>
{
  if (build == LongIndexBuild::incremental) {
    return long_groups_incremental<Map>(num_rows, uids, key_at, on_dup);
  }
  return long_groups_sorted<Map>(num_rows, uids, key_at, on_dup);
}

}  // namespace

auto table_has_column(const ArrowTable& table, std::string_view name) noexcept
    -> bool
{
  if (!table) {
    return false;
  }
#if GTOPT_USE_ARROW
  return table->GetColumnByName(std::string {name}) != nullptr;
#else
  return table->get_column(name) != nullptr;
#endif
}

auto UidColumn::make_uid_column(const ArrowTable& table, std::string_view name)
    -> std::expected<ArrowInt32Array, std::string>
{
  if (!table) {
    auto msg = std::format("Null table, no column for name '{}'", name);
    SPDLOG_ERROR(msg);
    return std::unexpected(std::move(msg));
  }

  const auto column = table->GetColumnByName(std::string {name});
  if (!column) {
    auto msg = std::format("Column '{}' not found in table", name);
    SPDLOG_ERROR(msg);
    return std::unexpected(std::move(msg));
  }

  try {
    if (column->num_chunks() == 0) {
      auto msg = std::format("Column '{}' has no chunks", name);
      SPDLOG_ERROR(msg);
      return std::unexpected(std::move(msg));
    }

    // Wide CSVs (e.g. Generator/pmax.csv with >1k UID columns)
    // routinely produce multi-chunk Arrow tables.  The previous
    // implementation returned only `chunk(0)`, and the downstream
    // loop iterated `table->num_rows()` calling `Value(i)` past
    // the chunk's length — reading uninitialized memory and
    // producing spurious zero UIDs that look like duplicate keys.
    // Concatenate all chunks into a single contiguous array so
    // `Value(i)` is well-defined for every `i < num_rows()`.
#if GTOPT_USE_ARROW
    std::shared_ptr<arrow::Array> chunk;
    if (column->num_chunks() == 1) {
      chunk = column->chunk(0);
    } else {
      auto concat = arrow::Concatenate(column->chunks());
      if (!concat.ok()) {
        auto msg =
            std::format("Failed to concatenate {} chunks for column '{}': {}",
                        column->num_chunks(),
                        name,
                        concat.status().ToString());
        SPDLOG_ERROR(msg);
        return std::unexpected(std::move(msg));
      }
      chunk = *concat;
    }
    if (!chunk) {
      auto msg = std::format("Null chunk in column '{}'", name);
      SPDLOG_ERROR(msg);
      return std::unexpected(std::move(msg));
    }

    // Input tables are normalised to int32 once at read time
    // (`normalize_integer_columns_to_int32`): any other type here is
    // an error, never converted.
    auto result = as_int32_array(chunk);
    if (!result) {
      auto msg = std::format("Type mismatch in column '{}': expected {} got {}",
                             name,
                             ArrowTraits<Uid>::Type::type_name(),
                             chunk->type()->ToString());
      SPDLOG_ERROR(msg);
      return std::unexpected(std::move(msg));
    }
    return result;
#else
    // Native tables are single-chunk by construction; concatenate keeps
    // the multi-chunk case of foreign-derived tables correct anyway.
    std::shared_ptr<ColumnArray> chunk;
    if (column->num_chunks() == 1) {
      chunk = column->chunk(0);
    } else {
      auto concat = concatenate_chunks(column->chunks(), ColumnType::int32);
      if (!concat) {
        auto msg =
            std::format("Failed to concatenate {} chunks for column '{}': {}",
                        column->num_chunks(),
                        name,
                        concat.error());
        SPDLOG_ERROR(msg);
        return std::unexpected(std::move(msg));
      }
      chunk = std::move(*concat);
    }
    if (!chunk) {
      auto msg = std::format("Null chunk in column '{}'", name);
      SPDLOG_ERROR(msg);
      return std::unexpected(std::move(msg));
    }

    // Input tables are normalised to int32 once at read time
    // (`normalize_integer_columns_to_int32`): any other type here is
    // an error, never converted.
    auto result = as_int32_array(chunk);
    if (!result) {
      auto msg = std::format("Type mismatch in column '{}': expected {} got {}",
                             name,
                             "int32",
                             column_type_name(chunk->type()));
      SPDLOG_ERROR(msg);
      return std::unexpected(std::move(msg));
    }
    return result;
#endif
  } catch (const std::exception& e) {
    auto msg = std::format("Column cast failed: {}", e.what());
    SPDLOG_ERROR(msg);
    return std::unexpected(std::move(msg));
  }
}

auto UidToArrowIdx<ScenarioUid, StageUid, BlockUid>::make_arrow_uids_idx(
    const ArrowTable& table)
    -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kScenarioBit = 1U << 0U;
  constexpr ArrowPresentMask kStageBit = 1U << 1U;
  constexpr ArrowPresentMask kBlockBit = 1U << 2U;

  ArrowPresentMask mask = 0;
  ArrowInt32Array scenarios_arr;
  ArrowInt32Array stages_arr;
  ArrowInt32Array blocks_arr;

  if (table_has_column(table, Scenario::class_name)) {
    auto col = make_uid_column(table, Scenario::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get scenarios column {}", col.error());
      return {nullptr, 0};
    }
    scenarios_arr = *col;
    mask |= kScenarioBit;
  }
  if (table_has_column(table, Stage::class_name)) {
    auto col = make_uid_column(table, Stage::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get stages column {}", col.error());
      return {nullptr, 0};
    }
    stages_arr = *col;
    mask |= kStageBit;
  }
  if (table_has_column(table, Block::class_name)) {
    auto col = make_uid_column(table, Block::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get blocks column {}", col.error());
      return {nullptr, 0};
    }
    blocks_arr = *col;
    mask |= kBlockBit;
  }

  if (mask == 0) [[unlikely]] {
    SPDLOG_ERROR(
        "Table has none of the expected UID columns "
        "(scenario, stage, block) — cannot build a (Scenario, Stage, "
        "Block) row index");
    return {nullptr, 0};
  }

  uid_arrow_idx_map_t uid_idx;
  map_reserve(uid_idx, static_cast<size_t>(table->num_rows()));

  for (ArrowIndex i = 0; i < table->num_rows(); ++i) {
    const auto sid = ((mask & kScenarioBit) != 0U)
        ? make_uid<Scenario>(scenarios_arr->Value(i))
        : ScenarioUid {};
    const auto tid = ((mask & kStageBit) != 0U)
        ? make_uid<Stage>(stages_arr->Value(i))
        : StageUid {};
    const auto bid = ((mask & kBlockBit) != 0U)
        ? make_uid<Block>(blocks_arr->Value(i))
        : BlockUid {};
    const auto key = key_type {sid, tid, bid};
    const auto res = uid_idx.emplace(key, i);
    if (!res.second) {
      SPDLOG_ERROR(
          "duplicate (Scenario, Stage, Block) key {} at row {} — "
          "input table has more than one row per UID tuple, which "
          "indicates either bad input data or a wrong reader axis "
          "for this schedule (e.g. emitting a `scenario` column on "
          "a 2D (Stage, Block) schedule).  Refusing to silently "
          "shadow the earlier row.",
          as_string(key),
          i);
      throw std::runtime_error(
          "duplicate UID key in input table — see preceding [error] "
          "log line for details");
    }
  }

  return {std::make_shared<uid_arrow_idx_map_t>(std::move(uid_idx)), mask};
}

auto UidToArrowIdx<ScenarioUid, StageUid, BlockUid>::make_arrow_uids_idx_long(
    const ArrowTable& table, LongIndexBuild build)
    -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kScenarioBit = 1U << 0U;
  constexpr ArrowPresentMask kStageBit = 1U << 1U;
  constexpr ArrowPresentMask kBlockBit = 1U << 2U;

  ArrowPresentMask mask = 0;
  ArrowInt32Array scenarios_arr;
  ArrowInt32Array stages_arr;
  ArrowInt32Array blocks_arr;

  if (table_has_column(table, Scenario::class_name)) {
    auto col = make_uid_column(table, Scenario::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: scenarios column {}", col.error());
      return {{}, 0};
    }
    scenarios_arr = *col;
    mask |= kScenarioBit;
  }
  if (table_has_column(table, Stage::class_name)) {
    auto col = make_uid_column(table, Stage::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: stages column {}", col.error());
      return {{}, 0};
    }
    stages_arr = *col;
    mask |= kStageBit;
  }
  if (table_has_column(table, Block::class_name)) {
    auto col = make_uid_column(table, Block::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: blocks column {}", col.error());
      return {{}, 0};
    }
    blocks_arr = *col;
    mask |= kBlockBit;
  }

  if (mask == 0) [[unlikely]] {
    SPDLOG_ERROR(
        "long table has none of the expected UID columns "
        "(scenario, stage, block)");
    return {{}, 0};
  }

  auto uid_col = make_uid_column(table, "uid");
  if (!uid_col) [[unlikely]] {
    SPDLOG_ERROR("long table missing integer 'uid' column: {}",
                 uid_col.error());
    return {{}, 0};
  }
  const auto& uids = *uid_col;

  const auto key_at = [&](ArrowIndex i)
  {
    return key_type {
        ((mask & kScenarioBit) != 0U)
            ? make_uid<Scenario>(scenarios_arr->Value(i))
            : ScenarioUid {},
        ((mask & kStageBit) != 0U) ? make_uid<Stage>(stages_arr->Value(i))
                                   : StageUid {},
        ((mask & kBlockBit) != 0U) ? make_uid<Block>(blocks_arr->Value(i))
                                   : BlockUid {},
    };
  };
  const auto on_dup = [](const key_type& key, Uid euid, ArrowIndex i)
  {
    SPDLOG_ERROR(
        "duplicate (Scenario, Stage, Block) key {} for uid {} at row "
        "{} in long input table — more than one row per (uid, scenario, "
        "stage, block) tuple.",
        as_string(key),
        euid,
        i);
    throw std::runtime_error(
        "duplicate UID key in long input table — see preceding [error] "
        "log line for details");
  };
  auto groups = long_groups<uid_arrow_idx_map_t>(
      build, table->num_rows(), *uids, key_at, on_dup);

  return {std::move(groups), mask | kArrowSparseZeroFillBit};
}

auto UidToArrowIdx<StageUid, BlockUid>::make_arrow_uids_idx(
    const ArrowTable& table)
    -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kStageBit = 1U << 0U;
  constexpr ArrowPresentMask kBlockBit = 1U << 1U;

  ArrowPresentMask mask = 0;
  ArrowInt32Array stages_arr;
  ArrowInt32Array blocks_arr;

  if (table_has_column(table, Stage::class_name)) {
    auto col = make_uid_column(table, Stage::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get stages column: {}", col.error());
      return {nullptr, 0};
    }
    stages_arr = *col;
    mask |= kStageBit;
  }
  if (table_has_column(table, Block::class_name)) {
    auto col = make_uid_column(table, Block::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get blocks column {}", col.error());
      return {nullptr, 0};
    }
    blocks_arr = *col;
    mask |= kBlockBit;
  }

  if (mask == 0) [[unlikely]] {
    SPDLOG_ERROR(
        "Table has neither `stage` nor `block` columns — cannot build "
        "a (Stage, Block) row index");
    return {nullptr, 0};
  }

  uid_arrow_idx_map_t uid_idx;
  map_reserve(uid_idx, static_cast<size_t>(table->num_rows()));

  for (ArrowIndex i = 0; i < table->num_rows(); ++i) {
    const auto tid = ((mask & kStageBit) != 0U)
        ? make_uid<Stage>(stages_arr->Value(i))
        : StageUid {};
    const auto bid = ((mask & kBlockBit) != 0U)
        ? make_uid<Block>(blocks_arr->Value(i))
        : BlockUid {};
    const auto key = key_type {tid, bid};
    SPDLOG_DEBUG("uididx Processing key: {} and {}", as_string(key), i);
    const auto res = uid_idx.emplace(key, i);
    if (!res.second) {
      std::string columns;
#if GTOPT_USE_ARROW
      for (const auto& n : table->ColumnNames()) {
        if (!columns.empty()) {
          columns += ", ";
        }
        columns += n;
      }
#else
      for (const auto& f : table->schema()->fields()) {
        if (!columns.empty()) {
          columns += ", ";
        }
        columns += f.name;
      }
#endif
      SPDLOG_ERROR(
          "duplicate (Stage, Block) key {} at row {} — the table has "
          "more than one row per (stage, block) tuple.  Most common "
          "cause: a `scenario` column on a schedule that is read as "
          "2D (Stage, Block).  Either drop the redundant `scenario` "
          "rows in the writer or read it through the 3D (Scenario, "
          "Stage, Block) reader.  Table columns: [{}]",
          as_string(key),
          i,
          columns);
      throw std::runtime_error(
          "duplicate UID key in input table — see preceding [error] "
          "log line for details");
    }
  }

  return {std::make_shared<uid_arrow_idx_map_t>(std::move(uid_idx)), mask};
}

auto UidToArrowIdx<StageUid, BlockUid>::make_arrow_uids_idx_long(
    const ArrowTable& table, LongIndexBuild build)
    -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kStageBit = 1U << 0U;
  constexpr ArrowPresentMask kBlockBit = 1U << 1U;

  ArrowPresentMask mask = 0;
  ArrowInt32Array stages_arr;
  ArrowInt32Array blocks_arr;

  if (table_has_column(table, Stage::class_name)) {
    auto col = make_uid_column(table, Stage::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: stages column {}", col.error());
      return {{}, 0};
    }
    stages_arr = *col;
    mask |= kStageBit;
  }
  if (table_has_column(table, Block::class_name)) {
    auto col = make_uid_column(table, Block::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: blocks column {}", col.error());
      return {{}, 0};
    }
    blocks_arr = *col;
    mask |= kBlockBit;
  }
  if (mask == 0) [[unlikely]] {
    SPDLOG_ERROR("long table has neither `stage` nor `block` columns");
    return {{}, 0};
  }

  auto uid_col = make_uid_column(table, "uid");
  if (!uid_col) [[unlikely]] {
    SPDLOG_ERROR("long table missing integer 'uid' column: {}",
                 uid_col.error());
    return {{}, 0};
  }
  const auto& uids = *uid_col;

  const auto key_at = [&](ArrowIndex i)
  {
    return key_type {
        ((mask & kStageBit) != 0U) ? make_uid<Stage>(stages_arr->Value(i))
                                   : StageUid {},
        ((mask & kBlockBit) != 0U) ? make_uid<Block>(blocks_arr->Value(i))
                                   : BlockUid {},
    };
  };
  const auto on_dup = [](const key_type& key, Uid euid, ArrowIndex i)
  {
    SPDLOG_ERROR(
        "duplicate (Stage, Block) key {} for uid {} at row {} in long "
        "input table",
        as_string(key),
        euid,
        i);
    throw std::runtime_error(
        "duplicate UID key in long input table — see preceding [error] "
        "log line for details");
  };
  auto groups = long_groups<uid_arrow_idx_map_t>(
      build, table->num_rows(), *uids, key_at, on_dup);
  return {std::move(groups), mask | kArrowSparseZeroFillBit};
}

auto UidToArrowIdx<ScenarioUid, StageUid>::make_arrow_uids_idx(
    const ArrowTable& table)
    -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kScenarioBit = 1U << 0U;
  constexpr ArrowPresentMask kStageBit = 1U << 1U;

  ArrowPresentMask mask = 0;
  ArrowInt32Array scenarios_arr;
  ArrowInt32Array stages_arr;

  if (table_has_column(table, Scenario::class_name)) {
    auto col = make_uid_column(table, Scenario::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get scenarios column {}", col.error());
      return {nullptr, 0};
    }
    scenarios_arr = *col;
    mask |= kScenarioBit;
  }
  if (table_has_column(table, Stage::class_name)) {
    auto col = make_uid_column(table, Stage::class_name);
    if (!col) {
      SPDLOG_ERROR("Failed to get stages column {}", col.error());
      return {nullptr, 0};
    }
    stages_arr = *col;
    mask |= kStageBit;
  }

  if (mask == 0) [[unlikely]] {
    SPDLOG_ERROR(
        "Table has neither `scenario` nor `stage` columns — cannot "
        "build a (Scenario, Stage) row index");
    return {nullptr, 0};
  }

  uid_arrow_idx_map_t uid_idx;
  map_reserve(uid_idx, static_cast<size_t>(table->num_rows()));

  for (ArrowIndex i = 0; i < table->num_rows(); ++i) {
    const auto sid = ((mask & kScenarioBit) != 0U)
        ? make_uid<Scenario>(scenarios_arr->Value(i))
        : ScenarioUid {};
    const auto tid = ((mask & kStageBit) != 0U)
        ? make_uid<Stage>(stages_arr->Value(i))
        : StageUid {};
    const auto key = key_type {sid, tid};
    const auto res = uid_idx.emplace(key, i);
    if (!res.second) {
      SPDLOG_ERROR(
          "duplicate (Scenario, Stage) key {} at row {} — input "
          "table has more than one row per (scenario, stage) tuple.",
          as_string(key),
          i);
      throw std::runtime_error(
          "duplicate UID key in input table — see preceding [error] "
          "log line for details");
    }
  }

  return {std::make_shared<uid_arrow_idx_map_t>(std::move(uid_idx)), mask};
}

auto UidToArrowIdx<ScenarioUid, StageUid>::make_arrow_uids_idx_long(
    const ArrowTable& table, LongIndexBuild build)
    -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kScenarioBit = 1U << 0U;
  constexpr ArrowPresentMask kStageBit = 1U << 1U;

  ArrowPresentMask mask = 0;
  ArrowInt32Array scenarios_arr;
  ArrowInt32Array stages_arr;

  if (table_has_column(table, Scenario::class_name)) {
    auto col = make_uid_column(table, Scenario::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: scenarios column {}", col.error());
      return {{}, 0};
    }
    scenarios_arr = *col;
    mask |= kScenarioBit;
  }
  if (table_has_column(table, Stage::class_name)) {
    auto col = make_uid_column(table, Stage::class_name);
    if (!col) {
      SPDLOG_ERROR("long index: stages column {}", col.error());
      return {{}, 0};
    }
    stages_arr = *col;
    mask |= kStageBit;
  }
  if (mask == 0) [[unlikely]] {
    SPDLOG_ERROR("long table has neither `scenario` nor `stage` columns");
    return {{}, 0};
  }

  auto uid_col = make_uid_column(table, "uid");
  if (!uid_col) [[unlikely]] {
    SPDLOG_ERROR("long table missing integer 'uid' column: {}",
                 uid_col.error());
    return {{}, 0};
  }
  const auto& uids = *uid_col;

  const auto key_at = [&](ArrowIndex i)
  {
    return key_type {
        ((mask & kScenarioBit) != 0U)
            ? make_uid<Scenario>(scenarios_arr->Value(i))
            : ScenarioUid {},
        ((mask & kStageBit) != 0U) ? make_uid<Stage>(stages_arr->Value(i))
                                   : StageUid {},
    };
  };
  const auto on_dup = [](const key_type& key, Uid euid, ArrowIndex i)
  {
    SPDLOG_ERROR(
        "duplicate (Scenario, Stage) key {} for uid {} at row {} in long "
        "input table",
        as_string(key),
        euid,
        i);
    throw std::runtime_error(
        "duplicate UID key in long input table — see preceding [error] "
        "log line for details");
  };
  auto groups = long_groups<uid_arrow_idx_map_t>(
      build, table->num_rows(), *uids, key_at, on_dup);
  return {std::move(groups), mask | kArrowSparseZeroFillBit};
}

auto UidToArrowIdx<StageUid>::make_arrow_uids_idx(const ArrowTable& table)
    -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kStageBit = 1U << 0U;

  const auto stages = make_uid_column(table, Stage::class_name);
  if (!stages) {
    SPDLOG_ERROR("Failed to get stages column {}", stages.error());
    return {nullptr, 0};
  }

  uid_arrow_idx_map_t uid_idx;
  map_reserve(uid_idx, static_cast<size_t>(table->num_rows()));

  for (ArrowIndex i = 0; i < table->num_rows(); ++i) {
    const auto key = key_type {make_uid<Stage>((*stages)->Value(i))};
    const auto res = uid_idx.emplace(key, i);
    if (!res.second) {
      SPDLOG_ERROR(
          "duplicate Stage key {} at row {} — table has more than "
          "one row per stage UID.",
          as_string(key),
          i);
      throw std::runtime_error(
          "duplicate UID key in input table — see preceding [error] "
          "log line for details");
    }
  }

  // Return a shared pointer to the map containing the index to uid mapping
  return {std::make_shared<uid_arrow_idx_map_t>(std::move(uid_idx)), kStageBit};
}

auto UidToArrowIdx<StageUid>::make_arrow_uids_idx_long(const ArrowTable& table,
                                                       LongIndexBuild build)
    -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>, ArrowPresentMask>
{
  constexpr ArrowPresentMask kStageBit = 1U << 0U;

  const auto stages = make_uid_column(table, Stage::class_name);
  if (!stages) {
    SPDLOG_ERROR("long index: stages column {}", stages.error());
    return {{}, 0};
  }
  auto uid_col = make_uid_column(table, "uid");
  if (!uid_col) {
    SPDLOG_ERROR("long table missing integer 'uid' column: {}",
                 uid_col.error());
    return {{}, 0};
  }
  const auto& uids = *uid_col;

  const auto& stages_arr = *stages;
  const auto key_at = [&](ArrowIndex i)
  { return key_type {make_uid<Stage>(stages_arr->Value(i))}; };
  const auto on_dup = [](const key_type& key, Uid euid, ArrowIndex i)
  {
    SPDLOG_ERROR(
        "duplicate Stage key {} for uid {} at row {} in long input table",
        as_string(key),
        euid,
        i);
    throw std::runtime_error(
        "duplicate UID key in long input table — see preceding [error] "
        "log line for details");
  };
  auto groups = long_groups<uid_arrow_idx_map_t>(
      build, table->num_rows(), *uids, key_at, on_dup);
  return {std::move(groups), kStageBit | kArrowSparseZeroFillBit};
}

auto UidToVectorIdx<ScenarioUid, StageUid, BlockUid>::make_vector_uids_idx(
    const SimulationLP& sim) -> uid_vector_idx_map_ptr
{
  uid_vector_idx_map_t index_uids;
  map_reserve(index_uids, sim.scenarios().size() * sim.blocks().size());

  for (const auto& [si, scenario] : enumerate<Index>(sim.scenarios())) {
    for (const auto& [ti, stage] : enumerate<Index>(sim.stages())) {
      for (const auto& [bi, block] : enumerate<Index>(stage.blocks())) {
        const auto res = index_uids.emplace(
            UidKey {scenario.uid(), stage.uid(), block.uid()},
            IndexKey {si, ti, bi});
        if (!res.second) {
          SPDLOG_WARN("using duplicate uid values");
        }
      }
    }
  }

  // Return a shared pointer to the map containing the index to uid mapping
  return std::make_shared<uid_vector_idx_map_t>(std::move(index_uids));
}

auto UidToVectorIdx<StageUid, BlockUid>::make_vector_uids_idx(
    const SimulationLP& sim) -> uid_vector_idx_map_ptr
{
  uid_vector_idx_map_t index_uids;
  map_reserve(index_uids, sim.blocks().size());

  for (const auto& [ti, stage] : enumerate<Index>(sim.stages())) {
    for (const auto& [bi, block] : enumerate<Index>(stage.blocks())) {
      const auto res = index_uids.emplace(UidKey {stage.uid(), block.uid()},
                                          IndexKey {ti, bi});
      if (!res.second) {
        SPDLOG_WARN("using duplicate uid values");
      }
    }
  }

  // Return a shared pointer to the map containing the index to uid mapping
  return std::make_shared<uid_vector_idx_map_t>(std::move(index_uids));
}

auto UidToVectorIdx<ScenarioUid, StageUid>::make_vector_uids_idx(
    const SimulationLP& sim) -> uid_vector_idx_map_ptr
{
  uid_vector_idx_map_t index_uids;
  map_reserve(index_uids, sim.scenarios().size() * sim.stages().size());

  for (const auto& [si, scenario] : enumerate<Index>(sim.scenarios())) {
    for (const auto& [ti, stage] : enumerate<Index>(sim.stages())) {
      const auto res = index_uids.emplace(UidKey {scenario.uid(), stage.uid()},
                                          IndexKey {si, ti});
      if (!res.second) {
        SPDLOG_WARN("Duplicate uid values");
      }
    }
  }

  // Return a shared pointer to the map containing the index to uid mapping
  return std::make_shared<uid_vector_idx_map_t>(std::move(index_uids));
}

auto UidToVectorIdx<StageUid>::make_vector_uids_idx(const SimulationLP& sim)
    -> uid_vector_idx_map_ptr
{
  uid_vector_idx_map_t index_uids;
  map_reserve(index_uids, sim.stages().size());

  for (const auto& [ti, stage] : enumerate<Index>(sim.stages())) {
    const auto res = index_uids.emplace(UidKey {stage.uid()}, IndexKey {ti});
    if (!res.second) {
      SPDLOG_WARN("Duplicate uid values");
    }
  }

  // Return a shared pointer to the map containing the index to uid mapping
  return std::make_shared<uid_vector_idx_map_t>(std::move(index_uids));
}

}  // namespace gtopt
