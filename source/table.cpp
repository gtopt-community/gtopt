/**
 * @file      table.cpp
 * @brief     gtopt's own columnar table (the no-Arrow table layer)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements include/gtopt/table.hpp.  Only built (and only reachable) in
 * ``GTOPT_USE_ARROW=OFF`` builds — with Arrow ON the Arrow backend of
 * ``arrow_types.hpp`` provides the same vocabulary.
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <numeric>
#include <system_error>
#include <type_traits>

#include <gtopt/arrow_types.hpp>
#include <gtopt/table.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] auto render_number(double v) -> std::string
{
  // Shortest round-trip, the same rendering the CSV writer uses.
  if (std::isnan(v)) {
    return "nan";
  }
  if (std::isinf(v)) {
    return v < 0 ? "-inf" : "inf";
  }
  std::array<char, 64> buf {};
  const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
  if (ec != std::errc {}) {
    return std::format("{}", v);
  }
  return {buf.data(), ptr};
}

template<typename T>
[[nodiscard]] auto render_integral(T v) -> std::string
{
  return std::format("{}", v);
}

}  // namespace

const std::string* KeyValueMetadata::get(std::string_view key) const noexcept
{
  for (std::size_t i = 0; i < m_keys_.size(); ++i) {
    if (m_keys_[i] == key) {
      return &m_values_[i];
    }
  }
  return nullptr;
}

auto Schema::get_field_index(std::string_view name) const noexcept
    -> std::ptrdiff_t
{
  for (std::size_t i = 0; i < m_fields_.size(); ++i) {
    if (m_fields_[i].name == name) {
      return static_cast<std::ptrdiff_t>(i);
    }
  }
  return -1;
}

const Field* Schema::get_field(std::string_view name) const noexcept
{
  const auto i = get_field_index(name);
  return i < 0 ? nullptr : &m_fields_[static_cast<std::size_t>(i)];
}

namespace
{

/// Column label of the "not a string column" error of a typed array.
[[nodiscard]] constexpr auto typed_array_label(ColumnType type) noexcept
    -> std::string_view
{
  switch (type) {
    case ColumnType::int8:
      return "int8";
    case ColumnType::int16:
      return "int16";
    case ColumnType::int32:
      return "int32";
    case ColumnType::int64:
      return "int64";
    case ColumnType::uint8:
      return "uint8";
    case ColumnType::uint16:
      return "uint16";
    case ColumnType::uint32:
      return "uint32";
    case ColumnType::uint64:
      return "uint64";
    case ColumnType::float32:
      return "float";
    case ColumnType::float64:
      return "double";
    default:
      return "non-string";
  }
}

}  // namespace

template<ColumnType Type>
auto detail::TypedArray<Type>::string_value(std::int64_t /*i*/) const
    -> std::string_view
{
  throw std::runtime_error(
      std::format("{} column is not a string column", typed_array_label(Type)));
}

template<ColumnType Type>
auto detail::TypedArray<Type>::value_to_string(std::int64_t i) const
    -> std::string
{
  if (is_null(i)) {
    return "null";
  }
  if constexpr (std::is_floating_point_v<value_type>) {
    return render_number(static_cast<double>(value(i)));
  } else {
    return render_integral(value(i));
  }
}

// Explicit instantiations: every virtual member of every typed array is
// emitted here (the header declares them `extern template`).
template class detail::TypedArray<ColumnType::int8>;
template class detail::TypedArray<ColumnType::int16>;
template class detail::TypedArray<ColumnType::int32>;
template class detail::TypedArray<ColumnType::int64>;
template class detail::TypedArray<ColumnType::uint8>;
template class detail::TypedArray<ColumnType::uint16>;
template class detail::TypedArray<ColumnType::uint32>;
template class detail::TypedArray<ColumnType::uint64>;
template class detail::TypedArray<ColumnType::float32>;
template class detail::TypedArray<ColumnType::float64>;

