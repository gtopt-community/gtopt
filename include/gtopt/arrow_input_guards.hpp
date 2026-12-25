/**
 * @file      arrow_input_guards.hpp
 * @brief     Fail-hard guards for Arrow tables loaded from Parquet / CSV
 * @date      2026-06-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt's LP build cannot tolerate ``NaN`` in input field values — a
 * ``NaN`` coefficient propagates into the matrix and every solver
 * (CPLEX, HiGHS, CLP, CBC) either refuses to start or returns garbage.
 * ``±Infinity`` is acceptable (the LP layer's ``is_infinity()`` guard
 * clamps anything ``≥ solver_infinity`` to the backend's own sentinel,
 * so the row/column bound becomes "unbounded"), but ``NaN`` has no
 * meaningful LP interpretation.
 *
 * It also cannot tolerate non-numeric columns from CSV input — Arrow's
 * default type inference silently falls back to a string column when a
 * value fails to parse as a number (e.g. ``"1,foo,3"``), masking the
 * data error.  gtopt rejects any non-integer / non-floating CSV column.
 *
 * This header exposes:
 *
 *   * :func:`gtopt::reject_nan_in_float_columns`  — called by the
 *     parquet readers in ``array_index_traits.cpp`` and
 *     ``sddp_cut_parquet.cpp`` immediately after Arrow materialises
 *     the table.
 *   * :func:`gtopt::reject_non_numeric_columns`  — called by the CSV
 *     reader in ``array_index_traits.cpp`` after Arrow's type-inference
 *     pass.  Integer columns are accepted (they implicitly convert to
 *     float downstream), as are Float32 / Float64 columns.  Any other
 *     column type triggers a hard fail with file / column context.
 *   * :func:`gtopt::reject_null_cells`  — called where an input table is
 *     loaded (``ArrayIndexBase::read_arrow_table``): an empty / ``NA`` /
 *     ``NaN`` cell is an error, never a silent 0.
 *   * :func:`gtopt::normalize_integer_columns_to_int32`  — called once
 *     where an input table is loaded (schedules, aperture tables,
 *     reserve-market tables, planning-bound checks): every integer column
 *     of any width (int8 … int64, uint8 … uint64; pandas and Arrow CSV
 *     default to int64) becomes the canonical int32, range-checked, so
 *     the readers downstream only ever see int32 (or double for an
 *     out-of-range value column).
 *
 * All throw ``std::runtime_error`` on the first violation so the user
 * gets a precise diagnosis instead of an opaque solver failure later.
 */

#pragma once

#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/type_traits.h>
#else
#  include <gtopt/table.hpp>  // IWYU pragma: export
#endif

