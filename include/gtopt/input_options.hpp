/**
 * @file      input_options.hpp
 * @brief     How gtopt reads input tables: CSV dialect, null cells,
 *            holes in long tables, missing future-cost files
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every field is optional; the `effective_*()` accessors supply the
 * defaults: an input that does not say what gtopt reads is an error or
 * a warning naming the file, never a silent 0.
 *
 * JSON: `{"options": {"input_options": {"csv_delimiter": "semicolon"}}}`.
 *
 * - `csv_delimiter` (`auto` | `comma` | `semicolon`, default `auto`): the
 *   field separator of CSV input tables.  `auto` reads it from the
 *   header: `,` silently, `;` with a WARNING naming the file; a header
 *   with both (or none while the rows have `;`) is an error naming the
 *   file.  `comma` / `semicolon` force one.
 * - `csv_decimal` (`auto` | `point` | `comma`, default `auto`): the
 *   decimal mark.  `auto` reads `.`, and accepts a decimal comma (`1,5`)
 *   only in a `;` file, with a WARNING; a decimal comma in a `,` file is
 *   an error.  `point` / `comma` force one.  Numbers with a thousands
 *   separator (`1.234,5`) are always an error.
 * - `null_cells` (`error` | `zero`, default `error`): an empty / `NA` /
 *   `NaN` cell of an input table.  `zero` restores the legacy read
 *   (the cell silently became 0).
 * - `missing_rows` (`warn` | `error` | `zero`, default `warn`): an
 *   element of a long input table with fewer (scenario, stage, block)
 *   rows than the file has keys.  Absent cells read as 0 (the long
 *   format drops exact zeros); `warn` names the file and the elements,
 *   `error` rejects the file, `zero` is silent.
 * - `missing_cuts_file` (`error` | `warn`, default `error`): a
 *   FutureCost `cuts_file` that does not exist or cannot be read.
 *   `warn` restores the legacy run without a future-cost function.
 * - `long_index_build` (`sorted` | `incremental`, default `sorted`): how
 *   the per-element row index of a long input table is built, once per
 *   file and shared by every (scene, phase) cell.  `sorted` buckets the
 *   rows by element uid and sorts each bucket once (O(rows · log rows),
 *   any row order) and then releases the index columns of the table (only
 *   the `value` column stays resident).  `incremental` is the legacy
 *   row-by-row insert that keeps the whole table: quadratic per element
 *   when the file is not written in (scenario, stage, block) order per
 *   element (a 34 M-row inflow table: ~25 min).  Same index, same values.
 *
 * A UTF-8 byte-order mark is always skipped; a CSV that is not UTF-8
 * (a Latin-1 / cp1252 spreadsheet export) is always an error.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/// Field separator of CSV input tables (`input_options.csv_delimiter`).
enum class CsvDelimiter : std::uint8_t
{
  auto_detect = 0,  ///< From the header (DEFAULT); `;` logs a WARNING.
  comma = 1,  ///< `,` forced.
  semicolon = 2,  ///< `;` forced (spreadsheet export, decimal-comma locale).
};

inline constexpr auto csv_delimiter_entries =
    std::to_array<EnumEntry<CsvDelimiter>>({
        {.name = "auto", .value = CsvDelimiter::auto_detect},
        {.name = "comma", .value = CsvDelimiter::comma},
        {.name = "semicolon", .value = CsvDelimiter::semicolon},
    });

[[nodiscard]] constexpr auto enum_entries(CsvDelimiter /*tag*/) noexcept
{
  return std::span {csv_delimiter_entries};
}

/// Decimal mark of CSV input tables (`input_options.csv_decimal`).
enum class CsvDecimal : std::uint8_t
{
  auto_detect = 0,  ///< `.`; `1,5` only in a `;` file (WARNING) (DEFAULT).
  point = 1,  ///< `1.5` forced; `1,5` is an error.
  comma = 2,  ///< `1,5` forced.
};

inline constexpr auto csv_decimal_entries =
    std::to_array<EnumEntry<CsvDecimal>>({
        {.name = "auto", .value = CsvDecimal::auto_detect},
        {.name = "point", .value = CsvDecimal::point},
        {.name = "comma", .value = CsvDecimal::comma},
    });

[[nodiscard]] constexpr auto enum_entries(CsvDecimal /*tag*/) noexcept
{
  return std::span {csv_decimal_entries};
}

/// Empty / `NA` / `NaN` cells of an input table
/// (`input_options.null_cells`).
enum class NullCellPolicy : std::uint8_t
{
  error = 0,  ///< Reject the table naming file, column and row (DEFAULT).
  zero = 1,  ///< Legacy: the cell reads as 0, silently.
};

inline constexpr auto null_cell_policy_entries =
    std::to_array<EnumEntry<NullCellPolicy>>({
        {.name = "error", .value = NullCellPolicy::error},
        {.name = "zero", .value = NullCellPolicy::zero},
    });

[[nodiscard]] constexpr auto enum_entries(NullCellPolicy /*tag*/) noexcept
{
  return std::span {null_cell_policy_entries};
}

/// Elements of a long input table with holes (`input_options.missing_rows`).
enum class MissingRowsPolicy : std::uint8_t
{
  warn = 0,  ///< Warning naming the file and elements (DEFAULT).
  error = 1,  ///< Reject the table.
  zero = 2,  ///< Silent: an absent cell reads as 0.
};

