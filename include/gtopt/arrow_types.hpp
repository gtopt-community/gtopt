#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

// Forward declarations only: this header is reached by every LP element
// through the schedule traits, so it must not pull in the full Arrow API
// (arrow/api.h costs ~1 s of every translation unit).  A .cpp that calls
// Arrow member functions includes the Arrow headers it uses itself.
#include <arrow/type_fwd.h>

namespace gtopt
{

using ArrowIndex = int64_t;
using ArrowField = std::shared_ptr<arrow::Field>;
using ArrowArray = std::shared_ptr<arrow::Array>;
using ArrowTable = std::shared_ptr<arrow::Table>;

using ArrowChunkedArray = std::shared_ptr<arrow::ChunkedArray>;
using ArrowColumnResult = arrow::Result<ArrowChunkedArray>;

/// Get column by name with explicit error checking
[[nodiscard]] auto GetColumn(const ArrowTable& table, std::string_view name)
    -> ArrowColumnResult;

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
  // Same set as arrow::is_integer (arrow/type_traits.h), spelled out so
  // this header needs only arrow/type_fwd.h.
  switch (type_id) {
    case arrow::Type::INT8:
    case arrow::Type::INT16:
    case arrow::Type::INT32:
    case arrow::Type::INT64:
    case arrow::Type::UINT8:
    case arrow::Type::UINT16:
    case arrow::Type::UINT32:
    case arrow::Type::UINT64:
      return true;
    default:
      return false;
  }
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
[[nodiscard]] auto cast_to_int32_array(
    const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::Int32Array>;

/**
 * @brief The chunk as Int32Array when it is int32, else nullptr
 *
 * For readers of input tables, which are normalised to int32 once at read
 * time (`normalize_integer_columns_to_int32`): any other integer width
 * reaching them is a missed normalisation, never converted here.
 */
[[nodiscard]] auto as_int32_array(const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::Int32Array>;

/**
 * @brief Cast an Arrow array chunk to DoubleArray, handling float32 widening
 * @param chunk The Arrow array chunk to cast
 * @return A shared pointer to a DoubleArray, or nullptr if the type is
 *         incompatible
 */
[[nodiscard]] auto cast_to_double_array(
    const std::shared_ptr<arrow::Array>& chunk)
    -> std::shared_ptr<arrow::DoubleArray>;

}  // namespace gtopt
