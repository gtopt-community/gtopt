/**
 * @file      array_index_traits.hpp
 * @brief     Traits and utilities for reading Arrow-indexed arrays
 * @date      Thu Apr 24 22:05:34 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides functions to read Arrow tables from CSV and Parquet
 * files, and traits for resolving indexed field schedules into arrays.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <type_traits>

#include <gtopt/arrow_index_cache.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/as_label.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/input_options.hpp>
#include <gtopt/input_traits.hpp>
#include <gtopt/logging.hpp>

namespace gtopt
{

class SystemContext;

/**
 * @brief Read an Arrow table from a CSV file.
 *
 * Configures the CSV reader to use typed columns for Scenario, Stage and
 * Block UIDs.  Returns an error string on failure.
 */
///
/// @p max_decompressed_bytes (opt-in, `resource_limits.max_input_file_size`)
/// caps what a `.csv.gz` / `.csv.zst` variant may expand to, so a small
/// compressed file cannot bypass the input size limit (decompression bomb).
///
/// @p input_options selects the CSV dialect (`csv_delimiter`, `csv_decimal`):
/// the first 64 KiB are sniffed; by default a `;` file is read as the
/// semicolon / decimal-comma dialect with one warning, and what cannot
/// be read unambiguously is an error naming the file, the line and the
/// fix (csv_dialect_sniff.hpp).
[[nodiscard]] auto csv_read_table(
    const std::filesystem::path& fpath,
    std::string_view record_role = {},
    std::optional<std::uint64_t> max_decompressed_bytes = std::nullopt,
    const InputOptions& input_options = {})
    -> std::expected<ArrowTable, std::string>;

/**
 * @brief Read an Arrow table from a Parquet file.
 *
 * Returns an error string on failure.  A non-empty @p record_role
 * records the file actually opened (incl. its .gz / .zst variant) in the
 * run manifest (see run_manifest.hpp).
 */
///
/// @p max_decompressed_bytes caps the in-memory expansion of a
/// `.parquet.gz` / `.parquet.zst` variant (see csv_read_table).
[[nodiscard]] auto parquet_read_table(
    const std::filesystem::path& fpath,
    std::string_view record_role = {},
    std::optional<std::uint64_t> max_decompressed_bytes = std::nullopt)
    -> std::expected<ArrowTable, std::string>;

/**
 * @brief True when @p table uses the long layout: it carries both a bare
 *        `uid` column and a `value` column.
 *
 * Mirrors the Python reader sniff in
 * `scripts/gtopt_check_output/_reader.py::dataset_layout`.  The wide layout
 * (one `uid:N` column per element) never has a bare `uid`+`value` pair, so
 * the test is unambiguous.
 */
[[nodiscard]] auto is_long_layout(const ArrowTable& table) -> bool;

/**
 * @brief Pivot a long-layout table `[<index cols…>, uid, value]` into the
 *        wide layout `[<index cols…>, uid:N…]` that the input loaders expect.
 *
 * Index columns are every column other than `uid`/`value` (any subset of
 * `scenario`/`stage`/`block` — broadcast semantics are preserved because an
 * absent index column simply stays absent).  Duplicate `(index…)` keys in
 * the long form collapse to one wide row per distinct key.  Missing
 * `(uid, key)` cells are zero-filled (matching gtopt's sparse long output,
 * which drops exact zeros; plp2gtopt emits dense long so this never fires).
 * The value column type is preserved as `int32` (integer fields such as
 * `Line/active`) or `double` (floating fields); index/uid columns are
 * emitted as `int32`.  This is a pure column-shape transform — it is
 * agnostic to whether `uid` denotes an element (field files) or a scenario
 * (aperture files), so it serves both readers.
 */
[[nodiscard]] auto pivot_long_to_wide(const ArrowTable& table_in) -> ArrowTable;

/**
 * @brief Build the filesystem path for an input table.
 *
 * If @p fname contains '@', the part before '@' is treated as an override
 * class directory; otherwise @p cname is used.
 *
 * @param input_dir Root input directory.
 * @param cname     Class name (used as sub-directory when '@' is absent).
 * @param fname     Field name, possibly containing an '@' separator.
 * @return          Resolved path (without file extension).
 * @throws std::runtime_error when unsafe_table_ref() refuses the reference.
 */
/// Why the table reference (@p cname, @p fname) would leave the input
/// directory (an absolute or `..` class / field part), or `std::nullopt`.
[[nodiscard]] std::optional<std::string> unsafe_table_ref(
    std::string_view cname, std::string_view fname);

