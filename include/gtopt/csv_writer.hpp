/**
 * @file      csv_writer.hpp
 * @brief     CSV writer without Apache Arrow, on rapidcsv (issue #1053)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The writing side of the small-platform CSV backend.  gtopt renders the
 * numbers, rapidcsv writes the cells: it quotes a header name or a text
 * cell that holds the delimiter, a quote or white space, one by one, and
 * doubles the quotes inside.  Arrow's writer quotes other cells, so the
 * bytes of the two backends may differ; the data read back is the same,
 * except that an empty text is an empty cell, like a null.  Doubles render
 * as the shortest string that round-trips bit-for-bit, so a double written
 * and read back through this layer is bit-identical, denormals included.
 * Non-finite policy (matches the reader's fast_float tokens): ``inf`` →
 * ``inf``, ``-inf`` → ``-inf``, ``NaN`` → ``nan``.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <gtopt/table.hpp>

namespace gtopt
{

/// The shortest round-trip rendering of @p v in the layout of Arrow's CSV
/// writer (number_text.hpp: `100000`, `0.000015`, `1e+20`, `1.5e-7`), so
/// both backends write the same bytes; "inf" / "-inf" / "nan" for the
/// non-finite values.
[[nodiscard]] auto format_csv_double(double v) -> std::string;

/// The shortest float32 round-trip rendering of @p v (what Arrow's CSV
/// writer prints for a float32 column); "inf" / "-inf" / "nan" otherwise.
[[nodiscard]] auto format_csv_float(float v) -> std::string;

/// The decimal rendering of @p v (std::to_chars).
[[nodiscard]] auto format_csv_int(std::int64_t v) -> std::string;

/// Does @p text need quotes to be read back (a comma, a quote or a line
/// end)?  The layouts without quotes refuse such a cell.
[[nodiscard]] auto csv_cell_needs_quotes(std::string_view text) noexcept
    -> bool;

/// @p table as CSV: one header line, one line per row, `\n` line ends.
/// Numbers and booleans (`true` / `false`) are never quoted; a null is an
/// empty cell.
[[nodiscard]] auto render_csv_table(const Table& table) -> std::string;

/// Only the data rows of @p table: the later batches of a stream whose
/// header went out with the first one.
[[nodiscard]] auto render_csv_rows(const Table& table) -> std::string;

/// @p table as CSV without any quote (the `quote_text = false` layout of
/// csv_table_writer.hpp): an error when a header name or a text cell needs
/// them.
[[nodiscard]] auto render_csv_table_unquoted(const Table& table)
    -> std::expected<std::string, std::string>;

}  // namespace gtopt