namespace gtopt
{

#if GTOPT_USE_ARROW

/// Scan every Float32 / Float64 column of @p table for NaN cells; throw
/// ``std::runtime_error`` on the first NaN encountered.  Infinity is
/// allowed — only NaN is rejected.
///
/// @param table  Arrow table to scan (must not be ``nullptr``).
/// @param path   Source label (file path, table name, …) — included
///               verbatim in the error message so the user can locate
///               the offending input.
/// @throws std::runtime_error  on the first NaN cell, with the column
///         name and chunked-array row index (relative to column start).
///
/// @note Pointer arithmetic into Arrow's contiguous chunk buffers is
///       suppressed for clang-tidy — Arrow's ``raw_values()`` contract
///       guarantees a valid ``length()``-sized array, which is the
///       interpretation the bounds-pointer-arithmetic check cannot
///       prove on its own.
inline void reject_nan_in_float_columns(const arrow::Table& table,
                                        std::string_view path)
{
  const auto& schema = *table.schema();
  for (int col_i = 0; col_i < table.num_columns(); ++col_i) {
    const auto& field = *schema.field(col_i);
    const auto type_id = field.type()->id();
    if (type_id != arrow::Type::DOUBLE && type_id != arrow::Type::FLOAT) {
      continue;
    }

    const auto& column = *table.column(col_i);
    int64_t row_offset = 0;
    for (const auto& chunk : column.chunks()) {
      const auto length = chunk->length();
      if (type_id == arrow::Type::DOUBLE) {
        const auto* data =
            std::static_pointer_cast<arrow::DoubleArray>(chunk)->raw_values();
        for (int64_t i = 0; i < length; ++i) {
          if (std::isnan(data[i])) {
            throw std::runtime_error(std::format(
                "Parquet input '{}' column '{}' row {}: NaN values are "
                "not allowed (gtopt rejects NaN inputs; ±Infinity is "
                "acceptable and clamped to solver infinity)",
                path,
                field.name(),
                row_offset + i));
          }
        }
      } else {
        const auto* data =
            std::static_pointer_cast<arrow::FloatArray>(chunk)->raw_values();
        for (int64_t i = 0; i < length; ++i) {
          if (std::isnan(data[i])) {
            throw std::runtime_error(std::format(
                "Parquet input '{}' column '{}' row {}: NaN values are "
                "not allowed (gtopt rejects NaN inputs; ±Infinity is "
                "acceptable and clamped to solver infinity)",
                path,
                field.name(),
                row_offset + i));
          }
        }
      }
      row_offset += length;
    }
  }
}

/// Scan every column of @p table for non-numeric types; throw
/// ``std::runtime_error`` if any column has a type that is neither
/// integer nor floating-point.  Integer columns (Int8 … Int64,
/// UInt8 … UInt64) are accepted because they implicitly convert to
/// double downstream, satisfying the user-stated rule that ``"1, 1.0,
/// -5"`` is a valid mixed numeric column.
///
/// Use this on tables returned by Arrow's CSV ``TableReader::Read``,
/// whose type-inference pass silently falls back to ``String`` whenever
/// a single non-numeric token appears (e.g. ``"1, foo, 3"``) — exactly
/// the failure mode we want surfaced loudly rather than absorbed into
/// the LP build.
///
/// @param table  Arrow table to scan (must not be ``nullptr``).
/// @param path   Source label (file path, table name, …) — included
///               verbatim in the error message.
/// @throws std::runtime_error  on the first non-numeric column, naming
///         the column and its inferred Arrow type.
inline void reject_non_numeric_columns(const arrow::Table& table,
                                       std::string_view path)
{
  const auto& schema = *table.schema();
  for (int col_i = 0; col_i < table.num_columns(); ++col_i) {
    const auto& field = *schema.field(col_i);
    const auto& type = *field.type();
    if (arrow::is_integer(type.id()) || arrow::is_floating(type.id())) {
      continue;
    }
    throw std::runtime_error(std::format(
        "CSV input '{}' column '{}': inferred Arrow type '{}' is not "
        "numeric.  gtopt requires every CSV column to parse as integer "
        "or float (e.g. '1, 1.0, -5' OK, '1, foo, 3' rejected).  Check "
        "the source CSV for stray non-numeric tokens.",
        path,
        field.name(),
        type.ToString()));
  }
}

/// Scan every column of @p table for null cells (an empty CSV field, or
/// one Arrow reads as null: `NA`, `NaN`, `null`, ...; a Parquet null) and
/// throw ``std::runtime_error`` on the first one, naming the source, the
/// column and the data row.  A null cell has no value: the schedule
/// readers used to read it as 0 (or as whatever the null slot held), so
/// a blank spreadsheet cell silently became a zero demand, capacity or
/// cost.  Opt-out: `options.input_options.null_cells = "zero"`.
///
/// @param table  Arrow table to scan (must not be ``nullptr``).
/// @param path   Source label (file path, table name, ...).
/// @throws std::runtime_error  on the first null cell.
inline void reject_null_cells(const arrow::Table& table, std::string_view path)
{
  const auto& schema = *table.schema();
  for (int col_i = 0; col_i < table.num_columns(); ++col_i) {
    const auto& column = *table.column(col_i);
    if (column.null_count() == 0) {
      continue;
    }
    int64_t row_offset = 0;
    for (const auto& chunk : column.chunks()) {
      for (int64_t i = 0; i < chunk->length(); ++i) {
        if (chunk->IsNull(i)) {
          throw std::runtime_error(std::format(
              "input '{}' column '{}' data row {}: empty / NA / NaN cell "
              "({} such cell(s) in the column).  gtopt does not read a "
              "missing value as 0: fill in the value (write 0 where 0 is "
              "meant), or set options.input_options.null_cells = \"zero\" "
              "for the legacy read",
              path,
              schema.field(col_i)->name(),
              row_offset + i + 1,
              column.null_count()));
        }
      }
      row_offset += chunk->length();
    }
  }
}

namespace detail
{

/// One non-int32 integer column of a loaded input table, as int32
/// (every value in range) or, for a value column (anything but the
/// `uid` / `scenario` / `stage` / `block` index columns), as double
/// (exact up to 2^53).  Throws naming the file, column, row and value.
template<typename ArrayT>
[[nodiscard]] inline auto normalize_int_column(const arrow::ChunkedArray& col,
                                               std::string_view name,
                                               std::string_view path)
    -> std::shared_ptr<arrow::ChunkedArray>
{
  // Downcasts are guarded by the caller's type_id() switch.
  const auto typed = [](const std::shared_ptr<arrow::Array>& chunk)
  { return std::static_pointer_cast<ArrayT>(chunk); };
  const auto out_of_range = [&](int64_t row, auto v)
  {
    return std::runtime_error(std::format(
        "input '{}' column '{}' row {}: integer {} is outside the int32 "
        "range gtopt uses for uids, indices and integer schedules",
        path,
        name,
        row,
        v));
  };

  bool fits = true;
  for (const auto& chunk : col.chunks()) {
    const auto arr = typed(chunk);
    for (int64_t i = 0; i < arr->length() && fits; ++i) {
      fits = arr->IsNull(i) || std::in_range<std::int32_t>(arr->Value(i));
    }
  }

  arrow::ArrayVector out;
  out.reserve(static_cast<std::size_t>(col.num_chunks()));
  int64_t row_base = 0;
  if (fits) {
    for (const auto& chunk : col.chunks()) {
      const auto arr = typed(chunk);
      arrow::Int32Builder b;
      if (!b.Reserve(arr->length()).ok()) {
        throw std::runtime_error(
            std::format("input '{}': out of memory", path));
      }
      for (int64_t i = 0; i < arr->length(); ++i) {
        if (arr->IsNull(i)) {
          b.UnsafeAppendNull();
        } else {
          b.UnsafeAppend(static_cast<std::int32_t>(arr->Value(i)));
        }
      }
      std::shared_ptr<arrow::Array> a;
      if (!b.Finish(&a).ok()) {
        throw std::runtime_error(
            std::format("input '{}': out of memory", path));
      }
      out.push_back(std::move(a));
    }
    return std::make_shared<arrow::ChunkedArray>(std::move(out),
                                                 arrow::int32());
  }

  // Index / uid columns must fit int32.  A value column (long `value`,
  // wide `uid:N`) of a real schedule may hold large integral numbers
  // (Arrow CSV infers "3000000000" as int64): read it as double, exactly;
  // an integer schedule then rejects it when the column is read as int32.
  constexpr std::int64_t max_exact = std::int64_t {1} << 53;
  if (name == "uid" || name == "scenario" || name == "stage" || name == "block")
  {
    for (const auto& chunk : col.chunks()) {
      const auto arr = typed(chunk);
      for (int64_t i = 0; i < arr->length(); ++i) {
        if (!arr->IsNull(i) && !std::in_range<std::int32_t>(arr->Value(i))) {
          throw out_of_range(row_base + i, arr->Value(i));
        }
      }
      row_base += arr->length();
    }
  }
  for (const auto& chunk : col.chunks()) {
    const auto arr = typed(chunk);
    arrow::DoubleBuilder b;
    if (!b.Reserve(arr->length()).ok()) {
      throw std::runtime_error(std::format("input '{}': out of memory", path));
    }
    for (int64_t i = 0; i < arr->length(); ++i) {
      if (arr->IsNull(i)) {
        b.UnsafeAppendNull();
        continue;
      }
      const auto v = arr->Value(i);
      if (std::cmp_greater(v, max_exact) || std::cmp_less(v, -max_exact)) {
        throw out_of_range(row_base + i, v);
      }
      b.UnsafeAppend(static_cast<double>(v));
    }
    std::shared_ptr<arrow::Array> a;
    if (!b.Finish(&a).ok()) {
      throw std::runtime_error(std::format("input '{}': out of memory", path));
    }
    row_base += arr->length();
    out.push_back(std::move(a));
  }
  return std::make_shared<arrow::ChunkedArray>(std::move(out),
                                               arrow::float64());
}

}  // namespace detail

/// Normalise the integer columns of an input table once, at read time:
/// every integer column that is not int32 (int8, int16, int64, uint8,
/// uint16, uint32, uint64) becomes int32 when all its values fit, so the
/// schedule, uid and index readers downstream only handle int32 (a 64-bit
/// 4294967297 can never silently truncate to 1).  Nulls stay nulls.  A
/// value outside int32 throws ``std::runtime_error`` naming @p path, the
/// column, row and value for the `uid` / `scenario` / `stage` / `block`
/// index columns; a value column (long `value`, wide `uid:N`) is read as
/// double instead (a real schedule may hold 3e9; an integer schedule
/// rejects it when the column is read as int32).  int32 and floating
/// columns are left unchanged.
[[nodiscard]] inline auto normalize_integer_columns_to_int32(
    const std::shared_ptr<arrow::Table>& table, std::string_view path)
    -> std::shared_ptr<arrow::Table>
{
  if (!table) {
    return table;
  }
  const auto& schema = *table->schema();
  bool changed = false;
  arrow::FieldVector fields;
  std::vector<std::shared_ptr<arrow::ChunkedArray>> cols;
  for (int c = 0; c < table->num_columns(); ++c) {
    const auto& field = schema.field(c);
    const auto& col = *table->column(c);
    const auto& name = field->name();
    std::shared_ptr<arrow::ChunkedArray> normalized;
    switch (field->type()->id()) {
      case arrow::Type::INT8:
        normalized =
            detail::normalize_int_column<arrow::Int8Array>(col, name, path);
        break;
      case arrow::Type::INT16:
        normalized =
            detail::normalize_int_column<arrow::Int16Array>(col, name, path);
        break;
      case arrow::Type::INT64:
        normalized =
            detail::normalize_int_column<arrow::Int64Array>(col, name, path);
        break;
      case arrow::Type::UINT8:
        normalized =
            detail::normalize_int_column<arrow::UInt8Array>(col, name, path);
        break;
      case arrow::Type::UINT16:
        normalized =
            detail::normalize_int_column<arrow::UInt16Array>(col, name, path);
        break;
      case arrow::Type::UINT32:
        normalized =
            detail::normalize_int_column<arrow::UInt32Array>(col, name, path);
        break;
      case arrow::Type::UINT64:
        normalized =
            detail::normalize_int_column<arrow::UInt64Array>(col, name, path);
        break;
      default:
        break;
    }
    if (normalized) {
      changed = true;
      fields.push_back(field->WithType(normalized->type()));
      cols.push_back(std::move(normalized));
    } else {
      fields.push_back(field);
      cols.push_back(table->column(c));
    }
  }
  if (!changed) {
    return table;
  }
  // Keep the schema key-value metadata (cut manifests, provenance).
  return arrow::Table::Make(arrow::schema(std::move(fields), schema.metadata()),
                            std::move(cols),
                            table->num_rows());
}

#else  // GTOPT_USE_ARROW — the same guards over gtopt's own table

/// Scan every Float32 / Float64 column of @p table for NaN cells; throw
/// on the first (the identical contract as the Arrow backend's overload).
inline void reject_nan_in_float_columns(const Table& table,
                                        std::string_view path)
{
  const auto& fields = table.schema()->fields();
  for (std::size_t col_i = 0; col_i < fields.size(); ++col_i) {
    const auto& field = fields[col_i];
    if (field.type != ColumnType::float64 && field.type != ColumnType::float32)
    {
      continue;
    }
    for (const auto& chunk : table.column(col_i)->chunks()) {
      const auto length = chunk->length();
      if (field.type == ColumnType::float64) {
        const auto* data = std::static_pointer_cast<DoubleArray>(chunk)->raw();
        for (std::int64_t i = 0; i < length; ++i) {
          if (std::isnan(data[i])) {
            throw std::runtime_error(std::format(
                "Parquet input '{}' column '{}' row {}: NaN values are "
                "not allowed (gtopt rejects NaN inputs; ±Infinity is "
                "acceptable and clamped to solver infinity)",
                path,
                field.name,
                i));
          }
        }
      } else {
        const auto* data = std::static_pointer_cast<FloatArray>(chunk)->raw();
        for (std::int64_t i = 0; i < length; ++i) {
          if (std::isnan(data[i])) {
            throw std::runtime_error(std::format(
                "Parquet input '{}' column '{}' row {}: NaN values are "
                "not allowed (gtopt rejects NaN inputs; ±Infinity is "
                "acceptable and clamped to solver infinity)",
                path,
                field.name,
                i));
          }
        }
      }
    }
  }
}

/// Scan every column of @p table for non-numeric types; throw on the
/// first (the identical contract as the Arrow backend's overload).
inline void reject_non_numeric_columns(const Table& table,
                                       std::string_view path)
{
  const auto& fields = table.schema()->fields();
  for (std::size_t col_i = 0; col_i < fields.size(); ++col_i) {
    const auto& field = fields[col_i];
    if (is_numeric_type(field.type)) {
      continue;
    }
    throw std::runtime_error(std::format(
        "CSV input '{}' column '{}': inferred type '{}' is not "
        "numeric.  gtopt requires every CSV column to parse as integer "
        "or float (e.g. '1, 1.0, -5' OK, '1, foo, 3' rejected).  Check "
        "the source CSV for stray non-numeric tokens.",
        path,
        field.name,
        column_type_name(field.type)));
  }
}

/// Scan every column of @p table for null cells; throw on the first (the
/// identical contract as the Arrow backend's overload).
inline void reject_null_cells(const Table& table, std::string_view path)
{
  const auto& fields = table.schema()->fields();
  for (std::size_t col_i = 0; col_i < fields.size(); ++col_i) {
    const auto& column = *table.column(col_i);
    if (column.null_count() == 0) {
      continue;
    }
    std::int64_t row_offset = 0;
    for (const auto& chunk : column.chunks()) {
      for (std::int64_t i = 0; i < chunk->length(); ++i) {
        if (chunk->is_null(i)) {
          throw std::runtime_error(std::format(
              "input '{}' column '{}' data row {}: empty / NA / NaN cell "
              "({} such cell(s) in the column).  gtopt does not read a "
              "missing value as 0: fill in the value (write 0 where 0 is "
              "meant), or set options.input_options.null_cells = \"zero\" "
              "for the legacy read",
              path,
              fields[col_i].name,
              row_offset + i + 1,
              column.null_count()));
        }
      }
      row_offset += chunk->length();
    }
  }
}

namespace detail
{

/// One non-int32 integer column of a loaded input table, as int32
/// (every value in range) or, for a value column, as double (exact up
/// to 2^53).  Throws naming the file, column, row and value — the same
/// contract as the Arrow backend's overload.
[[nodiscard]] inline auto value_fits_int32(
    const std::shared_ptr<ColumnArray>& chunk, std::int64_t i) noexcept -> bool
{
  switch (chunk->type()) {
    case ColumnType::int8:
      return std::in_range<std::int32_t>(
          std::static_pointer_cast<Int8Array>(chunk)->value(i));
    case ColumnType::int16:
      return std::in_range<std::int32_t>(
          std::static_pointer_cast<Int16Array>(chunk)->value(i));
    case ColumnType::int32:
      return true;
    case ColumnType::int64:
      return std::in_range<std::int32_t>(
          std::static_pointer_cast<Int64Array>(chunk)->value(i));
    case ColumnType::uint8:
      return std::in_range<std::int32_t>(
          std::static_pointer_cast<UInt8Array>(chunk)->value(i));
    case ColumnType::uint16:
      return std::in_range<std::int32_t>(
          std::static_pointer_cast<UInt16Array>(chunk)->value(i));
    case ColumnType::uint32:
      return std::in_range<std::int32_t>(
          std::static_pointer_cast<UInt32Array>(chunk)->value(i));
    case ColumnType::uint64:
      return std::static_pointer_cast<UInt64Array>(chunk)->value(i)
          <= static_cast<std::uint64_t>(
                 std::numeric_limits<std::int32_t>::max());
    default:
      return false;
  }
}

[[nodiscard]] inline auto value_fits_exact_double(
    const std::shared_ptr<ColumnArray>& chunk, std::int64_t i) noexcept -> bool
{
  constexpr std::int64_t max_exact = std::int64_t {1} << 53;
  switch (chunk->type()) {
    case ColumnType::int64: {
      const auto v = std::static_pointer_cast<Int64Array>(chunk)->value(i);
      return std::cmp_greater_equal(v, -max_exact)
          && std::cmp_less_equal(v, max_exact);
    }
    case ColumnType::uint64:
      return std::static_pointer_cast<UInt64Array>(chunk)->value(i)
          <= static_cast<std::uint64_t>(max_exact);
    default:
      // Every other integer width is exactly representable as double.
      return true;
  }
}

[[nodiscard]] inline auto value_text(const std::shared_ptr<ColumnArray>& chunk,
                                     std::int64_t i) -> std::string
{
  return chunk->value_to_string(i);
}

/// One non-int32 integer column of a loaded input table, as int32
/// (every value in range) or, for a value column, as double (exact up
/// to 2^53).  Throws naming the file, column, row and value — the same
/// contract as the Arrow backend's overload.
[[nodiscard]] inline auto normalize_int_column(
    const std::shared_ptr<ChunkedArray>& col,
    std::string_view name,
    std::string_view path) -> std::shared_ptr<ChunkedArray>
{
  const auto out_of_range = [&](std::int64_t row, const std::string& v)
  {
    return std::runtime_error(std::format(
        "input '{}' column '{}' row {}: integer {} is outside the int32 "
        "range gtopt uses for uids, indices and integer schedules",
        path,
        name,
        row,
        v));
  };

  bool fits = true;
  for (const auto& chunk : col->chunks()) {
    for (std::int64_t i = 0; i < chunk->length() && fits; ++i) {
      fits = chunk->is_null(i) || value_fits_int32(chunk, i);
    }
  }

  if (fits) {
    auto casted = cast_chunked(col, ColumnType::int32);
    if (!casted) {
      throw std::runtime_error(std::format("input '{}': out of memory", path));
    }
    return std::move(*casted);
  }

  // Index / uid columns must fit int32.  A value column (long `value`,
  // wide `uid:N`) of a real schedule may hold large integral numbers
  // (CSV inference reads "3000000000" as int64): read it as double,
  // exactly; an integer schedule then rejects it when the column is read
  // as int32.
  if (name == "uid" || name == "scenario" || name == "stage" || name == "block")
  {
    std::int64_t row_base = 0;
    for (const auto& chunk : col->chunks()) {
      for (std::int64_t i = 0; i < chunk->length(); ++i) {
        if (!chunk->is_null(i) && !value_fits_int32(chunk, i)) {
          throw out_of_range(row_base + i, value_text(chunk, i));
        }
      }
      row_base += chunk->length();
    }
  }
  std::int64_t row_base = 0;
  for (const auto& chunk : col->chunks()) {
    for (std::int64_t i = 0; i < chunk->length(); ++i) {
      if (!chunk->is_null(i) && !value_fits_exact_double(chunk, i)) {
        throw out_of_range(row_base + i, value_text(chunk, i));
      }
    }
    row_base += chunk->length();
  }
  auto casted = cast_chunked(col, ColumnType::float64);
  if (!casted) {
    throw std::runtime_error(std::format("input '{}': out of memory", path));
  }
  return std::move(*casted);
}

}  // namespace detail

/// Normalise the integer columns of an input table once, at read time —
/// the identical contract as the Arrow backend's overload (every integer
/// column that is not int32 becomes int32 when all its values fit; the
/// `uid` / `scenario` / `stage` / `block` index columns throw on an
/// out-of-range value; a value column is read as double instead).
[[nodiscard]] inline auto normalize_integer_columns_to_int32(
    const std::shared_ptr<Table>& table, std::string_view path)
    -> std::shared_ptr<Table>
{
  if (!table) {
    return table;
  }
  const auto& schema = *table->schema();
  bool changed = false;
  std::vector<Field> fields;
  std::vector<std::shared_ptr<ChunkedArray>> cols;
  for (std::size_t c = 0; c < schema.num_fields(); ++c) {
    const auto& field = schema.field(c);
    std::shared_ptr<ChunkedArray> normalized;
    switch (field.type) {
      case ColumnType::int8:
      case ColumnType::int16:
      case ColumnType::int64:
      case ColumnType::uint8:
      case ColumnType::uint16:
      case ColumnType::uint32:
      case ColumnType::uint64:
        normalized =
            detail::normalize_int_column(table->column(c), field.name, path);
        break;
      default:
        break;
    }
    if (normalized) {
      changed = true;
      fields.push_back({.name = field.name, .type = normalized->type()});
      cols.push_back(std::move(normalized));
    } else {
      fields.push_back(field);
      cols.push_back(table->column(c));
    }
  }
  if (!changed) {
    return table;
  }
  // Keep the schema key-value metadata (cut manifests, provenance).
  return std::make_shared<Table>(
      std::make_shared<Schema>(std::move(fields), schema.metadata()),
      std::move(cols),
      table->num_rows());
}

#endif  // GTOPT_USE_ARROW

}  // namespace gtopt