[[nodiscard]] std::filesystem::path build_table_path(std::string_view input_dir,
                                                     std::string_view cname,
                                                     std::string_view fname);

/**
 * @brief Try to read a table, preferring @p format and falling back to the
 *        other format on failure.
 *
 * @param fpath   Path without extension.
 * @param format  Preferred format: @c "parquet" or anything else (CSV).
 * @return        Loaded table or an error description.
 */
[[nodiscard]] auto try_read_table(
    const std::filesystem::path& fpath,
    std::string_view format,
    std::optional<std::uint64_t> max_decompressed_bytes = std::nullopt,
    const InputOptions& input_options = {})
    -> std::expected<ArrowTable, std::string>;

/// Report the elements of a long input table @p table (`<cname>/<fname>`)
/// that have fewer rows than the file has (scenario, stage, block) keys:
/// their absent cells read as 0 (the long format drops exact zeros).
/// @p policy (`input_options.missing_rows`): `warn` logs a warning naming
/// the file and an example element, `error` throws std::runtime_error,
/// `zero` skips the check.
void check_long_table_holes(const arrow::Table& table,
                            MissingRowsPolicy policy,
                            std::string_view cname,
                            std::string_view fname);

/// True when the index builder for these UID axes provides a long-direct
/// (sparse, per-uid) variant.  Only the (Scenario, Stage, Block) reader does
/// today; every other arity falls back to pivoting long input to wide.
template<typename... Uid>
concept HasArrowLongIndex = requires(const ArrowTable& t) {
  UidToArrowIdx<Uid...>::make_arrow_uids_idx_long(t);
};

struct ArrayIndexBase
{
  [[nodiscard]] static auto read_arrow_table(const SystemContext& sc,
                                             std::string_view cname,
                                             std::string_view fname)
      -> ArrowTable;

  /// C++ value kind a schedule reads from a long table's `value` column.
  enum class ValueKind : std::uint8_t
  {
    integer,  ///< int32-backed (`IntBool` such as `active`, `Int`, `Uid`)
    real,  ///< double-backed (`Real`)
    other,  ///< anything else: no coercion
  };

  /// Mirrors the int32 / double dispatch of `InputTraits::access_sched`.
  template<typename Type>
  static constexpr ValueKind value_kind_v =
      (std::is_floating_point_v<Type> && sizeof(Type) >= sizeof(double))
      ? ValueKind::real
      : ((std::is_integral_v<Type> && !std::is_same_v<Type, bool>
          && sizeof(Type) >= sizeof(std::int32_t))
             ? ValueKind::integer
             : ValueKind::other);

  /// Coerce a long table's `value` column to the type the schedule reads,
  /// once at load time:
  ///   - integer: any integer column is widened to int32; a float/double
  ///     column is accepted when every value is a whole number in int32
  ///     range (e.g. an `active` schedule written as 1.0 / 0.0).
  ///   - real: float is widened and any integer column is converted to
  ///     double.
  /// Any other column type, or a fractional value for an integer
  /// schedule, throws std::runtime_error naming `<cname>/<fname>`, the
  /// offending row and value.
  [[nodiscard]] static auto coerce_value_column(const ArrowChunkedArray& col,
                                                ValueKind kind,
                                                std::string_view cname,
                                                std::string_view fname)
      -> ArrowChunkedArray;

  /// Read @p cname / @p fname, require the long layout and collapse it to
  /// a single chunk (so per-uid row indices address `chunk(0)`).  Throws
  /// std::runtime_error (logged critical) when the table is not long or
  /// cannot be read; @p name only labels that error.
  [[nodiscard]] static auto load_long_table(const SystemContext& sc,
                                            std::string_view cname,
                                            std::string_view fname,
                                            std::string_view name)
      -> ArrowTable;

  /// Log and throw "the requested uid has no rows in the long input file".
  [[noreturn]] static void throw_missing_long_uid(std::string_view name,
                                                  Uid uid,
                                                  std::string_view fname);

  /// `input_options.long_index_build` of the run (out of line: this
  /// header only sees SystemContext forward-declared).
  [[nodiscard]] static auto long_index_build(const SystemContext& sc)
      -> LongIndexBuild;

  /// Process-wide number of long input tables read by `load_long_table`
  /// (test hook: the shared index reads each file once per run, however
  /// many (scene, phase) cells use it).
  [[nodiscard]] static auto long_table_loads() noexcept -> std::uint64_t;

