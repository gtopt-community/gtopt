/**
 * @file      input_enums.hpp
 * @brief     Enumerations of `options.input_options`
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Apart from input_options.hpp so that the defaults schema
 * (input_options_defaults.hpp) can name them.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/enum_option.hpp>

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

}  // namespace gtopt