inline constexpr auto missing_rows_policy_entries =
    std::to_array<EnumEntry<MissingRowsPolicy>>({
        {.name = "warn", .value = MissingRowsPolicy::warn},
        {.name = "error", .value = MissingRowsPolicy::error},
        {.name = "zero", .value = MissingRowsPolicy::zero},
    });

[[nodiscard]] constexpr auto enum_entries(MissingRowsPolicy /*tag*/) noexcept
{
  return std::span {missing_rows_policy_entries};
}

/// A FutureCost `cuts_file` that is missing or unreadable
/// (`input_options.missing_cuts_file`).
enum class MissingCutsFilePolicy : std::uint8_t
{
  error = 0,  ///< The run fails naming the file (DEFAULT).
  warn = 1,  ///< Legacy: warning, the run has no future-cost function.
};

inline constexpr auto missing_cuts_file_policy_entries =
    std::to_array<EnumEntry<MissingCutsFilePolicy>>({
        {.name = "error", .value = MissingCutsFilePolicy::error},
        {.name = "warn", .value = MissingCutsFilePolicy::warn},
    });

[[nodiscard]] constexpr auto enum_entries(
    MissingCutsFilePolicy /*tag*/) noexcept
{
  return std::span {missing_cuts_file_policy_entries};
}

/// How a long input table's row index is built
/// (`input_options.long_index_build`).
enum class LongIndexBuild : std::uint8_t
{
  sorted = 0,  ///< Bucket by uid, sort once; release index columns (DEFAULT).
  incremental = 1,  ///< Legacy: row-by-row insert, whole table kept.
};

inline constexpr auto long_index_build_entries =
    std::to_array<EnumEntry<LongIndexBuild>>({
        {.name = "sorted", .value = LongIndexBuild::sorted},
        {.name = "incremental", .value = LongIndexBuild::incremental},
    });

[[nodiscard]] constexpr auto enum_entries(LongIndexBuild /*tag*/) noexcept
{
  return std::span {long_index_build_entries};
}

struct InputOptions
{
  std::optional<CsvDelimiter> csv_delimiter {};
  std::optional<CsvDecimal> csv_decimal {};
  std::optional<NullCellPolicy> null_cells {};
  std::optional<MissingRowsPolicy> missing_rows {};
  std::optional<MissingCutsFilePolicy> missing_cuts_file {};
  std::optional<LongIndexBuild> long_index_build {};
  /// Resolve a file schedule's Arrow value pointer once at construction
  /// (true, default) instead of fetching and type-checking chunk 0 on every
  /// access (false, the legacy path).  Same values either way.  The
  /// 8-byte cache field is part of every schedule whether this is on or
  /// off: false restores the legacy reads, not the legacy memory layout.
  OptBool schedule_value_cache {};
  /// Parse each user-constraint expression once per run and share the
  /// immutable AST across every (scene, phase) cell (true, default)
  /// instead of re-parsing it per cell (false, the legacy path).  Same LP
  /// either way.
  OptBool uc_expression_cache {};

  constexpr void merge(const InputOptions& other) noexcept
  {
    merge_opt(csv_delimiter, other.csv_delimiter);
    merge_opt(csv_decimal, other.csv_decimal);
    merge_opt(null_cells, other.null_cells);
    merge_opt(missing_rows, other.missing_rows);
    merge_opt(missing_cuts_file, other.missing_cuts_file);
    merge_opt(long_index_build, other.long_index_build);
    merge_opt(schedule_value_cache, other.schedule_value_cache);
    merge_opt(uc_expression_cache, other.uc_expression_cache);
  }

  static constexpr auto default_csv_delimiter = CsvDelimiter::auto_detect;
  static constexpr auto default_csv_decimal = CsvDecimal::auto_detect;
  static constexpr auto default_null_cells = NullCellPolicy::error;
  static constexpr auto default_missing_rows = MissingRowsPolicy::warn;
  static constexpr auto default_missing_cuts_file =
      MissingCutsFilePolicy::error;
  static constexpr auto default_long_index_build = LongIndexBuild::sorted;
  static constexpr bool default_schedule_value_cache = true;
  static constexpr bool default_uc_expression_cache = true;

  [[nodiscard]] constexpr auto effective_csv_delimiter() const noexcept
      -> CsvDelimiter
  {
    return csv_delimiter.value_or(default_csv_delimiter);
  }
  [[nodiscard]] constexpr auto effective_csv_decimal() const noexcept
      -> CsvDecimal
  {
    return csv_decimal.value_or(default_csv_decimal);
  }
  [[nodiscard]] constexpr auto effective_null_cells() const noexcept
      -> NullCellPolicy
  {
    return null_cells.value_or(default_null_cells);
  }
  [[nodiscard]] constexpr auto effective_missing_rows() const noexcept
      -> MissingRowsPolicy
  {
    return missing_rows.value_or(default_missing_rows);
  }
  [[nodiscard]] constexpr auto effective_missing_cuts_file() const noexcept
      -> MissingCutsFilePolicy
  {
    return missing_cuts_file.value_or(default_missing_cuts_file);
  }
  [[nodiscard]] constexpr auto effective_long_index_build() const noexcept
      -> LongIndexBuild
  {
    return long_index_build.value_or(default_long_index_build);
  }
  [[nodiscard]] constexpr auto effective_schedule_value_cache() const noexcept
      -> bool
  {
    return schedule_value_cache.value_or(default_schedule_value_cache);
  }
  [[nodiscard]] constexpr auto effective_uc_expression_cache() const noexcept
      -> bool
  {
    return uc_expression_cache.value_or(default_uc_expression_cache);
  }
};

}  // namespace gtopt
