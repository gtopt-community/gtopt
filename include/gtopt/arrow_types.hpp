#pragma once

#include <cstdint>
#include <format>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <arrow/api.h>
#include <arrow/table.h>
#include <arrow/type.h>
#include <arrow/type_fwd.h>
#include <arrow/type_traits.h>

namespace gtopt
{

using ArrowIndex = int64_t;
using ArrowField = std::shared_ptr<arrow::Field>;
using ArrowArray = std::shared_ptr<arrow::Array>;
using ArrowTable = std::shared_ptr<arrow::Table>;

using ArrowChunkedArray = std::shared_ptr<arrow::ChunkedArray>;
using ArrowColumnResult = arrow::Result<ArrowChunkedArray>;

/// Get column by name with explicit error checking
inline auto GetColumn(const ArrowTable& table, std::string_view name)
    -> ArrowColumnResult
{
  return table->GetColumnByName(std::string(name));
}

template<typename Uid>
struct ArrowTraits
{
};

template<>
struct ArrowTraits<int>
{
  using Type = arrow::Int32Type;
  static auto type() { return arrow::int32(); }
};

template<>
struct ArrowTraits<int16_t>
{
  using Type = arrow::Int32Type;
  static auto type() { return arrow::int32(); }
};

template<>
struct ArrowTraits<int8_t>
{
  using Type = arrow::Int32Type;
  static auto type() { return arrow::int32(); }
};

template<>
struct ArrowTraits<double>
{
  using Type = arrow::DoubleType;
  static auto type() { return arrow::float64(); }
};

/**
 * @brief Check if an Arrow type is an integer type that can be cast to
 *        int32 (value by value, range-checked)
 * @param type_id The Arrow type id to check
 * @return true for every signed and unsigned integer width (int8 … int64,
 *         uint8 … uint64)
 */
constexpr auto is_compatible_int32_type(arrow::Type::type type_id) -> bool
{
  return arrow::is_integer(type_id);
}

/**
 * @brief Check if an Arrow type is a compatible floating-point type that can
 *        be cast to double
 * @param type_id The Arrow type id to check
 * @return true if the type is float or double
 */
constexpr auto is_compatible_double_type(arrow::Type::type type_id) -> bool
{
  return type_id == arrow::Type::FLOAT || type_id == arrow::Type::DOUBLE;
}

namespace detail
{

/**
 * @brief Convert an integer Arrow array chunk of any width to Int32Array
 * @param chunk The Arrow array chunk (its concrete type is SourceArrayType)
 * @return The Int32Array (nullptr only when Arrow cannot allocate)
 * @throws std::out_of_range naming the row and value when a value is
 *         outside int32 (never truncated silently)
 */
template<typename SourceArrayType>
inline auto widen_to_int32_array(const arrow::Array& chunk)
    -> std::shared_ptr<arrow::Int32Array>
{
  const auto& src = static_cast<const SourceArrayType&>(
      chunk);  // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
  arrow::Int32Builder builder;
  auto st = builder.Reserve(chunk.length());
  if (!st.ok()) {
    return nullptr;
  }
  for (int64_t i = 0; i < chunk.length(); ++i) {
    if (src.IsNull(i)) {
      builder.UnsafeAppendNull();
    } else if (std::in_range<int32_t>(src.Value(i))) {
      builder.UnsafeAppend(static_cast<int32_t>(src.Value(i)));
    } else {
      throw std::out_of_range(std::format(
          "row {}: integer {} is outside the int32 range", i, src.Value(i)));
    }
  }
  std::shared_ptr<arrow::Array> result;
  st = builder.Finish(&result);
  if (!st.ok()) {
    return nullptr;
  }
  return std::static_pointer_cast<arrow::Int32Array>(result);
}

template<typename SourceArrayType>
inline auto widen_to_double_array(const arrow::Array& chunk)
    -> std::shared_ptr<arrow::DoubleArray>
{
  const auto& src = static_cast<const SourceArrayType&>(
      chunk);  // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
  arrow::DoubleBuilder builder;
  auto st = builder.Reserve(chunk.length());
  if (!st.ok()) {
    return nullptr;
  }
  for (int64_t i = 0; i < chunk.length(); ++i) {
    if (src.IsNull(i)) {
      builder.UnsafeAppendNull();
    } else {
      builder.UnsafeAppend(static_cast<double>(src.Value(i)));
    }
  }
  std::shared_ptr<arrow::Array> result;
  st = builder.Finish(&result);
  if (!st.ok()) {
    return nullptr;
  }
  return std::static_pointer_cast<arrow::DoubleArray>(result);
}

}  // namespace detail

/**
 * @brief Cast an integer Arrow array chunk of any width (int8 … int64,
 *        uint8 … uint64) to Int32Array, range-checked
 *
 * Input tables are normalised once at read time
 * (`normalize_integer_columns_to_int32`, arrow_input_guards.hpp), so the
 * input readers only ever see int32; this is the per-chunk primitive.
 *
 * @param chunk The Arrow array chunk to cast
 * @return The Int32Array, or nullptr when @p chunk is null or not an
 *         integer array
 * @throws std::out_of_range when a value is outside int32
 */
inline auto cast_to_int32_array(const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::Int32Array>
{
  if (!chunk) {
    return nullptr;
  }
  switch (chunk->type_id()) {
    case arrow::Type::INT32:
      return std::static_pointer_cast<arrow::Int32Array>(chunk);
    case arrow::Type::INT8:
      return detail::widen_to_int32_array<arrow::Int8Array>(*chunk);
    case arrow::Type::INT16:
      return detail::widen_to_int32_array<arrow::Int16Array>(*chunk);
    case arrow::Type::INT64:
      return detail::widen_to_int32_array<arrow::Int64Array>(*chunk);
    case arrow::Type::UINT8:
      return detail::widen_to_int32_array<arrow::UInt8Array>(*chunk);
    case arrow::Type::UINT16:
      return detail::widen_to_int32_array<arrow::UInt16Array>(*chunk);
    case arrow::Type::UINT32:
      return detail::widen_to_int32_array<arrow::UInt32Array>(*chunk);
    case arrow::Type::UINT64:
      return detail::widen_to_int32_array<arrow::UInt64Array>(*chunk);
    default:
      return nullptr;
  }
}

/**
 * @brief The chunk as Int32Array when it is int32, else nullptr
 *
 * For readers of input tables, which are normalised to int32 once at read
 * time (`normalize_integer_columns_to_int32`): any other integer width
 * reaching them is a missed normalisation, never converted here.
 */
inline auto as_int32_array(const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::Int32Array>
{
  return chunk && chunk->type_id() == arrow::Type::INT32
      ? std::static_pointer_cast<arrow::Int32Array>(chunk)
      : nullptr;
}

/**
 * @brief Cast an Arrow array chunk to DoubleArray, handling float32 widening
 * @param chunk The Arrow array chunk to cast
 * @return A shared pointer to a DoubleArray, or nullptr if the type is
 *         incompatible
 */
inline auto cast_to_double_array(const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::DoubleArray>
{
  if (!chunk) {
    return nullptr;
  }

  const auto tid = chunk->type_id();

  if (tid == arrow::Type::DOUBLE) {
    return std::static_pointer_cast<arrow::DoubleArray>(chunk);
  }

  if (tid == arrow::Type::FLOAT) {
    return detail::widen_to_double_array<arrow::FloatArray>(*chunk);
  }

  return nullptr;
}

}  // namespace gtopt
