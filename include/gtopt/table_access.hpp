/**
 * @file      table_access.hpp
 * @brief     Build and read a numeric table, the same with and without Arrow
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * What a program on gtopt's table layer (`arrow_types.hpp`) needs so that
 * it names neither backend: `RealTableBuilder` turns rows of reals into
 * tables for `write_table_file` / `TableStreamWriter`, `TableView` reads
 * the cells and columns of a table from `parquet_read_table` /
 * `read_csv_table_file`.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/arrow_types.hpp>

namespace gtopt
{

/// Rows in, tables of float64 columns (never null) out, `capacity` rows at
/// a time.  Rows are gathered in tiles, so that a table of thousands of
/// columns is transposed inside the cache instead of touching one page per
/// column and row.
class RealTableBuilder
{
public:
  /// @p capacity: rows per table, at least 1.
  RealTableBuilder(std::span<const std::string> names, std::size_t capacity);

  [[nodiscard]] const std::shared_ptr<SchemaRef>& schema() const noexcept
  {
    return m_schema_;
  }
  [[nodiscard]] std::size_t rows() const noexcept { return m_rows_; }
  [[nodiscard]] bool full() const noexcept { return m_rows_ == m_capacity_; }

  /// Append the row @p head followed by @p tail.  An error when it has not
  /// one value per column or the builder is full.
  [[nodiscard]] std::expected<void, std::string> push(
      std::span<const double> head, std::span<const double> tail = {});

  /// The rows so far as a table; the builder is empty afterwards.  The
  /// memory of the table is used again once nobody holds the table.
  [[nodiscard]] std::expected<ArrowTable, std::string> take();

private:
  static constexpr std::size_t tile_rows = 64;

  [[nodiscard]] std::expected<void, std::string> store_tile();

  std::shared_ptr<SchemaRef> m_schema_;
  std::size_t m_columns_;
  std::size_t m_capacity_;
  std::size_t m_rows_ {0};
  std::size_t m_stored_ {0};  ///< rows already in column order
  std::vector<double> m_tile_;  ///< the others, row by row
#if GTOPT_USE_ARROW
  std::shared_ptr<arrow::Buffer> m_values_;  ///< column after column
#else
  std::vector<std::vector<double>> m_values_;  ///< by column
#endif
};

/// Read-only access to a table by column name.
class TableView
{
public:
  /// @p table is not null.
  explicit TableView(ArrowTable table) noexcept
      : m_table_(std::move(table))
  {
  }

  [[nodiscard]] std::int64_t num_rows() const noexcept;
  /// The column names, in the order of the table.
  [[nodiscard]] std::vector<std::string> column_names() const;
  [[nodiscard]] bool has(std::string_view column) const;

  /// The cell as a real: float32 / float64, int32 / int64, or a boolean as
  /// 0 / 1.  nullopt: null, any other type, no such column or row.
  [[nodiscard]] std::optional<double> number(std::int64_t row,
                                             std::string_view column) const;

  /// The cell as text; nullopt: null, no such column or row.
  [[nodiscard]] std::optional<std::string> text(std::int64_t row,
                                                std::string_view column) const;

  /// The whole column (float32 / float64, int32 / int64) as reals; nullopt:
  /// no such column; an error for an empty cell or any other type.
  [[nodiscard]] std::expected<std::optional<std::vector<double>>, std::string>
  numbers(std::string_view column) const;

private:
  ArrowTable m_table_;
};

}  // namespace gtopt
