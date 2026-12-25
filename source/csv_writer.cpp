/**
 * @file      csv_writer.cpp
 * @brief     CSV writer without Apache Arrow, on rapidcsv (issue #1053)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements include/gtopt/csv_writer.hpp.
 */

#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <sstream>
#include <utility>
#include <vector>

#include <gtopt/csv_writer.hpp>
#include <gtopt/number_text.hpp>
#include <rapidcsv.h>

namespace gtopt
{

namespace
{

/// Append the CSV text of @p v (the layout of Arrow's CSV writer).
template<std::floating_point T>
void csvw_append_real(std::string& out, T v)
{
  std::array<char, number_text_capacity> buf {};
  const auto* const end =
      write_shortest_number(buf.data(), v, csv_max_int_digits);
  out.append(std::string_view {buf.data(), end});
}

/// Append the decimal text of @p v.
template<std::integral T>
void csvw_append_int(std::string& out, T v)
{
  std::array<char, 24> buf {};
  const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
  static_cast<void>(ec);  // never fails with this buffer
  out.append(buf.data(), ptr);
}

}  // namespace

auto format_csv_double(double v) -> std::string
{
  std::string out;
  csvw_append_real(out, v);
  return out;
}

/// Float32 cells keep float32 text: the shortest digits that round-trip
/// to the same float, what Arrow's CSV writer prints for a float32 column
/// (and what parquet stores).  Widening to double would print the
/// full-precision expansion of the float (e.g. 1.388888955116272).
auto format_csv_float(float v) -> std::string
{
  std::string out;
  csvw_append_real(out, v);
  return out;
}

auto format_csv_int(std::int64_t v) -> std::string
{
  std::string out;
  csvw_append_int(out, v);
  return out;
}

namespace
{

/// The text of the cell (@p column, @p row), not quoted; empty for a null.
[[nodiscard]] auto csvw_cell_text(const ColumnArray& column, std::int64_t row)
    -> std::string
{
  std::string out;
  if (column.is_null(row)) {
    return out;
  }
  switch (column.type()) {
    case ColumnType::int8:
      csvw_append_int(out, column_as<Int8Array>(column).value(row));
      break;
    case ColumnType::int16:
      csvw_append_int(out, column_as<Int16Array>(column).value(row));
      break;
    case ColumnType::int32:
      csvw_append_int(out, column_as<Int32Array>(column).value(row));
      break;
    case ColumnType::int64:
      csvw_append_int(out, column_as<Int64Array>(column).value(row));
      break;
    case ColumnType::uint8:
      csvw_append_int(out, column_as<UInt8Array>(column).value(row));
      break;
    case ColumnType::uint16:
      csvw_append_int(out, column_as<UInt16Array>(column).value(row));
      break;
    case ColumnType::uint32:
      csvw_append_int(out, column_as<UInt32Array>(column).value(row));
      break;
    case ColumnType::uint64:
      csvw_append_int(out, column_as<UInt64Array>(column).value(row));
      break;
    case ColumnType::float32:
      csvw_append_real(out, column_as<FloatArray>(column).value(row));
      break;
    case ColumnType::float64:
      csvw_append_real(out, column_as<DoubleArray>(column).value(row));
      break;
    case ColumnType::boolean:
      out.append(column_as<BooleanArray>(column).value(row) ? "true" : "false");
      break;
    case ColumnType::string:
      out = column_as<StringArray>(column).value(row);
      break;
    case ColumnType::null:
      break;
  }
  return out;
}

/// Rows of cells written by rapidcsv.  A document keeps every cell as a
/// string, so the rows go through it in blocks.
class CsvwRows
{
public:
  explicit CsvwRows(bool quote)
      : m_document_ {std::string {},
                     rapidcsv::LabelParams {-1, -1},
                     rapidcsv::SeparatorParams {',',
                                                /*pTrim=*/false,
                                                /*pHasCR=*/false,
                                                /*pQuotedLinebreaks=*/true,
                                                /*pAutoQuote=*/quote}}
  {
  }

  void add(const std::vector<std::string>& cells)
  {
    m_document_.InsertRow<std::string>(m_rows_, cells);
    if (++m_rows_ == block_rows) {
      save();
    }
  }

  void add_header(const Table& table)
  {
    std::vector<std::string> names;
    names.reserve(table.num_columns());
    for (const auto& field : table.schema()->fields()) {
      names.push_back(field.name);
    }
    add(names);
  }

  void add_rows(const Table& table)
  {
    std::vector<std::shared_ptr<ColumnArray>> columns;
    columns.reserve(table.num_columns());
    for (std::size_t c = 0; c < table.num_columns(); ++c) {
      columns.push_back(table.column(c)->single_chunk());
    }
    std::vector<std::string> cells(columns.size());
    for (std::int64_t r = 0; r < table.num_rows(); ++r) {
      for (std::size_t c = 0; c < columns.size(); ++c) {
        cells[c] = csvw_cell_text(*columns[c], r);
      }
      add(cells);
    }
  }

  /// The CSV text of the rows added so far, which leave this object.
  [[nodiscard]] auto take() -> std::string
  {
    save();
    return std::move(m_out_).str();
  }

private:
  static constexpr std::size_t block_rows = 1024;

  void save()
  {
    m_document_.Save(m_out_);
    m_document_.Clear();
    m_rows_ = 0;
  }

  rapidcsv::Document m_document_;
  std::ostringstream m_out_;
  std::size_t m_rows_ {0};
};

}  // namespace

auto csv_cell_needs_quotes(std::string_view text) noexcept -> bool
{
  return text.find_first_of(",\"\r\n") != std::string_view::npos;
}

auto render_csv_rows(const Table& table) -> std::string
{
  CsvwRows rows {/*quote=*/true};
  rows.add_rows(table);
  return rows.take();
}

auto render_csv_table(const Table& table) -> std::string
{
  CsvwRows rows {/*quote=*/true};
  rows.add_header(table);
  rows.add_rows(table);
  return rows.take();
}

auto render_csv_table_unquoted(const Table& table)
    -> std::expected<std::string, std::string>
{
  for (const auto& field : table.schema()->fields()) {
    if (csv_cell_needs_quotes(field.name)) {
      return std::unexpected("CSV header name requires quoting: " + field.name);
    }
  }
  for (std::size_t c = 0; c < table.num_columns(); ++c) {
    const auto column = table.column(c)->single_chunk();
    if (column->type() != ColumnType::string) {
      continue;
    }
    for (std::int64_t r = 0; r < column->length(); ++r) {
      if (!column->is_null(r)
          && csv_cell_needs_quotes(column_as<StringArray>(*column).value(r)))
      {
        return std::unexpected(std::string {"CSV cell requires quoting"});
      }
    }
  }
  CsvwRows rows {/*quote=*/false};
  rows.add_header(table);
  rows.add_rows(table);
  return rows.take();
}

}  // namespace gtopt
