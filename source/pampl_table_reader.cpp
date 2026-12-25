/**
 * @file      pampl_table_reader.cpp
 * @brief     Numeric columns of a CSV / Parquet file for PAMPL `table IN`
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/compute/api.h>
#endif
#include <gtopt/array_index_traits.hpp>
#include <gtopt/pampl_table_reader.hpp>
#if !GTOPT_USE_ARROW
#  include <gtopt/table.hpp>
#endif

namespace gtopt
{

std::expected<std::vector<std::vector<double>>, std::string>
read_pampl_table_columns(const std::filesystem::path& path,
                         const std::vector<std::string>& columns,
                         std::optional<std::uint64_t> max_bytes)
{
  const auto name = path.filename().string();
  const bool parquet = name.contains(".parquet");
  // The Arrow readers take the stem and try `<stem>.csv`, `.csv.gz`,
  // `.csv.zst` (`.parquet...` likewise); `table IN "x.csv"` names the
  // file, so its extension is dropped first (else `x.csv.csv`).
  auto stem = path;
  for (const std::string_view ext : {".csv.gz",
                                     ".csv.zst",
                                     ".csv",
                                     ".parquet.gz",
                                     ".parquet.zst",
                                     ".parquet"})
  {
    if (name.ends_with(ext)) {
      stem.replace_filename(name.substr(0, name.size() - ext.size()));
      break;
    }
  }
  // The CSV readers throw (not return) when a column is not numeric
  // (reject_non_numeric_columns); a PAMPL table error must reach the
  // parser as an error of this table, never as a bare exception.
  std::expected<ArrowTable, std::string> table;
  try {
    table = parquet ? parquet_read_table(stem, "pampl_table", max_bytes)
                    : csv_read_table(stem, "pampl_table", max_bytes);
  } catch (const std::exception& e) {
    table = std::unexpected {std::string {e.what()}};
  }
  if (!table) {
    return std::unexpected {
        std::format("table file '{}': {}", path.string(), table.error())};
  }
  std::vector<std::vector<double>> out;
  out.reserve(columns.size());
  const auto nrows = (*table)->num_rows();
  for (const auto& col_name : columns) {
    auto col = (*table)->GetColumnByName(col_name);
    if (col == nullptr) {
      return std::unexpected {std::format(
          "table file '{}' has no column '{}'", path.string(), col_name)};
    }
#if GTOPT_USE_ARROW
    if (col->type()->id() != arrow::Type::DOUBLE) {
      arrow::compute::CastOptions opts;
      opts.to_type = arrow::float64();
      auto cast = arrow::compute::Cast(col, opts);
      if (!cast.ok()) {
        return std::unexpected {
            std::format("table file '{}': column '{}' is not numeric ({})",
                        path.string(),
                        col_name,
                        cast.status().ToString())};
      }
      col = cast->chunked_array();
    }
#else
    // gtopt's own table layer (GTOPT_USE_ARROW=OFF, #1053): same int ->
    // double widening and null handling as the Arrow cast above.
    if (col->type() != ColumnType::float64) {
      auto cast = cast_chunked(col, ColumnType::float64);
      if (!cast) {
        return std::unexpected {
            std::format("table file '{}': column '{}' is not numeric ({})",
                        path.string(),
                        col_name,
                        cast.error())};
      }
      col = std::move(*cast);
    }
#endif
    std::vector<double> values;
    values.reserve(static_cast<std::size_t>(nrows));
    for (const auto& chunk : col->chunks()) {
#if GTOPT_USE_ARROW
      const auto arr = std::static_pointer_cast<arrow::DoubleArray>(chunk);
      const auto& doubles = *arr;
#else
      const auto& doubles = column_as<DoubleArray>(*chunk);
#endif
      for (std::int64_t i = 0; i < doubles.length(); ++i) {
        values.push_back(doubles.IsNull(i)
                             ? std::numeric_limits<double>::quiet_NaN()
                             : doubles.Value(i));
      }
    }
    out.push_back(std::move(values));
  }
  return out;
}

}  // namespace gtopt
