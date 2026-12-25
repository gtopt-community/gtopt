/**
 * @file      csv_reader.hpp
 * @brief     CSV reader without Apache Arrow, on rapidcsv (issue #1053)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The small-platform CSV backend: rapidcsv splits the text into cells and
 * takes the quotes off; this layer refuses what rapidcsv lets pass and
 * fills gtopt's own columnar table (include/gtopt/table.hpp).  Floats
 * parse through fast_float (correctly rounded, the same algorithm family
 * Arrow vendors), integers through std::from_chars; every column's type
 * is inferred exactly like ``arrow::csv`` (null → int64 → bool → double →
 * string) so a file reads the same with both backends, and per-column type
 * overrides mirror ``ConvertOptions::column_types`` (the model-input uid
 * columns) with ``include_missing_columns`` support.
 *
 * Security (ClusterFuzzLite fuzzes this layer, fuzz/fuzz_table_csv.cpp and
 * fuzz/fuzz_csv_native.cpp): the parser never reads out of bounds, never
 * throws (errors are ``std::expected`` strings carrying the file label and
 * the 1-based line number), and the only allocation growth is bounded by
 * the input size times the column count.  Quoting follows RFC 4180 with
 * Arrow's gtopt-facing defaults: ``""`` escapes a quote, a newline inside
 * quotes is an error for model input and data for the string readers
 * (``newlines_in_values``), ragged rows are an error naming the line.
 * Also errors: an unterminated quote, text after a closing quote, a
 * carriage return without a line feed outside quotes (rows end in LF or
 * CRLF) and UTF-16 text.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/table.hpp>

namespace gtopt
{

/// Parsing options of the native CSV reader.  The defaults mirror
/// ``arrow::csv::ParseOptions/ConvertOptions::Defaults()``.
struct CsvParseOptions
{
  char delimiter {','};
  /// The decimal mark of number cells ('.' or ','); a ',' reads
  /// `1,5` as 1.5 (the dialect the sniffer detected).
  char decimal_point {'.'};
  /// Values equal to one of these (after unquoting) are null.  Same
  /// default list as ``arrow::csv::ConvertOptions::Defaults()``.
  std::vector<std::string> null_values {"", "NULL", "null", "NaN", "NA", "N/A"};
  std::vector<std::string> true_values {"TRUE", "true", "True"};
  std::vector<std::string> false_values {"FALSE", "false", "False"};
  /// A newline inside a quoted value is data (gtopt's string/table readers);
  /// false makes it a parse error (the model-input reader).
  bool newlines_in_values {true};
  /// When false (gtopt's string/table readers), null tokens in a column
  /// that inferred as string stay literal text.
  bool strings_can_be_null {false};
  /// When false (gtopt's string/table readers), a quoted null token stays
  /// literal text; true (arrow default, the model-input reader) reads a
  /// quoted "NA" as null.
  bool quoted_strings_can_be_null {true};
};

/// Per-column type override (``ConvertOptions::column_types`` equivalent).
/// Spelled like the shared :struct:`gtopt::ColumnTypeOverride`; the alias
/// keeps the reader's own vocabulary.
using CsvColumnTypeOverride = ColumnTypeOverride;

/// A parsed typed table: header, one typed chunk per column, row count.
struct CsvParsedTable
{
  std::vector<std::string> header;
  std::vector<ColumnType> types;
  std::vector<std::shared_ptr<ColumnArray>> columns;  ///< aligned with `header`
  std::int64_t num_rows {0};

  /// Index of column @p name, or -1.
  [[nodiscard]] auto column_index(std::string_view name) const noexcept
      -> std::ptrdiff_t;
};

/// A CSV as raw text cells (the `read_csv_strings` backend shape).
struct CsvTextTable
{
  std::vector<std::string> header;
  std::vector<std::vector<std::string>> rows;  ///< row-major, unquoted cells

  [[nodiscard]] auto num_rows() const noexcept -> std::size_t
  {
    return rows.size();
  }
};

/// Parse @p text as CSV into a typed table.  Column types are inferred
/// null → int64 → bool → double → string (Arrow's order); a column named
/// in @p overrides is parsed as that type instead.  @p label names the
/// source (a file path) in every error, with the 1-based line number.
/// Never throws; a malformed file is an error string, not a crash.
[[nodiscard]] auto parse_csv_table(
    std::string_view text,
    const CsvParseOptions& options,
    std::string_view label,
    const std::vector<CsvColumnTypeOverride>& overrides = {})
    -> std::expected<CsvParsedTable, std::string>;

/// Parse @p text as raw text cells (no typing, every cell kept verbatim
/// after unquoting).  Errors carry @p label and the line number.
[[nodiscard]] auto parse_csv_text(std::string_view text,
                                  const CsvParseOptions& options,
                                  std::string_view label)
    -> std::expected<CsvTextTable, std::string>;

}  // namespace gtopt
