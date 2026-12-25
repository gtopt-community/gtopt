/**
 * @file      arrow_types.cpp
 * @brief     Out-of-line Arrow helpers of arrow_types.hpp
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Kept out of the header so that arrow_types.hpp needs only
 * arrow/type_fwd.h (see the note there).
 */

#include <cstdint>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/arrow_types.hpp>

#if GTOPT_USE_ARROW

namespace gtopt
{

// is_compatible_int32_type spells out arrow::is_integer (the header
// needs only arrow/type_fwd.h); keep the two in step for every type id.
static_assert(
    []
    {
      for (int id = 0; id < arrow::Type::MAX_ID; ++id) {
        const auto type_id = static_cast<arrow::Type::type>(id);
        if (is_compatible_int32_type(type_id) != arrow::is_integer(type_id)) {
          return false;
        }
      }
      return true;
    }());

namespace
{

/**
 * @brief Convert an integer Arrow array chunk of any width to Int32Array
 * @param chunk The Arrow array chunk (its concrete type is SourceArrayType)
 * @return The Int32Array (nullptr only when Arrow cannot allocate)
 * @throws std::out_of_range naming the row and value when a value is
 *         outside int32 (never truncated silently)
 */
template<typename SourceArrayType>
auto widen_to_int32_array(const arrow::Array& chunk)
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
auto widen_to_double_array(const arrow::Array& chunk)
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

}  // namespace

auto GetColumn(const ArrowTable& table, std::string_view name)
    -> ArrowColumnResult
{
  return table->GetColumnByName(std::string(name));
}

auto cast_to_int32_array(const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::Int32Array>
{
  if (!chunk) {
    return nullptr;
  }
  switch (chunk->type_id()) {
    case arrow::Type::INT32:
      return std::static_pointer_cast<arrow::Int32Array>(chunk);
    case arrow::Type::INT8:
      return widen_to_int32_array<arrow::Int8Array>(*chunk);
    case arrow::Type::INT16:
      return widen_to_int32_array<arrow::Int16Array>(*chunk);
    case arrow::Type::INT64:
      return widen_to_int32_array<arrow::Int64Array>(*chunk);
    case arrow::Type::UINT8:
      return widen_to_int32_array<arrow::UInt8Array>(*chunk);
    case arrow::Type::UINT16:
      return widen_to_int32_array<arrow::UInt16Array>(*chunk);
    case arrow::Type::UINT32:
      return widen_to_int32_array<arrow::UInt32Array>(*chunk);
    case arrow::Type::UINT64:
      return widen_to_int32_array<arrow::UInt64Array>(*chunk);
    default:
      return nullptr;
  }
}

auto as_int32_array(const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::Int32Array>
{
  return chunk && chunk->type_id() == arrow::Type::INT32
      ? std::static_pointer_cast<arrow::Int32Array>(chunk)
      : nullptr;
}

auto cast_to_double_array(const std::shared_ptr<arrow::Array>& chunk)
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
    return widen_to_double_array<arrow::FloatArray>(*chunk);
  }

  return nullptr;
}

}  // namespace gtopt

#endif  // GTOPT_USE_ARROW
