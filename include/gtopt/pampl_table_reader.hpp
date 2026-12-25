/**
 * @file      pampl_table_reader.hpp
 * @brief     Numeric columns of a CSV / Parquet file for PAMPL `table IN`
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The AMPL `table NAME IN "file": [K1, ...], v1, ...;` statement reads
 * its data through Arrow (csv_read_table / parquet_read_table): no
 * hand-rolled CSV.  Every requested column is cast to float64; a null
 * cell is returned as NaN (a missing point, never a zero).
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace gtopt
{

/**
 * @brief Read @p columns of the CSV or Parquet file @p path as doubles.
 *
 * The format follows the extension (`.parquet`, else CSV; the `.gz` /
 * `.zst` variants of both are accepted by the Arrow readers).
 *
 * @param max_bytes Cap on the decompressed size of a `.gz` / `.zst` table
 *        (`ResourceLimits::input_file_cap()`; nullopt = unlimited).
 * @return One vector per requested column (same order, same length), or
 *         an error naming the file and the missing / non-numeric column.
 */
[[nodiscard]] std::expected<std::vector<std::vector<double>>, std::string>
read_pampl_table_columns(const std::filesystem::path& path,
                         const std::vector<std::string>& columns,
                         std::optional<std::uint64_t> max_bytes);

}  // namespace gtopt
