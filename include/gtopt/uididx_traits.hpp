/**
 * @file      uididx_traits.hpp
 * @brief     Header for UID-to-index mapping traits for Arrow tables and
 * vectors
 * @date      Mon Jun  2 22:26:26 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides traits and utilities for building index mappings
 * from UID columns in Arrow tables and simulation vectors.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <gtopt/arrow_types.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/block.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/input_options.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/mvector_traits.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/scene.hpp>
#include <gtopt/stage.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// The index builders below are defined in uididx_traits.cpp, so this header
// needs neither the full Arrow API nor simulation_lp.hpp.
class SimulationLP;

/// Bitmask describing which UID dimensions are present in an input table.
/// Bit `i` corresponds to the `i`-th UID in the parameter pack.  When the
/// bit is 0, the underlying column was absent from the table and the
/// loader has built / will look up the index with a default-constructed
/// UID in that slot — i.e. the value is **broadcast** across that
/// dimension.
using ArrowPresentMask = std::uint32_t;

/// High bit of an ArrowPresentMask flagging a long-direct (sparse) index.
/// When set, a missing `(uid, key)` cell resolves to 0 instead of throwing —
/// matching both the wide pivot's zero-fill and the long format's own
/// zero-drop convention (gtopt long output drops exact zeros).  The low bits
/// (0..2) remain the scenario / stage / block present-axis flags, so
/// `project_key` (which only inspects axis bits) is unaffected.
inline constexpr ArrowPresentMask kArrowSparseZeroFillBit = 1U << 31U;

/// Check whether @p table has a column named @p name.  Returns false on a
/// null table.
[[nodiscard]] auto table_has_column(const ArrowTable& table,
                                    std::string_view name) noexcept -> bool;

struct UidColumn
{
  /// The `Uid` (int32) column @p name of @p table as one contiguous
  /// Int32Array (`arrow::CTypeTraits<Uid>::ArrayType`), or an error.
  [[nodiscard]]
  static auto make_uid_column(const ArrowTable& table, std::string_view name)
      -> std::expected<std::shared_ptr<arrow::Int32Array>, std::string>;
};

template<typename Value, typename... Uids>
struct UidMapTraits
{
  using value_type = Value;
  using key_type = std::tuple<Uids...>;
  using uid_map_t = gtopt::flat_map<key_type, value_type>;
  using uid_map_ptr = std::shared_ptr<uid_map_t>;
};

template<typename... Uids>
struct ArrowUidTraits
    : ArrowTraits<Uid>
    , UidMapTraits<ArrowIndex, Uids...>
    , UidColumn
{
  using BaseMapTraits = UidMapTraits<ArrowIndex, Uids...>;

  using typename BaseMapTraits::key_type;
  using uid_arrow_idx_map_t = BaseMapTraits::uid_map_t;
  using uid_arrow_idx_map_ptr = BaseMapTraits::uid_map_ptr;
};

template<typename... Uids>
struct UidToArrowIdx : ArrowUidTraits<Uids...>
{
  using BaseUidTraits = ArrowUidTraits<Uids...>;
  using typename BaseUidTraits::uid_idx_t;
  using typename BaseUidTraits::UidIdx;
};

template<>
struct UidToArrowIdx<ScenarioUid, StageUid, BlockUid>
    : ArrowUidTraits<ScenarioUid, StageUid, BlockUid>
{
  using UidIdx = uid_arrow_idx_map_ptr;

  /// Build the (scenario, stage, block) → row-index map, broadcasting over
  /// any of the three UID axes whose column is absent from @p table.  Bit
  /// `i` of the returned mask is set when the i-th column (scenario / stage
  /// / block) was found on disk.  Absent dimensions are stored with a
  /// default-constructed UID in the key, which is the same sentinel the
  /// runtime lookup substitutes for broadcast slots.
  static auto make_arrow_uids_idx(const ArrowTable& table)
      -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>;

  /// Long-layout variant.  Groups the rows of a `[scenario?, stage?, block?,
  /// uid, value]` table by the element `uid` column into a per-uid
  /// (Scenario, Stage, Block) -> row-index submap, in a SINGLE scan.  The
  /// caller pairs each submap with the shared `value` column so the runtime
  /// lookup `value = value_col->Value(submap->at(key))` matches the wide
  /// path exactly — without ever materialising a wide table.  The returned
  /// mask carries the same present-axis bits as `make_arrow_uids_idx` plus
  /// `kArrowSparseZeroFillBit`, so absent `(uid, key)` cells resolve to 0.
  ///
  /// The table MUST be single-chunk (callers `CombineChunks` long tables)
  /// so the row indices are valid for `value_col->chunk(0)`.
  ///
  /// @p build (`input_options.long_index_build`): `sorted` (default)
  /// buckets the rows by uid and bulk-inserts each uid's sorted (key, row)
  /// pairs — O(rows · log rows) whatever the row order; `incremental` is
  /// the legacy row-by-row `emplace`, quadratic per uid when the file is
  /// not in (scenario, stage, block) order per uid.  Both build the same
  /// maps and report the same duplicate row.
  static auto make_arrow_uids_idx_long(
      const ArrowTable& table, LongIndexBuild build = LongIndexBuild::sorted)
      -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>,
                   ArrowPresentMask>;
};

template<>
struct UidToArrowIdx<StageUid, BlockUid> : ArrowUidTraits<StageUid, BlockUid>
{
  using UidIdx = uid_arrow_idx_map_ptr;

  /// Build the (stage, block) → row-index map.  When the table only has
  /// a `stage` column (no `block`), the loader broadcasts the per-stage
  /// value across every block by emitting keys of the form
  /// `(stage_uid, BlockUid{})`.  The runtime lookup zeroes the block slot
  /// for the same broadcast effect.  Bit 0 = stage column present,
  /// bit 1 = block column present.
  static auto make_arrow_uids_idx(const ArrowTable& table)
      -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>;

  /// Long-layout variant — see the (Scenario, Stage, Block) overload.  Groups
  /// `[stage?, block?, uid, value]` rows by element uid into per-uid
  /// (Stage, Block) -> row submaps in one scan.  Table must be single-chunk.
  static auto make_arrow_uids_idx_long(
      const ArrowTable& table, LongIndexBuild build = LongIndexBuild::sorted)
      -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>,
                   ArrowPresentMask>;
};

template<>
struct UidToArrowIdx<ScenarioUid, StageUid>
    : ArrowUidTraits<ScenarioUid, StageUid>
{
  using UidIdx = uid_arrow_idx_map_ptr;

  /// Build the (scenario, stage) → row-index map.  When either of the two
  /// UID columns is missing the corresponding axis is broadcast (stored
  /// with a default-constructed UID).  Bit 0 = scenario column present,
  /// bit 1 = stage column present.
  static auto make_arrow_uids_idx(const ArrowTable& table)
      -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>;

  /// Long-layout variant — see the (Scenario, Stage, Block) overload.  Groups
  /// `[scenario?, stage?, uid, value]` rows by element uid into per-uid
  /// (Scenario, Stage) -> row submaps in one scan.  Table must be single-chunk.
  static auto make_arrow_uids_idx_long(
      const ArrowTable& table, LongIndexBuild build = LongIndexBuild::sorted)
      -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>,
                   ArrowPresentMask>;
};

template<>
struct UidToArrowIdx<StageUid> : ArrowUidTraits<StageUid>
{
  using UidIdx = uid_arrow_idx_map_ptr;

  /// Build the (stage,) → row-index map.  Bit 0 indicates whether the
  /// `stage` column was present; the single-axis variant always requires
  /// it.
  static auto make_arrow_uids_idx(const ArrowTable& table)
      -> std::pair<std::shared_ptr<uid_arrow_idx_map_t>, ArrowPresentMask>;

  /// Long-layout variant — see the (Scenario, Stage, Block) overload.  Groups
  /// `[stage, uid, value]` rows by element uid into per-uid (Stage) -> row
  /// submaps in one scan.  Table must be single-chunk.
  static auto make_arrow_uids_idx_long(
      const ArrowTable& table, LongIndexBuild build = LongIndexBuild::sorted)
      -> std::pair<gtopt::flat_map<Uid, uid_arrow_idx_map_ptr>,
                   ArrowPresentMask>;
};

template<typename... Uids>
struct UidToVectorIdx
{
};

template<>
struct UidToVectorIdx<ScenarioUid, StageUid, BlockUid>
{
  using IndexKey = std::tuple<Index, Index, Index>;
  using UidKey = std::tuple<ScenarioUid, StageUid, BlockUid>;
  using uid_vector_idx_map_t = gtopt::flat_map<UidKey, IndexKey>;

  using uid_vector_idx_map_ptr = std::shared_ptr<uid_vector_idx_map_t>;
  using UidIdx = uid_vector_idx_map_ptr;

  [[nodiscard]] static auto make_vector_uids_idx(const SimulationLP& sim)
      -> uid_vector_idx_map_ptr;
};

template<>
struct UidToVectorIdx<StageUid, BlockUid>
{
  using IndexKey = std::tuple<Index, Index>;
  using UidKey = std::tuple<StageUid, BlockUid>;
  using uid_vector_idx_map_t = gtopt::flat_map<UidKey, IndexKey>;

  using uid_vector_idx_map_ptr = std::shared_ptr<uid_vector_idx_map_t>;
  using UidIdx = uid_vector_idx_map_ptr;

  static auto make_vector_uids_idx(const SimulationLP& sim)
      -> uid_vector_idx_map_ptr;
};

template<>
struct UidToVectorIdx<ScenarioUid, StageUid>
{
  using IndexKey = std::tuple<Index, Index>;
  using UidKey = std::tuple<ScenarioUid, StageUid>;
  using uid_vector_idx_map_t = gtopt::flat_map<UidKey, IndexKey>;

  using uid_vector_idx_map_ptr = std::shared_ptr<uid_vector_idx_map_t>;
  using UidIdx = uid_vector_idx_map_ptr;

  static auto make_vector_uids_idx(const SimulationLP& sim)
      -> uid_vector_idx_map_ptr;
};

template<>
struct UidToVectorIdx<StageUid>
{
  using IndexKey = std::tuple<Index>;
  using UidKey = std::tuple<StageUid>;
  using uid_vector_idx_map_t = gtopt::flat_map<UidKey, IndexKey>;
  using uid_vector_idx_map_ptr = std::shared_ptr<uid_vector_idx_map_t>;
  using UidIdx = uid_vector_idx_map_ptr;

  static auto make_vector_uids_idx(const SimulationLP& sim)
      -> uid_vector_idx_map_ptr;
};

}  // namespace gtopt