  /// The `value` column of the long @p table, coerced to @p kind
  /// (`coerce_value_column`).  Throws std::runtime_error when the column
  /// is missing or cannot be coerced.
  [[nodiscard]] static auto long_value_column(const ArrowTable& table,
                                              ValueKind kind,
                                              std::string_view cname,
                                              std::string_view fname)
      -> ArrowChunkedArray;

  template<typename Type, typename... Uid>
  [[nodiscard]] static constexpr auto get_arrow_index(
      const SystemContext& system_context,
      std::string_view cname,
      std::string_view fname,
      const Id& id,
      auto& array_map,
      auto& table_map)
  {
    using array_map_key = std::decay_t<decltype(array_map)>::key_type;
    using table_map_key = std::decay_t<decltype(table_map)>::key_type;

    const auto& [uid, name] = id;

    // NOTE: cname/fname are already interned into the shared cache's run-lived
    // storage by the make_array_index file_sched branch, so the string_view
    // keys persisted below never dangle (the cache outlives the per-cell
    // build).  Interning is not done here because this function's
    // system_context parameter is the concrete (forward-declared)
    // SystemContext type — a member access would require its full definition.
    const auto array_key = array_map_key {cname, fname, uid};
    SPDLOG_DEBUG("get_arrow_index: key '{} {} {}: {}'",
                 cname,
                 fname,
                 uid,
                 as_string(array_key));

    // Try to find existing array first (cache hit)
    if (auto aiter = array_map.find(array_key); aiter != array_map.end()) {
      SPDLOG_DEBUG("get_arrow_index: found existing array key '{}'",
                   as_string(array_key));
      return aiter->second;
    }
    SPDLOG_DEBUG("get_arrow_index: creating new array key '{}'",
                 as_string(array_key));

    // Cache miss — load the long table once.  Wide-format input is no longer
    // supported: a non-long file raises an explicit "convert to long" error.
    static_assert(HasArrowLongIndex<Uid...>,
                  "input requires a long-direct index builder for this arity");

    const auto table_key = table_map_key {cname, fname};
    auto table = [&]() -> ArrowTable
    {
      if (auto titer = table_map.find(table_key); titer != table_map.end()) {
        // `long_index_build = sorted` releases the table once every uid of
        // the file is indexed (null entry): an array_map miss then means
        // the uid has no rows, with no need to re-scan the file.
        if (!std::get<0>(titer->second)) {
          throw_missing_long_uid(name, uid, fname);
        }
        return std::get<0>(titer->second);
      }

      auto loaded = load_long_table(system_context, cname, fname, name);

      auto [res, ok] = table_map.emplace(
          table_key,
          std::tuple {loaded,
                      typename UidToArrowIdx<Uid...>::UidIdx {},
                      ArrowPresentMask {0}});
      if (!ok) [[unlikely]] {
        const auto msg = std::format(
            "Can't insert non-unique table key '{}' '{}'", cname, fname);
        SPDLOG_CRITICAL(msg);
        throw std::runtime_error(msg);
      }
      return std::get<0>(res->second);
    }();

    // Build the per-uid (key -> row) submaps in ONE scan and pre-fill the
    // array_map for EVERY uid in the file, then return this uid's entry.
    // array = the shared `value` column (single chunk); index = this uid's
    // submap; mask carries kArrowSparseZeroFillBit so absent cells resolve
    // to 0.  No wide table is ever materialised.
    // Normalised to the schedule's value type once, here, where the file is
    // known — so a mismatch is reported against the file instead of failing
    // per access with an anonymous type error.
    const auto build = long_index_build(system_context);
    auto value_col = long_value_column(table, value_kind_v<Type>, cname, fname);
    auto [groups, long_mask] =
        UidToArrowIdx<Uid...>::make_arrow_uids_idx_long(table, build);
    for (auto&& [euid, submap] : groups) {
      array_map.emplace(array_map_key {cname, fname, euid},
                        std::tuple {value_col, std::move(submap), long_mask});
    }
    if (build == LongIndexBuild::sorted) {
      // Every uid of the file is indexed and holds the `value` column;
      // the scenario / stage / block / uid columns are dead weight (16
      // bytes a row: 0.5 GB for a 34 M-row inflow table), so drop the
      // cached table.  `incremental` keeps it (legacy).
      std::get<0>(table_map.find(table_key)->second) = nullptr;
      table = nullptr;
    }
    if (auto it = array_map.find(array_key); it != array_map.end()) {
      return it->second;
    }
    throw_missing_long_uid(name, uid, fname);
  }
};