auto array_as_int32(const std::shared_ptr<ColumnArray>& a)
    -> std::shared_ptr<Int32Array>
{
  if (!a || a->type() != ColumnType::int32) {
    return {};
  }
  return std::static_pointer_cast<Int32Array>(a);
}

auto array_as_double(const std::shared_ptr<ColumnArray>& a)
    -> std::shared_ptr<DoubleArray>
{
  if (!a || a->type() != ColumnType::float64) {
    return {};
  }
  return std::static_pointer_cast<DoubleArray>(a);
}

auto array_as_float(const std::shared_ptr<ColumnArray>& a)
    -> std::shared_ptr<FloatArray>
{
  if (!a || a->type() != ColumnType::float32) {
    return {};
  }
  return std::static_pointer_cast<FloatArray>(a);
}

auto ChunkedArray::length() const -> std::int64_t
{
  std::int64_t n = 0;
  for (const auto& c : m_chunks_) {
    n += c->length();
  }
  return n;
}

auto ChunkedArray::null_count() const -> std::int64_t
{
  std::int64_t n = 0;
  for (const auto& c : m_chunks_) {
    for (std::int64_t i = 0; i < c->length(); ++i) {
      if (c->is_null(i)) {
        ++n;
      }
    }
  }
  return n;
}

auto ChunkedArray::single_chunk() const -> std::shared_ptr<ColumnArray>
{
  if (m_chunks_.size() != 1) {
    throw std::runtime_error(
        "multi-chunk column where a single chunk was expected");
  }
  return m_chunks_.front();
}

auto Table::get_column(std::string_view name) const noexcept
    -> std::shared_ptr<ChunkedArray>
{
  const auto i = m_schema_->get_field_index(name);
  if (i < 0) {
    return {};
  }
  return m_columns_[static_cast<std::size_t>(i)];
}

auto Table::get_column_expected(std::string_view name) const
    -> std::expected<std::shared_ptr<ChunkedArray>, std::string>
{
  auto col = get_column(name);
  if (!col) {
    return std::unexpected(std::format("table has no column '{}'", name));
  }
  return col;
}

auto table_get_column(const std::shared_ptr<Table>& table,
                      std::string_view name)
    -> std::expected<std::shared_ptr<ChunkedArray>, std::string>
{
  if (!table) {
    return std::unexpected("table is null");
  }
  return table->get_column_expected(name);
}

auto BooleanArray::string_value(std::int64_t /*i*/) const -> std::string_view
{
  throw std::runtime_error("bool column is not a string column");
}

auto BooleanArray::value_to_string(std::int64_t i) const -> std::string
{
  if (is_null(i)) {
    return "null";
  }
  return value(i) ? "true" : "false";
}

auto BooleanBuilder::finish() -> std::shared_ptr<ColumnArray>
{
  return std::make_shared<BooleanArray>(std::move(m_values_),
                                        std::move(m_nulls_));
}

auto StringArray::value_to_string(std::int64_t i) const -> std::string
{
  if (is_null(i)) {
    return "null";
  }
  return std::string(value(i));
}

auto StringBuilder::finish() -> std::shared_ptr<ColumnArray>
{
  return std::make_shared<StringArray>(std::move(m_values_),
                                       std::move(m_nulls_));
}

