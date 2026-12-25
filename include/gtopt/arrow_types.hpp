#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

// The table vocabulary of every LP element.  Two backends, selected by
// GTOPT_USE_ARROW (CMake, PUBLIC compile definition):
//
//   * GTOPT_USE_ARROW=1 (default): Apache Arrow.  This header carries only
//     Arrow forward declarations so it stays cheap in every translation
//     unit that includes it (the full Arrow API is ~1 s per .cpp); a .cpp
//     that calls Arrow member functions includes the Arrow headers it
//     uses itself.
//   * GTOPT_USE_ARROW=0 (issue #1053, small platforms): gtopt's own
//     columnar table (include/gtopt/table.hpp) — no Arrow anywhere.
//
// The typedefs below are backend-independent names; the Arrow backend
// spells them over arrow:: classes, the native backend over gtopt's.

#if GTOPT_USE_ARROW

#  include <arrow/type_fwd.h>

namespace gtopt
{

using ArrowIndex = int64_t;
using ArrowField = std::shared_ptr<arrow::Field>;
using ArrowArray = std::shared_ptr<arrow::Array>;
using ArrowTable = std::shared_ptr<arrow::Table>;

using ArrowChunkedArray = std::shared_ptr<arrow::ChunkedArray>;
using ArrowColumnResult = arrow::Result<ArrowChunkedArray>;

/// The typed int32 chunk of the backend — the uid columns of input tables.
using ArrowInt32Array = std::shared_ptr<arrow::Int32Array>;

/// The chunk element type of the backend (`arrow::Array` / the native
/// `ColumnArray`) — for code that names a chunk pointer.
using ArrayElement = arrow::Array;

/// Reference to a table object (for `const Table&` parameters that stay
/// valid whatever the backend).
using TableRef = arrow::Table;
/// Reference to a schema object (arrow::Schema with Arrow ON).
using SchemaRef = arrow::Schema;

/// Index type of a table's columns / a chunked column's chunks
/// (`num_columns()`, `column(i)`, `field(i)`, `num_chunks()`, `chunk(i)`):
/// `int` in Arrow, `std::size_t` in the native table.  Loops over columns
/// or chunks shared by both backends use these, so neither build needs a
/// cast.
using ColumnIndex = int;
using ChunkIndex = int;

/// @p i (a non-negative `int` column position) as a `ColumnIndex`.
[[nodiscard]] constexpr auto as_column_index(int i) noexcept -> ColumnIndex
{
  return i;
}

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

#else  // GTOPT_USE_ARROW

#  include <expected>
#  include <string>

#  include <gtopt/table.hpp>  // IWYU pragma: export

namespace gtopt
{

using ArrowIndex = std::int64_t;
using ArrowField = std::shared_ptr<Field>;
using ArrowArray = std::shared_ptr<ColumnArray>;
using ArrowTable = std::shared_ptr<Table>;

using ArrowChunkedArray = std::shared_ptr<ChunkedArray>;
using ArrowColumnResult = std::expected<ArrowChunkedArray, std::string>;

/// The typed int32 chunk of the backend — the uid columns of input tables.
using ArrowInt32Array = std::shared_ptr<Int32Array>;

/// The chunk element type of the backend (see the Arrow backend above).
using ArrayElement = ColumnArray;

/// Reference to a table object (see the Arrow backend above).
using TableRef = Table;
/// Reference to a schema object (gtopt::Schema here).
using SchemaRef = Schema;

/// Index type of columns / chunks (see the Arrow branch): `std::size_t`.
using ColumnIndex = std::size_t;
using ChunkIndex = std::size_t;

/// @p i (a non-negative `int` column position) as a `ColumnIndex`.
[[nodiscard]] constexpr auto as_column_index(int i) noexcept -> ColumnIndex
{
  return static_cast<std::size_t>(i);
}

/// Get column by name with explicit error checking
[[nodiscard]] auto GetColumn(const ArrowTable& table, std::string_view name)
    -> ArrowColumnResult;

/// Vocabulary of the ON backend kept compilable with Arrow OFF: the
/// map/index headers inherit `ArrowTraits<Uid>` but never call it without
/// Arrow (the uid column type is int32 on both backends).
template<typename T>
struct ArrowTraits
{
};

/// The ColumnType equivalents of the Arrow-backend checks (same names).
[[nodiscard]] constexpr auto is_compatible_int32_type(ColumnType t) noexcept
    -> bool
{
  return is_integer_type(t);
}

[[nodiscard]] constexpr auto is_compatible_double_type(ColumnType t) noexcept
    -> bool
{
  return is_floating_type(t);
}

}  // namespace gtopt

#endif  // GTOPT_USE_ARROW
