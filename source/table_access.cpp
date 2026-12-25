/**
 * @file      table_access.cpp
 * @brief     Build and read a numeric table, the same with and without Arrow
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <ranges>
#include <utility>

#include <gtopt/table_access.hpp>
#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif

namespace gtopt
{

// ─── RealTableBuilder ────────────────────────────────────────────────────

namespace
{

[[nodiscard]] std::shared_ptr<SchemaRef> ta_real_schema(
    std::span<const std::string> names)
{
#if GTOPT_USE_ARROW
  arrow::FieldVector fields;
  fields.reserve(names.size());
  for (const auto& n : names) {
    fields.push_back(arrow::field(n, arrow::float64(), /*nullable=*/false));
  }
  return arrow::schema(std::move(fields));
#else
  std::vector<Field> fields;
  fields.reserve(names.size());
  for (const auto& n : names) {
    fields.push_back({.name = n, .type = ColumnType::float64});
  }
  return std::make_shared<Schema>(std::move(fields));
#endif
}

}  // namespace

RealTableBuilder::RealTableBuilder(std::span<const std::string> names,
                                   std::size_t capacity)
    : m_schema_(ta_real_schema(names))
    , m_columns_(names.size())
    , m_capacity_(std::max<std::size_t>(capacity, 1))
{
  m_tile_.reserve(std::min(tile_rows, m_capacity_) * m_columns_);
}

std::expected<void, std::string> RealTableBuilder::push(
    std::span<const double> head, std::span<const double> tail)
{
  if (head.size() + tail.size() != m_columns_) {
    return std::unexpected(std::format("a row of {} values for {} columns",
                                       head.size() + tail.size(),
                                       m_columns_));
  }
  if (full()) {
    return std::unexpected(
        std::format("the table already has its {} rows", m_capacity_));
  }
  // Not append_range: libstdc++ 14 does not have it.
  m_tile_.insert(m_tile_.end(), head.begin(), head.end());
  m_tile_.insert(m_tile_.end(), tail.begin(), tail.end());
  ++m_rows_;
  if (m_rows_ % tile_rows == 0 || full()) {
    return store_tile();
  }
  return {};
}

std::expected<void, std::string> RealTableBuilder::store_tile()
{
  const auto rows = m_rows_ - m_stored_;
  if (rows == 0) {
    return {};
  }
#if GTOPT_USE_ARROW
  // a table that is still held keeps its values
  if (m_values_ == nullptr || (m_stored_ == 0 && m_values_.use_count() > 1)) {
    auto buffer = arrow::AllocateBuffer(
        static_cast<std::int64_t>(m_capacity_ * m_columns_ * sizeof(double)));
    if (!buffer.ok()) {
      return std::unexpected(buffer.status().ToString());
    }
    m_values_ = std::move(*buffer);
  }
  auto* const base = m_values_->mutable_data_as<double>();
  const auto column = [&](std::size_t k) { return base + (k * m_capacity_); };
#else
  if (m_stored_ == 0) {
    m_values_.resize(m_columns_);
    for (auto& v : m_values_) {
      v.resize(m_capacity_);
    }
  }
  const auto column = [&](std::size_t k) { return m_values_[k].data(); };
#endif
  constexpr std::size_t tile_columns = 16;
  for (std::size_t k0 = 0; k0 < m_columns_; k0 += tile_columns) {
    const auto k1 = std::min(k0 + tile_columns, m_columns_);
    for (std::size_t r = 0; r < rows; ++r) {
      const auto* const from = m_tile_.data() + (r * m_columns_);
      for (std::size_t k = k0; k < k1; ++k) {
        column(k)[m_stored_ + r] = from[k];
      }
    }
  }
  m_tile_.clear();
  m_stored_ = m_rows_;
  return {};
}