/// How `make_array_index` locks the shared arrow input-index cache
/// (`SimulationLP::array_index_mutex()`).
enum class ArrayIndexLockMode : std::uint8_t
{
  /// Cache hits under a shared lock, scalar schedules under none; the
  /// exclusive lock only for a first load.  Default.
  shared,
  /// Legacy: the exclusive lock around every call, scalars included.
  exclusive,
};

namespace detail
{
/// Process-wide `ArrayIndexLockMode`; `exclusive` when the environment
/// variable `GTOPT_ARRAY_INDEX_EXCLUSIVE_LOCK` is set to a non-empty value
/// other than `0`.
[[nodiscard]] inline std::atomic<ArrayIndexLockMode>&
array_index_lock_mode_ref() noexcept
{
  static std::atomic<ArrayIndexLockMode> mode {
      [] noexcept -> ArrayIndexLockMode
      {
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        const char* const env = std::getenv("GTOPT_ARRAY_INDEX_EXCLUSIVE_LOCK");
        const bool exclusive =
            env != nullptr && env[0] != '\0' && env[0] != '0';
        return exclusive ? ArrayIndexLockMode::exclusive
                         : ArrayIndexLockMode::shared;
      }(),
  };
  return mode;
}
}  // namespace detail

[[nodiscard]] inline ArrayIndexLockMode array_index_lock_mode() noexcept
{
  return detail::array_index_lock_mode_ref().load(std::memory_order_relaxed);
}

/// Override the process-wide lock mode (A/B runs and tests).
inline void set_array_index_lock_mode(ArrayIndexLockMode mode) noexcept
{
  detail::array_index_lock_mode_ref().store(mode, std::memory_order_relaxed);
}

template<typename Type, typename Map, typename FSched, typename... Uid>
struct ArrayIndexTraits
    : InputTraits
    , ArrayIndexBase
{
private:
public:
  using uid_tuple = std::tuple<Uid...>;

  using value_type = Type;
  using vector_type = InputTraits::idx_vector_t<value_type, Uid...>;
  using file_sched = FileSched;
  using array_vector_uid_idx_v = InputTraits::array_vector_uid_idx_v<Uid...>;

  /// Read-only lookup of the entry `make_array_index` would return, when
  /// producing it needs no write to the shared cache: a scalar schedule
  /// (no index), a vector schedule whose (Stage, Block) index is already
  /// built, or a file schedule whose `(class, field, uid)` entry is
  /// already cached.  `nullopt` means "take the exclusive path".  Safe
  /// under a shared lock: it only reads @p array_table_map.
  [[nodiscard]] static constexpr auto find_array_index(
      std::string_view class_name,
      const Map& array_table_map,
      const FSched& sched,
      const Id& id) -> std::optional<array_vector_uid_idx_v>
  {
    using map_type = array_table_vector_uid_idx_t<Uid...>;
    using result_t = std::optional<array_vector_uid_idx_v>;

    const auto& [array_map, table_map, vector_idx] =
        std::get<map_type>(array_table_map);
    using array_map_key = std::decay_t<decltype(array_map)>::key_type;

    return std::visit(
        Overload {
            [](const value_type&) -> result_t
            { return array_vector_uid_idx_v {}; },
            [&](const vector_type&) -> result_t
            {
              if (!vector_idx) {
                return std::nullopt;
              }
              return array_vector_uid_idx_v {vector_idx};
            },
            [&](const file_sched& fsched) -> result_t
            {
              // Keys compare by content, so the (not yet interned) views
              // of this call find the interned entry.
              const auto ref = parse_file_sched_ref(class_name, fsched);
              const auto uid = ref.uid.value_or(id.first);
              const auto aiter = array_map.find(
                  array_map_key {ref.class_name, ref.field_name, uid});
              if (aiter == array_map.end()) {
                return std::nullopt;
              }
              return array_vector_uid_idx_v {aiter->second};
            },
        },
        sched);
  }

  static constexpr auto make_array_index(const auto& system_context,
                                         std::string_view class_name,
                                         Map& array_table_map,
                                         const FSched& sched,
                                         const Id& id) -> array_vector_uid_idx_v
  {
    using map_type = array_table_vector_uid_idx_t<Uid...>;

    auto&& [array_map, table_map, vector_idx] =
        std::get<map_type>(array_table_map);

    SPDLOG_DEBUG("make_array_index: class '{}' id '{} {}'",
                 class_name,
                 id.first,
                 id.second);
    auto arrow_index = std::visit(
        Overload {
            [&](const value_type&) -> array_vector_uid_idx_v
            {
              SPDLOG_DEBUG("make_array_index: value class '{}' id '{} {}'",
                           class_name,
                           id.first,
                           id.second);

              return {};
            },
            [&](const vector_type&) -> array_vector_uid_idx_v
            {
              SPDLOG_DEBUG("make_array_index: vector class '{}' id '{} {}'",
                           class_name,
                           id.first,
                           id.second);
              if (!vector_idx) {
                vector_idx = UidToVectorIdx<Uid...>::make_vector_uids_idx(
                    system_context.simulation());
              }
              return {vector_idx};
            },
            [&](const file_sched& fsched) -> array_vector_uid_idx_v
            {
              SPDLOG_DEBUG("make_array_index: fsched {} class '{}' id '{} {}'",
                           fsched,
                           class_name,
                           id.first,
                           id.second);
              // Intern the class/field names into the shared cache's run-lived
              // storage before they become persisted map keys — the incoming
              // views are only valid for this build call, but the cache (and
              // its string_view keys) outlives it.  system_context here is a
              // deduced `const auto&`, so the .simulation() member access is
              // resolved at instantiation (SystemContext is complete there).
              // Runs under array_index_mutex() (held by make_array_index).
              //
              // The reference is normalised first (parse_file_sched_ref):
              // `<Class>@<field>[#<uid>]` reads <Class>/<field> rows of
              // element <uid> (default: the owning element), so a
              // synthesized element (e.g. a battery's `<bat>_gen`) resolves
              // its parent's table rows and shares the parent's index.
              auto& index_cache =
                  system_context.simulation().arrow_index_cache();
              const auto ref = parse_file_sched_ref(class_name, fsched);
              const Id ref_id =
                  ref.uid.has_value() ? Id {*ref.uid, id.second} : id;
              return get_arrow_index<Type, Uid...>(
                  system_context,
                  index_cache.intern(ref.class_name),
                  index_cache.intern(ref.field_name),
                  ref_id,
                  array_map,
                  table_map);
            },
        },
        sched);

    return arrow_index;
  }
};

