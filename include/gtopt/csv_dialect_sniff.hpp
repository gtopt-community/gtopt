/**
 * @file      csv_dialect_sniff.hpp
 * @brief     Sniff the separator / decimal mark of a CSV input table
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Chilean (and most European) data often comes from a spreadsheet
 * export: `;` separators, a decimal comma (`1,5`), a UTF-8 BOM, a
 * Latin-1 / cp1252 encoding, thousands separators.  Arrow's CSV reader
 * can read `;` and `1,5` (ParseOptions::delimiter,
 * ConvertOptions::decimal_point) but never detects them: a `;` file is
 * read as one wide text column, and `1,5` splits into two fields.
 *
 * `sniff_csv_format` looks at the first bytes of a file and either
 * returns the separator / decimal mark to read it with, or an error that
 * names the file, the line and the fix.  The default (`auto` for both)
 * reads a `,` file silently and a `;` file as the semicolon /
 * decimal-comma dialect with ONE warning naming the file; a header with
 * both separators, or a decimal comma in a `,` file, is an error.  A
 * UTF-8 BOM is skipped; lines may end in LF, CRLF or a lone CR; a
 * non-UTF-8 file and a number with a thousands separator are always
 * errors.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <gtopt/input_options.hpp>

namespace gtopt
{

/// The separator and decimal mark one CSV file is read with.
struct CsvFormat
{
  char delimiter {','};
  char decimal_point {'.'};
};

/// Shape of one CSV field, as far as numbers go.
enum class CsvNumberShape : std::uint8_t
{
  not_number = 0,  ///< Text, empty, `inf`, `nan`, ...
  integer = 1,  ///< `12`, `-3`
  point_decimal = 2,  ///< `1.5`, `.5`, `1.5e3`
  comma_decimal = 3,  ///< `1,5`, `-0,25`
  grouped = 4,  ///< `1.234,5`, `1,234.5`, `1.234.567`: thousands separator
};

/// Classify one (unquoted, untrimmed) field.
[[nodiscard]] auto classify_csv_number(std::string_view field) noexcept
    -> CsvNumberShape;

/// Decide how to read a CSV file from its first bytes @p head (the whole
/// file when @p complete; otherwise a trailing partial line or UTF-8
/// sequence is ignored).  @p label names the file in messages.
///
/// @return the format, or an error naming the file, the line and the fix
///         (`options.input_options.csv_delimiter` / `csv_decimal`, or how to
///         re-export the file).
[[nodiscard]] auto sniff_csv_format(std::string_view head,
                                    bool complete,
                                    std::string_view label,
                                    CsvDelimiter dialect,
                                    CsvDecimal decimal)
    -> std::expected<CsvFormat, std::string>;

}  // namespace gtopt