namespace
{

template<typename T>
void fill_nulls(std::vector<T>& values, std::vector<bool>& nulls, std::size_t n)
{
  values.resize(n);
  nulls.assign(n, true);
}

/// Convert every value of @p chunk (of @p source type) to T, preserving
/// nulls.  Returns {} when the source is not numeric.
template<typename T>
[[nodiscard]] auto cast_to_vector(const std::shared_ptr<ColumnArray>& chunk,
                                  ColumnType source)
    -> std::pair<std::vector<T>, std::vector<bool>>
{
  const auto n = static_cast<std::size_t>(chunk->length());
  std::vector<T> out;
  std::vector<bool> nulls;
  out.reserve(n);
  nulls.reserve(n);

  const auto push = [&](const auto& typed)
  {
    for (std::int64_t i = 0; i < chunk->length(); ++i) {
      if (chunk->is_null(i)) {
        out.push_back({});
        nulls.push_back(true);
      } else {
        out.push_back(static_cast<T>(typed->value(i)));
        nulls.push_back(false);
      }
    }
  };

  switch (source) {
    case ColumnType::int8:
      push(std::static_pointer_cast<Int8Array>(chunk));
      break;
    case ColumnType::int16:
      push(std::static_pointer_cast<Int16Array>(chunk));
      break;
    case ColumnType::int32:
      push(std::static_pointer_cast<Int32Array>(chunk));
      break;
    case ColumnType::int64:
      push(std::static_pointer_cast<Int64Array>(chunk));
      break;
    case ColumnType::uint8:
      push(std::static_pointer_cast<UInt8Array>(chunk));
      break;
    case ColumnType::uint16:
      push(std::static_pointer_cast<UInt16Array>(chunk));
      break;
    case ColumnType::uint32:
      push(std::static_pointer_cast<UInt32Array>(chunk));
      break;
    case ColumnType::uint64:
      push(std::static_pointer_cast<UInt64Array>(chunk));
      break;
    case ColumnType::float32:
      push(std::static_pointer_cast<FloatArray>(chunk));
      break;
    case ColumnType::float64:
      push(std::static_pointer_cast<DoubleArray>(chunk));
      break;
    default:
      return {};
  }
  return {std::move(out), std::move(nulls)};
}

}  // namespace

auto make_null_array(ColumnType type, std::int64_t n)
    -> std::shared_ptr<ColumnArray>
{
  const auto un = static_cast<std::size_t>(n);
  switch (type) {
    case ColumnType::int32: {
      std::vector<std::int32_t> v;
      std::vector<bool> nulls;
      fill_nulls(v, nulls, un);
      return std::make_shared<Int32Array>(std::move(v), std::move(nulls));
    }
    case ColumnType::int64: {
      std::vector<std::int64_t> v;
      std::vector<bool> nulls;
      fill_nulls(v, nulls, un);
      return std::make_shared<Int64Array>(std::move(v), std::move(nulls));
    }
    case ColumnType::float64: {
      std::vector<double> v;
      std::vector<bool> nulls;
      fill_nulls(v, nulls, un);
      return std::make_shared<DoubleArray>(std::move(v), std::move(nulls));
    }
    case ColumnType::boolean: {
      std::vector<bool> v;
      std::vector<bool> nulls;
      fill_nulls(v, nulls, un);
      return std::make_shared<BooleanArray>(std::move(v), std::move(nulls));
    }
    case ColumnType::string: {
      std::vector<std::string> v;
      std::vector<bool> nulls;
      fill_nulls(v, nulls, un);
      return std::make_shared<StringArray>(std::move(v), std::move(nulls));
    }
    case ColumnType::null:
      return std::make_shared<NullArray>(n);
    default:
      throw std::runtime_error(std::format(
          "make_null_array: unsupported type {}", column_type_name(type)));
  }
}