std::expected<ArrowTable, std::string> RealTableBuilder::take()
{
  if (auto stored = store_tile(); !stored) {
    return std::unexpected(std::move(stored.error()));
  }
  const auto rows = static_cast<std::int64_t>(std::exchange(m_rows_, 0));
  m_stored_ = 0;
#if GTOPT_USE_ARROW
  arrow::ArrayVector arrays;
  arrays.reserve(m_columns_);
  const auto bytes = rows * static_cast<std::int64_t>(sizeof(double));
  for (std::size_t k = 0; k < m_columns_; ++k) {
    arrays.push_back(std::make_shared<arrow::DoubleArray>(
        rows,
        rows == 0 ? std::make_shared<arrow::Buffer>(nullptr, 0)
                  : arrow::SliceBuffer(m_values_,
                                       static_cast<std::int64_t>(
                                           k * m_capacity_ * sizeof(double)),
                                       bytes)));
  }
  return arrow::Table::Make(m_schema_, arrays, rows);
#else
  std::vector<std::shared_ptr<ChunkedArray>> columns;
  columns.reserve(m_columns_);
  m_values_.resize(m_columns_);
  for (auto& v : m_values_) {
    v.resize(static_cast<std::size_t>(rows));
    columns.push_back(std::make_shared<ChunkedArray>(
        std::make_shared<DoubleArray>(std::move(v), std::vector<bool> {}),
        ColumnType::float64));
  }
  m_values_.clear();
  return std::make_shared<Table>(m_schema_, std::move(columns), rows);
#endif
}

// ─── TableView ───────────────────────────────────────────────────────────

namespace
{

/// The values of @p chunk as reals onto @p out; false: not a numeric type
/// `TableView::numbers` reads.
#if GTOPT_USE_ARROW
template<typename Array>
void ta_append_as(const arrow::Array& chunk, std::vector<double>& out)
{
  const auto& a = dynamic_cast<const Array&>(chunk);
  const std::span values {a.raw_values(), static_cast<std::size_t>(a.length())};
  out.insert(out.end(), values.begin(), values.end());
}

[[nodiscard]] bool ta_append(const arrow::Array& chunk,
                             std::vector<double>& out)
{
  switch (chunk.type_id()) {
    case arrow::Type::DOUBLE:
      ta_append_as<arrow::DoubleArray>(chunk, out);
      return true;
    case arrow::Type::FLOAT:
      ta_append_as<arrow::FloatArray>(chunk, out);
      return true;
    case arrow::Type::INT64:
      ta_append_as<arrow::Int64Array>(chunk, out);
      return true;
    case arrow::Type::INT32:
      ta_append_as<arrow::Int32Array>(chunk, out);
      return true;
    default:
      return false;
  }
}
#else
template<typename Array>
void ta_append_as(const ColumnArray& chunk, std::vector<double>& out)
{
  const auto& a = column_as<Array>(chunk);
  const std::span values {a.raw(), static_cast<std::size_t>(a.length())};
  out.insert(out.end(), values.begin(), values.end());
}

[[nodiscard]] bool ta_append(const ColumnArray& chunk, std::vector<double>& out)
{
  switch (chunk.type()) {
    case ColumnType::float64:
      ta_append_as<DoubleArray>(chunk, out);
      return true;
    case ColumnType::float32:
      ta_append_as<FloatArray>(chunk, out);
      return true;
    case ColumnType::int64:
      ta_append_as<Int64Array>(chunk, out);
      return true;
    case ColumnType::int32:
      ta_append_as<Int32Array>(chunk, out);
      return true;
    default:
      return false;
  }
}
#endif

/// The chunk of @p column that holds @p row and the row in it; no chunk:
/// no such row, or a null cell.
[[nodiscard]] std::pair<std::shared_ptr<ArrayElement>, std::int64_t> ta_cell(
    const ArrowChunkedArray& column, std::int64_t row)
{
  if (column == nullptr || row < 0) {
    return {};
  }
  for (const auto& chunk : column->chunks()) {
    if (row < chunk->length()) {
      return chunk->IsNull(row)
          ? std::pair {std::shared_ptr<ArrayElement> {}, std::int64_t {0}}
          : std::pair {chunk, row};
    }
    row -= chunk->length();
  }
  return {};
}

}  // namespace

