/**
 * @file      aperture_data_cache.hpp
 * @brief     Pre-loaded aperture scenario data for SDDP backward pass
 * @date      Fri Mar 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Loads all parquet files from the aperture_directory at construction
 * time and provides fast lookup of flow/profile values by
 * (class_name, element_name, scenario_uid, stage, block).
 *
 * Internally uses a two-level structure:
 *   outer: unordered_map<(class, element), inner>
 *   inner: the values of one element, in one of two compact forms:
 *     - grid (the usual case): a `KeyGrid` -- the sorted scenario uids and
 *       the sorted (stage, block) rows -- SHARED by every element with
 *       the same keys (one per directory in practice), and one value per
 *       grid cell, plus a presence bitmap only when some cells are
 *       missing: 8 B per entry (4 B when every value is exactly a float);
 *     - sparse (a grid would be larger): sorted 12-byte keys + values.
 *   Values are stored as float only when every value of the element
 *   round-trips bit for bit; a lookup returns exactly the loaded double.
 *   (Before: 20 B per entry, keys + doubles; a node hash map ~50-70 B.)
 *
 * This avoids storing redundant class/element strings per entry
 * (only ~334 unique pairs vs 1.6M entries).
 *
 * `shared(dir)` is the process-wide instance of a directory: the
 * validation (aperture wetness), the aperture ordering and every SDDP /
 * cascade level read the SAME object, loaded once (on CEN 23y: 59.8 M
 * entries, previously loaded three times).
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/block.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/stage.hpp>

namespace gtopt
{

/**
 * @brief In-memory cache for aperture-specific schedule data.
 *
 * Reads all `*.parquet` files under a given directory tree at
 * construction time.  Each file is expected to have columns:
 *   - `stage` (int32)
 *   - `block` (int32)
 *   - `uid:<N>` (double) — one per scenario UID
 *
 * The file stem (e.g. "RAPEL" from "RAPEL.parquet") is used as
 * the element name key.  The subdirectory name (e.g. "Flow") is
 * used as the class name key.
 */
class ApertureDataCache
{
public:
  /// Inner key: pure integer triple — O(1) hashed lookup.
  struct InnerKey
  {
    ScenarioUid scenario_uid;
    StageUid stage_uid;
    BlockUid block_uid;

    bool operator==(const InnerKey&) const = default;
    auto operator<=>(const InnerKey&) const = default;
  };

  /// Hash for InnerKey combining three integer hashes.
  struct InnerKeyHash
  {
    auto operator()(const InnerKey& k) const noexcept -> std::size_t
    {
      constexpr std::uint64_t kGolden = 0x9e3779b97f4a7c15ULL;
      const auto h1 =
          static_cast<std::uint64_t>(std::hash<ScenarioUid> {}(k.scenario_uid));
      const auto h2 =
          static_cast<std::uint64_t>(std::hash<StageUid> {}(k.stage_uid));
      const auto h3 =
          static_cast<std::uint64_t>(std::hash<BlockUid> {}(k.block_uid));
      const auto mixed =
          h1 ^ ((h2 * kGolden) + 0x9e3779b9ULL + (h1 << 6U) + (h1 >> 2U));
      const auto combined = mixed
          ^ ((h3 * kGolden) + 0x9e3779b9ULL + (mixed << 6U) + (mixed >> 2U));
      if constexpr (sizeof(std::size_t) >= sizeof(std::uint64_t)) {
        return static_cast<std::size_t>(combined);
      } else {
        return static_cast<std::size_t>(combined)
            ^ static_cast<std::size_t>(combined >> 32U);
      }
    }
  };

  /// Outer key: (class_name, element_name) — only ~hundreds of unique pairs.
  struct ElementKey
  {
    Name class_name;
    Name element_name;

    bool operator==(const ElementKey&) const = default;
  };