auto concatenate_chunks(const std::vector<std::shared_ptr<ColumnArray>>& chunks,
                        ColumnType type)
    -> std::expected<std::shared_ptr<ColumnArray>, std::string>
{
  std::int64_t total = 0;
  for (const auto& c : chunks) {
    if (!c || c->type() != type) {
      return std::unexpected(std::format(
          "concatenate_chunks: chunk of type {} where {} was expected",
          c ? std::string(column_type_name(c->type())) : std::string("null"),
          column_type_name(type)));
    }
    total += c->length();
  }
  switch (type) {
    case ColumnType::int32: {
      Int32Builder b;
      b.reserve(static_cast<std::size_t>(total));
      for (const auto& c : chunks) {
        const auto typed = std::static_pointer_cast<Int32Array>(c);
        for (std::int64_t i = 0; i < typed->length(); ++i) {
          if (typed->is_null(i)) {
            b.append_null();
          } else {
            b.append(typed->value(i));
          }
        }
      }
      return b.finish();
    }
    case ColumnType::int64: {
      Int64Builder b;
      b.reserve(static_cast<std::size_t>(total));
      for (const auto& c : chunks) {
        const auto typed = std::static_pointer_cast<Int64Array>(c);
        for (std::int64_t i = 0; i < typed->length(); ++i) {
          if (typed->is_null(i)) {
            b.append_null();
          } else {
            b.append(typed->value(i));
          }
        }
      }
      return b.finish();
    }
    case ColumnType::float64: {
      DoubleBuilder b;
      b.reserve(static_cast<std::size_t>(total));
      for (const auto& c : chunks) {
        const auto typed = std::static_pointer_cast<DoubleArray>(c);
        for (std::int64_t i = 0; i < typed->length(); ++i) {
          if (typed->is_null(i)) {
            b.append_null();
          } else {
            b.append(typed->value(i));
          }
        }
      }
      return b.finish();
    }
    case ColumnType::string: {
      StringBuilder b;
      b.reserve(static_cast<std::size_t>(total));
      for (const auto& c : chunks) {
        const auto typed = std::static_pointer_cast<StringArray>(c);
        for (std::int64_t i = 0; i < typed->length(); ++i) {
          if (typed->is_null(i)) {
            b.append_null();
          } else {
            b.append(typed->value(i));
          }
        }
      }
      return b.finish();
    }
    default:
      return std::unexpected(std::format(
          "concatenate_chunks: unsupported type {}", column_type_name(type)));
  }
}

auto cast_array(const std::shared_ptr<ColumnArray>& chunk, ColumnType target)
    -> std::expected<std::shared_ptr<ColumnArray>, std::string>
{
  if (!chunk) {
    return std::unexpected("cast_array: null chunk");
  }
  if (chunk->type() == target) {
    return chunk;
  }
  const auto source = chunk->type();
  switch (target) {
    case ColumnType::int32: {
      auto v = cast_to_vector<std::int32_t>(chunk, source);
      if (v.first.empty() && chunk->length() > 0) {
        break;
      }
      return std::make_shared<Int32Array>(std::move(v.first),
                                          std::move(v.second));
    }
    case ColumnType::int64: {
      auto v = cast_to_vector<std::int64_t>(chunk, source);
      if (v.first.empty() && chunk->length() > 0) {
        break;
      }
      return std::make_shared<Int64Array>(std::move(v.first),
                                          std::move(v.second));
    }
    case ColumnType::float64: {
      auto v = cast_to_vector<double>(chunk, source);
      if (v.first.empty() && chunk->length() > 0) {
        break;
      }
      return std::make_shared<DoubleArray>(std::move(v.first),
                                           std::move(v.second));
    }
    default:
      break;
  }
  return std::unexpected(std::format("cast_array: cannot cast {} to {}",
                                     column_type_name(source),
                                     column_type_name(target)));
}

auto cast_chunked(const std::shared_ptr<ChunkedArray>& col, ColumnType target)
    -> std::expected<std::shared_ptr<ChunkedArray>, std::string>
{
  if (!col) {
    return std::unexpected("cast_chunked: null column");
  }
  if (col->type() == target) {
    return col;
  }
  std::vector<std::shared_ptr<ColumnArray>> out;
  out.reserve(col->num_chunks());
  for (const auto& chunk : col->chunks()) {
    auto casted = cast_array(chunk, target);
    if (!casted) {
      return std::unexpected(casted.error());
    }
    out.push_back(std::move(*casted));
  }
  return std::make_shared<ChunkedArray>(std::move(out), target);
}