std::int64_t TableView::num_rows() const noexcept
{
  return m_table_->num_rows();
}

std::vector<std::string> TableView::column_names() const
{
#if GTOPT_USE_ARROW
  return m_table_->schema()->field_names();
#else
  const auto schema = m_table_->schema();
  return schema->fields() | std::views::transform(&Field::name)
      | std::ranges::to<std::vector>();
#endif
}

bool TableView::has(std::string_view column) const
{
  return m_table_->GetColumnByName(std::string {column}) != nullptr;
}

std::optional<double> TableView::number(std::int64_t row,
                                        std::string_view column) const
{
  const auto [chunk, i] =
      ta_cell(m_table_->GetColumnByName(std::string {column}), row);
  if (chunk == nullptr) {
    return std::nullopt;
  }
#if GTOPT_USE_ARROW
  switch (chunk->type_id()) {
    case arrow::Type::DOUBLE:
      return dynamic_cast<const arrow::DoubleArray&>(*chunk).Value(i);
    case arrow::Type::FLOAT:
      return dynamic_cast<const arrow::FloatArray&>(*chunk).Value(i);
    case arrow::Type::INT64:
      return static_cast<double>(
          dynamic_cast<const arrow::Int64Array&>(*chunk).Value(i));
    case arrow::Type::INT32:
      return dynamic_cast<const arrow::Int32Array&>(*chunk).Value(i);
    case arrow::Type::BOOL:
      return dynamic_cast<const arrow::BooleanArray&>(*chunk).Value(i) ? 1.0
                                                                       : 0.0;
    default:
      return std::nullopt;
  }
#else
  switch (chunk->type()) {
    case ColumnType::float64:
      return column_as<DoubleArray>(*chunk).value(i);
    case ColumnType::float32:
      return column_as<FloatArray>(*chunk).value(i);
    case ColumnType::int64:
      return static_cast<double>(column_as<Int64Array>(*chunk).value(i));
    case ColumnType::int32:
      return column_as<Int32Array>(*chunk).value(i);
    case ColumnType::boolean:
      return column_as<BooleanArray>(*chunk).value(i) ? 1.0 : 0.0;
    default:
      return std::nullopt;
  }
#endif
}

std::optional<std::string> TableView::text(std::int64_t row,
                                           std::string_view column) const
{
  const auto [chunk, i] =
      ta_cell(m_table_->GetColumnByName(std::string {column}), row);
  if (chunk == nullptr) {
    return std::nullopt;
  }
#if GTOPT_USE_ARROW
  const auto cell = chunk->GetScalar(i);
  return cell.ok() ? std::optional {(*cell)->ToString()} : std::nullopt;
#else
  return chunk->value_to_string(i);
#endif
}

std::expected<std::optional<std::vector<double>>, std::string>
TableView::numbers(std::string_view column) const
{
  const auto col = m_table_->GetColumnByName(std::string {column});
  if (col == nullptr) {
    return std::optional<std::vector<double>> {};
  }
  std::vector<double> out;
  out.reserve(static_cast<std::size_t>(col->length()));
  for (const auto& chunk : col->chunks()) {
#if GTOPT_USE_ARROW
    const bool nulls = chunk->null_count() > 0;
    const auto type = [&] { return chunk->type()->ToString(); };
#else
    const bool nulls =
        std::ranges::any_of(std::views::iota(std::int64_t {0}, chunk->length()),
                            [&](std::int64_t i) { return chunk->is_null(i); });
    const auto type = [&] { return column_type_name(chunk->type()); };
#endif
    if (nulls) {
      return std::unexpected(
          std::format("column '{}' has empty cells", column));
    }
    if (!ta_append(*chunk, out)) {
      return std::unexpected(
          std::format("column '{}' is not numeric ({})", column, type()));
    }
  }
  return std::optional {std::move(out)};
}

}  // namespace gtopt