template<typename Type, typename FieldSched, typename... Uid>
constexpr auto make_array_index(const auto& system_context,
                                std::string_view class_name,
                                const FieldSched& sched,
                                const Id& id)
{
  SPDLOG_DEBUG("make_array_index: class '{}' id '{} {}'",
               class_name,
               id.first,
               id.second);

  // The (cname, fname, uid) -> (Stage, Block) arrow index is scene/phase-
  // invariant, so it is cached once on the shared SimulationLP and reused
  // across every per-cell build, rather than rebuilt (and the parquet
  // re-read) per InputContext.  Lock because the per-(scene, phase) SystemLP
  // builds run concurrently; after warm-up each call is a cheap cache hit.
  // The cache access lives here (where `system_context` is a deduced
  // template parameter) so InputContext need not see SimulationLP complete.
  auto& sim = system_context.simulation();
  using Map = decltype(ArrowIndexCache::maps);
  using Traits = ArrayIndexTraits<Type, Map, FieldSched, Uid...>;

  // Fast path (ArrayIndexLockMode::shared, the default): every cell build
  // asks for the index of every scheduled field of every element, and
  // after the first cell almost all of those are cache hits or scalars.
  // Serving them under a SHARED lock (scalars under no lock at all) keeps
  // the concurrent per-cell builds from queueing on one mutex.  Only a
  // first load (parquet read + index build) or the lazy creation of the
  // cache / vector index takes the exclusive lock below.
  if (array_index_lock_mode() == ArrayIndexLockMode::shared) {
    if (std::holds_alternative<Type>(sched)) {
      // Scalar schedule: no index and no shared state involved.
      return typename Traits::array_vector_uid_idx_v {};
    }
    const std::shared_lock rlock {sim.array_index_mutex()};
    if (const auto* const cache = sim.arrow_index_cache_peek()) {
      if (auto hit =
              Traits::find_array_index(class_name, cache->maps, sched, id))
      {
        return std::move(*hit);
      }
    }
  }

  const std::scoped_lock lock {sim.array_index_mutex()};
  // arrow_index_cache() lazily creates the cache; calling it under the lock
  // serialises that creation too.
  auto& array_table_map = sim.arrow_index_cache().maps;
  return Traits::make_array_index(
      system_context, class_name, array_table_map, sched, id);
}

}  // namespace gtopt