auto cast_to_int32_array(const std::shared_ptr<ColumnArray>& chunk)
    -> std::shared_ptr<Int32Array>
{
  if (!chunk) {
    return {};
  }
  const auto t = chunk->type();
  if (!is_integer_type(t)) {
    return {};
  }
  // Every value must fit int32.
  const auto check = [&]<typename A>(const std::shared_ptr<A>& a)
  {
    for (std::int64_t i = 0; i < a->length(); ++i) {
      if (!chunk->is_null(i) && !std::in_range<std::int32_t>(a->value(i))) {
        return false;
      }
    }
    return true;
  };
  bool fits = false;
  switch (t) {
    case ColumnType::int8:
      fits = check(std::static_pointer_cast<Int8Array>(chunk));
      break;
    case ColumnType::int16:
      fits = check(std::static_pointer_cast<Int16Array>(chunk));
      break;
    case ColumnType::int32:
      return std::static_pointer_cast<Int32Array>(chunk);
    case ColumnType::int64:
      fits = check(std::static_pointer_cast<Int64Array>(chunk));
      break;
    case ColumnType::uint8:
      fits = check(std::static_pointer_cast<UInt8Array>(chunk));
      break;
    case ColumnType::uint16:
      fits = check(std::static_pointer_cast<UInt16Array>(chunk));
      break;
    case ColumnType::uint32:
      fits = check(std::static_pointer_cast<UInt32Array>(chunk));
      break;
    case ColumnType::uint64:
      fits = check(std::static_pointer_cast<UInt64Array>(chunk));
      break;
    default:
      return {};
  }
  if (!fits) {
    return {};
  }
  auto casted = cast_array(chunk, ColumnType::int32);
  if (!casted) {
    return {};
  }
  return std::static_pointer_cast<Int32Array>(*casted);
}

auto as_int32_array(const std::shared_ptr<ColumnArray>& chunk)
    -> std::shared_ptr<Int32Array>
{
  if (!chunk || chunk->type() != ColumnType::int32) {
    return {};
  }
  return std::static_pointer_cast<Int32Array>(chunk);
}

auto cast_to_double_array(const std::shared_ptr<ColumnArray>& chunk)
    -> std::shared_ptr<DoubleArray>
{
  if (!chunk) {
    return {};
  }
  const auto t = chunk->type();
  if (t == ColumnType::float64) {
    return std::static_pointer_cast<DoubleArray>(chunk);
  }
  if (t == ColumnType::float32) {
    const auto n = chunk->length();
    std::vector<double> out;
    std::vector<bool> nulls;
    out.reserve(static_cast<std::size_t>(n));
    nulls.reserve(static_cast<std::size_t>(n));
    const auto f = std::static_pointer_cast<FloatArray>(chunk);
    for (std::int64_t i = 0; i < n; ++i) {
      if (chunk->is_null(i)) {
        out.push_back({});
        nulls.push_back(true);
      } else {
        out.push_back(static_cast<double>(f->value(i)));
        nulls.push_back(false);
      }
    }
    return std::make_shared<DoubleArray>(std::move(out), std::move(nulls));
  }
  return {};
}

auto make_table(std::vector<Field> fields,
                std::vector<std::shared_ptr<ColumnArray>> chunks,
                std::shared_ptr<KeyValueMetadata> metadata)
    -> std::shared_ptr<Table>
{
  if (fields.size() != chunks.size()) {
    throw std::runtime_error("make_table: field/chunk count mismatch");
  }
  std::int64_t num_rows = 0;
  std::vector<std::shared_ptr<ChunkedArray>> columns;
  columns.reserve(chunks.size());
  bool first = true;
  for (std::size_t i = 0; i < chunks.size(); ++i) {
    if (first) {
      num_rows = chunks[i]->length();
      first = false;
    } else if (chunks[i]->length() != num_rows) {
      throw std::runtime_error("make_table: columns of different lengths");
    }
    columns.push_back(
        std::make_shared<ChunkedArray>(std::move(chunks[i]), fields[i].type));
  }
  return std::make_shared<Table>(
      std::make_shared<Schema>(std::move(fields), std::move(metadata)),
      std::move(columns),
      num_rows);
}

#if !GTOPT_USE_ARROW
// The native GetColumn; with Arrow ON the Arrow-typed one lives in
// arrow_types.cpp (the alias names differ per backend, arrow_types.hpp).
auto GetColumn(const ArrowTable& table, std::string_view name)
    -> ArrowColumnResult
{
  if (!table) {
    return std::unexpected("table is null");
  }
  return table->get_column_expected(name);
}
#endif  // !GTOPT_USE_ARROW

}  // namespace gtopt
