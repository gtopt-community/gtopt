/**
 * @file      output_plan.hpp
 * @brief     Per-cell output plan recorded at the first LP build
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `lp_matrix_options.output_plan = capture`: right after the first build
 * of a (scene, phase) cell — while every element collection is still
 * alive — `SystemLP` runs the elements' `add_to_output` once against a
 * capturing `OutputContext`.  Every stream an element would emit is
 * recorded as flat arrays: the stream key, the element uid, the grid
 * slots, the LP column / row index of each slot (or the column list of a
 * sum stream, or the constant value of a precomputed stream) and HOW the
 * per-block factor is chosen (the factor family is resolved again at
 * write-out from the then-loaded LP, so the plan stores no factors).
 *
 * At write-out the plan is replayed against the solved LP's primal /
 * dual / reduced-cost views, producing the same `FieldEntry` streams in
 * the same order as a live `add_to_output` visit, without rebuilding the
 * dropped collections (`SystemLP::rebuild_collections_if_needed`).
 *
 * Per element TYPE (one `Collection<T>` of the cell):
 *  - `planned`: every emit of the type was recordable — the collection is
 *    dropped after the build and its output replayed;
 *  - not planned: the type's output reads solution values (`primal`,
 *    `dual`, `cost`, `has_*`), the simulation registries, or uses an
 *    emit the plan cannot express.  A disposable type of that kind is
 *    kept resident (not dropped) and visited live at write-out; a
 *    `HasUpdateLP` type is resident anyway.
 *  - A type that reaches `OutputContext::system_context()` (cross-
 *    collection lookups) makes the whole plan unusable: the cell keeps the
 *    `rebuild` path.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/uid.hpp>

namespace gtopt
{

class SpillStore;

/// A blob held in a `SpillStore` on behalf of one owner: the file is
/// erased when the owner drops it (move-only).
class SpilledBlob
{
public:
  SpilledBlob() noexcept = default;
  SpilledBlob(SpillStore& store, std::string key) noexcept;
  ~SpilledBlob();

  SpilledBlob(const SpilledBlob&) = delete;
  SpilledBlob& operator=(const SpilledBlob&) = delete;
  SpilledBlob(SpilledBlob&& other) noexcept;
  SpilledBlob& operator=(SpilledBlob&& other) noexcept;

  [[nodiscard]] bool empty() const noexcept { return m_store_ == nullptr; }
  [[nodiscard]] const std::string& key() const noexcept { return m_key_; }
  [[nodiscard]] SpillStore* store() const noexcept { return m_store_; }

  /// Read the blob back (the file stays until `reset`).
  [[nodiscard]] CompressedBuffer read() const;

  /// Erase the file now.
  void reset() noexcept;

private:
  SpillStore* m_store_ {nullptr};
  std::string m_key_;
};

struct OutputPlan
{
  /// Where a stream's values come from at replay.
  enum class Source : std::uint8_t
  {
    col_sol,
    col_cost,
    row_dual,
    constant,  ///< precomputed value (schedules / element data)
  };

  /// Which row-label prelude (`OutputContext::PreludeUids`) the slots index.
  enum class Prelude : std::uint8_t
  {
    stb,
    st,
    t,
  };

  /// How the per-slot factor is chosen at replay.
  enum class FactorMode : std::uint8_t
  {
    none,  ///< no factor (empty matrix)
    block_power,  ///< `block_icost_factors`
    block_discount,  ///< `block_discount_icost_factors`
    family_block,  ///< `block_factor_for(scale type of scale_ref)`
    family_ss,  ///< `ss_factor_for(scale type of scale_ref)`
    family_stage,  ///< `stage_factor_for(scale type of scale_ref)`
  };

  static constexpr std::uint32_t kNoName =
      std::numeric_limits<std::uint32_t>::max();

  /// One recorded emit: one element's stream under one key.
  struct Stream
  {
    std::uint32_t key {0};  ///< index into `keys`
    std::uint32_t name {kNoName};  ///< index into `names` (uid -1 label)
    Uid uid {-1};
    std::uint32_t begin {0};  ///< entries [begin, end) of `slots`
    std::uint32_t end {0};
    /// First entry of the stream in `refs` (index / sum streams) or in
    /// `values` (constant streams).
    std::uint32_t aux_begin {0};
    std::uint32_t sum_end {0};  ///< end of the last col list (sum)
    std::int32_t scale_ref {-1};  ///< first col / row (factor family)
    std::int32_t dense_ref {-1};  ///< first col (integer test, `_sol`)
    Source source {Source::constant};
    Prelude prelude {Prelude::stb};
    FactorMode factor_mode {FactorMode::none};
    bool scale_ref_is_col {true};
    bool binary_domain {false};  ///< `mark_last_binary` (status, startup)
    bool snap {false};  ///< round to the nearest integer
    bool sum {false};  ///< value = Σ span over a column list
  };

  /// One element type (`Collection<T>`, by tuple position).
  struct TypeSegment
  {
    std::uint32_t stream_begin {0};
    std::uint32_t stream_end {0};
    std::uint32_t count {0};  ///< `add_to_output` visits counted
    bool planned {false};
  };

  // ── Strings (owned; `OutputContext` keys view them) ─────────────────
  std::deque<std::array<std::string, 3>> keys;  ///< (class, field, kind)
  std::vector<std::string> names;

  std::vector<Stream> streams;
  std::vector<TypeSegment> types;

  // ── Entry arrays (packed into `packed` when compressed) ─────────────
  std::vector<std::uint32_t> slots;
  std::vector<std::int32_t> refs;  ///< LP index, or sum-list start
  std::vector<double> values;  ///< constant stream values
  std::vector<std::int32_t> sum_cols;

  /// False: the plan cannot replace the rebuild for this cell.
  bool usable {true};
  std::string unusable_reason;

  /// The kept (unplanned) types of this cell are in the
  /// `SystemLP::output_plan_stats()` kept bytes already.
  bool kept_counted {false};

  /// Compressed entry arrays (`compress`), or the whole plan but `types`
  /// and `usable` (`pack`); empty when resident.
  CompressedBuffer packed {};

  /// True when `packed` holds the whole plan (`pack`), not only the entry
  /// arrays (`compress`).
  bool fully_packed {false};

  /// `output_plan_storage = disk`: the packed plan as a spill-store blob
  /// (erased when the plan is dropped).
  SpilledBlob spilled {};

  /// Bytes the packed plan holds on disk (0 when not spilled).
  std::size_t spilled_bytes {0};

  [[nodiscard]] bool compressed() const noexcept
  {
    return !packed.empty() || !spilled.empty();
  }

  /// Bytes held by the entry arrays (resident) or their compressed form.
  [[nodiscard]] std::size_t entry_bytes() const noexcept;

  /// Total bytes: entry arrays (or compressed) + streams + strings.
  [[nodiscard]] std::size_t bytes() const noexcept;

  /// Pack the entry arrays into `packed` with @p codec and free them.
  void compress(CompressionCodec codec, bool checksum);

  /// `output_plan_storage = compressed`: pack the strings, streams and
  /// entry arrays into `packed` with @p codec (+ XXH3-64 with
  /// @p checksum) and free them.  `types` / `usable` stay resident (the
  /// collection drop reads them).  No-op when already packed.
  void pack(CompressionCodec codec, bool checksum);

  /// `output_plan_storage = disk`: `pack`, then hand `packed` to @p store
  /// as blob @p key and free it.
  void spill_to(SpillStore& store,
                std::string key,
                CompressionCodec codec,
                bool checksum);

  /// Restore everything packed by `compress`, `pack` or `spill_to` (reads
  /// the blob back; the checksum is verified, `MemoryChecksumError` on a
  /// mismatch).  No-op when resident.
  void expand();
};

/// A packed byte state held `compressed` (in RAM) or on `disk` (a
/// `SpillStore` blob, erased with this object).  Used for the aperture
/// state of the aperture-resident element types.
struct PackedState
{
  CompressedBuffer packed {};
  SpilledBlob spilled {};
  std::size_t ram_bytes {0};  ///< compressed bytes held in RAM
  std::size_t disk_bytes {0};  ///< compressed bytes on disk

  [[nodiscard]] bool empty() const noexcept
  {
    return packed.empty() && spilled.empty();
  }

  /// The original bytes (blob read back on `disk`); the XXH3-64 checksum
  /// is verified (`MemoryChecksumError` on a mismatch).
  [[nodiscard]] std::vector<char> bytes() const;
};

/// Pack @p raw for @p storage (`compressed`, or `disk` through @p store:
/// `compressed` when @p store is null).  `memory` is not a packed storage.
/// @throws std::invalid_argument for `memory`.
[[nodiscard]] PackedState pack_state(std::span<const char> raw,
                                     ResidentStorage storage,
                                     CompressionCodec codec,
                                     bool checksum,
                                     SpillStore* store,
                                     std::string_view key);

/// Codec of the packed resident storages: the low_memory snapshot codec
/// (`memory_codec`, default zstd level 1), never uncompressed (a
/// `compressed` / `disk` storage always compresses: zstd then).
[[nodiscard]] CompressionCodec resident_storage_codec(
    CompressionCodec memory_codec) noexcept;

/// Put a freshly captured @p plan where @p storage says:
///  - `memory`: the entry arrays packed only under @p low_memory_compress
///    (the original behaviour, byte for byte);
///  - `compressed`: `pack` with `resident_storage_codec(codec)`;
///  - `disk`: `spill_to(*store, <key>-<n>)`; `compressed` when @p store
///    is null.
/// @p checksum: XXH3-64 in the packed buffer (`memory_checksum`).
void store_output_plan(OutputPlan& plan,
                       ResidentStorage storage,
                       bool low_memory_compress,
                       CompressionCodec codec,
                       bool checksum,
                       SpillStore* store,
                       std::string_view key);

}  // namespace gtopt