  /// Hash for ElementKey using string hashes combined.
  struct ElementKeyHash
  {
    auto operator()(const ElementKey& k) const noexcept -> std::size_t
    {
      constexpr std::uint64_t kGolden = 0x9e3779b97f4a7c15ULL;
      const auto h1 =
          static_cast<std::uint64_t>(std::hash<Name> {}(k.class_name));
      const auto h2 =
          static_cast<std::uint64_t>(std::hash<Name> {}(k.element_name));
      const auto combined =
          h1 ^ ((h2 * kGolden) + 0x9e3779b9ULL + (h1 << 6U) + (h1 >> 2U));
      if constexpr (sizeof(std::size_t) >= sizeof(std::uint64_t)) {
        return static_cast<std::size_t>(combined);
      } else {
        return static_cast<std::size_t>(combined)
            ^ static_cast<std::size_t>(combined >> 32U);
      }
    }
  };

  ApertureDataCache() = default;

  /// Load all parquet files from the given directory tree.
  /// Ignores non-parquet files and missing directories.  @p max_bytes
  /// caps the decompressed size of one table (nullopt = unlimited).  A
  /// table that cannot be converted does not throw: it is reported by
  /// `load_error()`, which `SDDPMethod` turns into an input error.
  explicit ApertureDataCache(const std::filesystem::path& aperture_dir,
                             std::optional<std::uint64_t> max_bytes =
                                 ResourceLimits {}.input_file_cap());

  /// The process-wide instance of @p aperture_dir: loaded on the first
  /// call, then returned as is while the directory's files (names, sizes,
  /// modification times) are unchanged; a changed directory, or another
  /// one, loads afresh.  The registry keeps one instance (the latest)
  /// alive until `release_shared()`; holders keep theirs.  Thread-safe
  /// (concurrent first calls load once).
  [[nodiscard]] static auto shared(const std::filesystem::path& aperture_dir,
                                   std::optional<std::uint64_t> max_bytes =
                                       ResourceLimits {}.input_file_cap())
      -> std::shared_ptr<const ApertureDataCache>;

  /// Drop the registry's reference (the instance lives on in its holders).
  static void release_shared() noexcept;

  /// Loads `shared()` performed so far in this process (diagnostics and
  /// tests: one load per directory signature).
  [[nodiscard]] static auto shared_load_count() noexcept -> std::size_t;

  /// Look up a value by (class_name, element_name, scenario_uid, stage, block).
  /// Returns std::nullopt if any key is not found.
  [[nodiscard]] auto lookup(std::string_view class_name,
                            std::string_view element_name,
                            ScenarioUid scenario_uid,
                            StageUid stage_uid,
                            BlockUid block_uid) const -> std::optional<double>;

  /// True when the cache holds any value of (class_name, element_name):
  /// an element without a file keeps the forward-pass value in every
  /// aperture (`update_aperture` skips a missing value).
  [[nodiscard]] bool has_element(std::string_view class_name,
                                 std::string_view element_name) const;

  /// Why a file of the directory could not be loaded (the message names
  /// the file: the first one in path order, and how many more failed);
  /// nullopt when every file was read.  The data is then incomplete and
  /// must not be used.
  [[nodiscard]] auto load_error() const noexcept
      -> const std::optional<std::string>&
  {
    return m_load_error_;
  }

  /// Check if any data was loaded.
  [[nodiscard]] bool empty() const noexcept { return m_elements_.empty(); }

  /// All scenario UIDs loaded across all elements.
  [[nodiscard]] auto scenario_uids() const -> std::vector<ScenarioUid>;

  /// Entries of all elements.
  [[nodiscard]] auto num_entries() const noexcept -> std::size_t;

  /// Approximate heap bytes of the loaded data (values, presence bits,
  /// sparse keys, each shared grid once, element names and hash buckets).
  [[nodiscard]] auto resident_bytes() const noexcept -> std::size_t;

  /// Load-time map of one file (hashed, deduplicated: first value wins).
  using LoadMap = std::unordered_map<InnerKey, double, InnerKeyHash>;

  /// One (stage, block) row of a grid.
  struct StageBlock
  {
    StageUid stage_uid;
    BlockUid block_uid;

    bool operator==(const StageBlock&) const = default;
    auto operator<=>(const StageBlock&) const = default;
  };

  /// The key set of a grid element: every (scenario, stage, block) of the
  /// cross product, cell index `scenario_pos * rows.size() + row_pos`
  /// (ascending `InnerKey` order).  Shared between elements.
  struct KeyGrid
  {
    std::vector<ScenarioUid> scenarios {};  ///< sorted ascending, unique
    std::vector<StageBlock> rows {};  ///< sorted ascending, unique

    bool operator==(const KeyGrid&) const = default;

    [[nodiscard]] auto cells() const noexcept -> std::size_t
    {
      return scenarios.size() * rows.size();
    }
    /// Cell of @p key, nullopt when outside the grid.
    [[nodiscard]] auto cell(const InnerKey& key) const noexcept
        -> std::optional<std::size_t>;
    [[nodiscard]] auto key_at(std::size_t cell) const noexcept -> InnerKey;
    [[nodiscard]] auto heap_bytes() const noexcept -> std::size_t
    {
      return (scenarios.capacity() * sizeof(ScenarioUid))
          + (rows.capacity() * sizeof(StageBlock));
    }
  };

  /// Per-element data: grid or sparse form (see the file comment).
  struct ElementData
  {
    /// Grid form: the shared key grid; null in the sparse form.
    std::shared_ptr<const KeyGrid> grid {};
    /// Grid form: one bit per cell; empty when every cell is present.
    std::vector<std::uint64_t> present {};
    /// Sparse form: the keys, sorted ascending, unique.
    std::vector<InnerKey> keys {};
    /// The values (grid cell order, or `keys` order): exactly one of the
    /// two is used -- `fvalues` when every value is exactly a float.
    std::vector<float> fvalues {};
    std::vector<double> dvalues {};
    std::size_t count {0};  ///< entries held

    /// The compact form of @p map (consumed).
    [[nodiscard]] static auto from_map(LoadMap map) -> ElementData;

    /// Add the entries of @p other whose key is not here yet (the
    /// existing value wins, as the hash-map merge did).
    void merge(const ElementData& other);

    [[nodiscard]] auto find(const InnerKey& key) const noexcept
        -> std::optional<double>;
    [[nodiscard]] auto size() const noexcept -> std::size_t { return count; }
    [[nodiscard]] bool is_grid() const noexcept { return grid != nullptr; }
    [[nodiscard]] bool is_float() const noexcept { return !fvalues.empty(); }

    /// Call @p fn(key, value) for every entry, in ascending key order.
    template<typename Fn>
    void for_each(Fn&& fn) const
    {
      const auto value_at = [this](std::size_t i)
      {
        return fvalues.empty() ? dvalues[i] : static_cast<double>(fvalues[i]);
      };
      if (grid != nullptr) {
        const auto n = grid->cells();
        for (std::size_t c = 0; c < n; ++c) {
          if (has_cell(c)) {
            fn(grid->key_at(c), value_at(c));
          }
        }
        return;
      }
      for (std::size_t i = 0; i < keys.size(); ++i) {
        fn(keys[i], value_at(i));
      }
    }

    /// Heap bytes of this element (the shared grid not included).
    [[nodiscard]] auto own_bytes() const noexcept -> std::size_t;

  private:
    [[nodiscard]] bool has_cell(std::size_t c) const noexcept
    {
      return present.empty()
          || ((present[c / 64] >> (c % 64)) & std::uint64_t {1}) != 0;
    }
  };

  /// Elements held in the grid form / with float values / distinct grids
  /// (diagnostics and tests).
  struct LayoutStats
  {
    std::size_t grid_elements {0};
    std::size_t sparse_elements {0};
    std::size_t float_elements {0};
    std::size_t distinct_grids {0};
  };
  [[nodiscard]] auto layout_stats() const -> LayoutStats;

private:
  std::unordered_map<ElementKey, ElementData, ElementKeyHash> m_elements_;
  std::optional<std::string> m_load_error_ {};
};

}  // namespace gtopt
