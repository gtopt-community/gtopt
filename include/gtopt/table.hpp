/**
 * @file      table.hpp
 * @brief     gtopt's own columnar table (the no-Arrow table layer)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The Apache Arrow replacement used when gtopt is built with
 * ``-DGTOPT_USE_ARROW=OFF`` (issue #1053: CSV without Arrow for small
 * platforms).  Only the slice of Arrow's type system and API that gtopt
 * actually uses is implemented: typed immutable column chunks
 * (:class:`ColumnArray`), a :class:`ChunkedArray` (gtopt only ever builds
 * single-chunk columns, but the readers speak in chunks), a :class:`Table`
 * with a flat :class:`Schema` and key-value metadata, and the mutable
 * builders (``Int32Builder``, ``DoubleBuilder``, ``StringBuilder``,
 * ``BooleanBuilder``) the output writers fill row by row.
 *
 * The vocabulary deliberately mirrors Arrow's (``length()``, ``Value(i)``,
 * ``IsNull(i)``, ``chunk(0)``, ``GetColumnByName``) so the two backends read
 * side by side in the same translation units behind ``#if GTOPT_USE_ARROW``.
 * Nothing here throws in accessors; builders throw ``std::runtime_error``
 * only on a type mismatch (a programming error, same as Arrow's builders).
 *
 * Column types are the subset of ``arrow::Type::type`` gtopt produces or
 * reads; :func:`column_type_name` renders the Arrow spelling
 * (``"int32"``, ``"double"``, ``"utf8"`` ...) for diagnostics.
 */

#pragma once

#include <cassert>
#include <cstdint>
#include <expected>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gtopt
{

/// The subset of Arrow's type ids gtopt uses.  ``int64`` only ever appears
/// transiently (CSV type inference) before
/// ``normalize_integer_columns_to_int32``; ``float32`` only from a Parquet
/// input, i.e. never in an ``GTOPT_USE_ARROW=OFF`` build.
enum class ColumnType : std::int8_t
{
  int8,
  int16,
  int32,
  int64,
  uint8,
  uint16,
  uint32,
  uint64,
  float32,
  float64,
  boolean,
  string,
  null,
};

[[nodiscard]] constexpr auto is_integer_type(ColumnType t) noexcept -> bool
{
  return (t >= ColumnType::int8 && t <= ColumnType::uint64);
}

[[nodiscard]] constexpr auto is_floating_type(ColumnType t) noexcept -> bool
{
  return t == ColumnType::float32 || t == ColumnType::float64;
}

[[nodiscard]] constexpr auto is_numeric_type(ColumnType t) noexcept -> bool
{
  return is_integer_type(t) || is_floating_type(t);
}

/// The Arrow spelling of @p t ("int32", "double", "utf8", "bool", "null").
[[nodiscard]] constexpr auto column_type_name(ColumnType t) noexcept
    -> std::string_view
{
  switch (t) {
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
    case ColumnType::boolean:
      return "bool";
    case ColumnType::string:
      return "utf8";
    case ColumnType::null:
      return "null";
  }
  return "unknown";
}

/// Key-value table metadata (the Arrow ``KeyValueMetadata`` equivalent:
/// run ids, cut manifests, provenance).  Immutable once made.
class KeyValueMetadata
{
public:
  KeyValueMetadata() = default;
  KeyValueMetadata(std::vector<std::string> keys,
                   std::vector<std::string> values)
      : m_keys_(std::move(keys))
      , m_values_(std::move(values))
  {
  }

  [[nodiscard]] std::size_t size() const noexcept { return m_keys_.size(); }
  [[nodiscard]] const std::vector<std::string>& keys() const noexcept
  {
    return m_keys_;
  }
  [[nodiscard]] const std::vector<std::string>& values() const noexcept
  {
    return m_values_;
  }
  /// Value of @p key, or nullptr.
  [[nodiscard]] const std::string* get(std::string_view key) const noexcept;

private:
  std::vector<std::string> m_keys_;
  std::vector<std::string> m_values_;
};

/// One schema field: a column name and its type.
struct Field
{
  std::string name;
  ColumnType type {ColumnType::null};

  [[nodiscard]] friend auto operator==(const Field& a, const Field& b) noexcept
      -> bool
  {
    return a.type == b.type && a.name == b.name;
  }
};

/// Flat schema: ordered fields plus optional key-value metadata.
class Schema
{
public:
  Schema() = default;
  explicit Schema(std::vector<Field> fields,
                  std::shared_ptr<KeyValueMetadata> metadata = {})
      : m_fields_(std::move(fields))
      , m_metadata_(std::move(metadata))
  {
  }

  [[nodiscard]] std::size_t num_fields() const noexcept
  {
    return m_fields_.size();
  }
  [[nodiscard]] const std::vector<Field>& fields() const noexcept
  {
    return m_fields_;
  }
  [[nodiscard]] const Field& field(std::size_t i) const { return m_fields_[i]; }
  /// Index of the field @p name, or -1.
  [[nodiscard]] auto get_field_index(std::string_view name) const noexcept
      -> std::ptrdiff_t;
  /// Field @p name, or nullptr.
  [[nodiscard]] const Field* get_field(std::string_view name) const noexcept;
  [[nodiscard]] std::shared_ptr<KeyValueMetadata> metadata() const noexcept
  {
    return m_metadata_;
  }

private:
  std::vector<Field> m_fields_;
  std::shared_ptr<KeyValueMetadata> m_metadata_;
};

class ColumnArray;

/// One immutable column chunk.  Values are contiguous; nulls are tracked in
/// a bitmap (no sentinel values, so NaN stays data).
class ColumnArray
{
public:
  ColumnArray(const ColumnArray&) = delete;
  ColumnArray(ColumnArray&&) = delete;
  auto operator=(const ColumnArray&) -> ColumnArray& = delete;
  auto operator=(ColumnArray&&) -> ColumnArray& = delete;
  virtual ~ColumnArray() = default;

  [[nodiscard]] virtual ColumnType type() const noexcept = 0;
  [[nodiscard]] virtual std::int64_t length() const noexcept = 0;
  [[nodiscard]] virtual bool is_null(std::int64_t i) const = 0;
  /// Arrow-spelled alias of `is_null` (shared reader code compiles on
  /// both backends unchanged).
  [[nodiscard]] bool IsNull(std::int64_t i) const { return is_null(i); }
  /// Value @p i of a string column; throws when out of range or not string.
  [[nodiscard]] virtual auto string_value(std::int64_t i) const
      -> std::string_view = 0;
  /// Render value @p i (null → "null") for diagnostics.
  [[nodiscard]] virtual auto value_to_string(std::int64_t i) const
      -> std::string = 0;

protected:
  ColumnArray() = default;
};

namespace detail
{

/// The storage type behind each ColumnType.
template<ColumnType T>
struct column_storage;
template<>
struct column_storage<ColumnType::int8>
{
  using type = std::int8_t;
};
template<>
struct column_storage<ColumnType::int16>
{
  using type = std::int16_t;
};
template<>
struct column_storage<ColumnType::int32>
{
  using type = std::int32_t;
};
template<>
struct column_storage<ColumnType::int64>
{
  using type = std::int64_t;
};
template<>
struct column_storage<ColumnType::uint8>
{
  using type = std::uint8_t;
};
template<>
struct column_storage<ColumnType::uint16>
{
  using type = std::uint16_t;
};
template<>
struct column_storage<ColumnType::uint32>
{
  using type = std::uint32_t;
};
template<>
struct column_storage<ColumnType::uint64>
{
  using type = std::uint64_t;
};
template<>
struct column_storage<ColumnType::float32>
{
  using type = float;
};
template<>
struct column_storage<ColumnType::float64>
{
  using type = double;
};

template<ColumnType Type>
class TypedArray final : public ColumnArray
{
public:
  using value_type = typename column_storage<Type>::type;
  /// The `type()` tag of every chunk of this class (see `column_as`).
  static constexpr ColumnType column_type = Type;

  TypedArray(std::vector<value_type> values, std::vector<bool> nulls)
      : m_values_(std::move(values))
      , m_nulls_(std::move(nulls))
  {
    if (m_nulls_.empty() && !m_values_.empty()) {
      m_nulls_.assign(m_values_.size(), false);
    }
  }

  [[nodiscard]] ColumnType type() const noexcept override { return Type; }
  [[nodiscard]] std::int64_t length() const noexcept override
  {
    return static_cast<std::int64_t>(m_values_.size());
  }
  [[nodiscard]] bool is_null(std::int64_t i) const override
  {
    return m_nulls_[static_cast<std::size_t>(i)];
  }
  [[nodiscard]] auto value(std::int64_t i) const -> value_type
  {
    return m_values_[static_cast<std::size_t>(i)];
  }
  /// Arrow-spelled alias of `value` (see `Array::IsNull`).
  [[nodiscard]] auto Value(std::int64_t i) const -> value_type
  {
    return value(i);
  }
  [[nodiscard]] auto raw() const noexcept -> const value_type*
  {
    return m_values_.data();
  }
  [[nodiscard]] auto string_value(std::int64_t i) const
      -> std::string_view override;
  [[nodiscard]] auto value_to_string(std::int64_t i) const
      -> std::string override;

private:
  std::vector<value_type> m_values_;
  std::vector<bool> m_nulls_;
};

// Explicitly instantiated in table.cpp (every virtual member is emitted
// there once).
extern template class TypedArray<ColumnType::int8>;
extern template class TypedArray<ColumnType::int16>;
extern template class TypedArray<ColumnType::int32>;
extern template class TypedArray<ColumnType::int64>;
extern template class TypedArray<ColumnType::uint8>;
extern template class TypedArray<ColumnType::uint16>;
extern template class TypedArray<ColumnType::uint32>;
extern template class TypedArray<ColumnType::uint64>;
extern template class TypedArray<ColumnType::float32>;
extern template class TypedArray<ColumnType::float64>;

}  // namespace detail

/// Concrete typed arrays (``Int32Array`` etc.), the Arrow names minus the
/// namespace.  ``Value(i)`` mirrors ``arrow::NumericArray::Value``.
using Int8Array = detail::TypedArray<ColumnType::int8>;
using Int16Array = detail::TypedArray<ColumnType::int16>;
using Int32Array = detail::TypedArray<ColumnType::int32>;
using Int64Array = detail::TypedArray<ColumnType::int64>;
using UInt8Array = detail::TypedArray<ColumnType::uint8>;
using UInt16Array = detail::TypedArray<ColumnType::uint16>;
using UInt32Array = detail::TypedArray<ColumnType::uint32>;
using UInt64Array = detail::TypedArray<ColumnType::uint64>;
using FloatArray = detail::TypedArray<ColumnType::float32>;
using DoubleArray = detail::TypedArray<ColumnType::float64>;

/// Dynamic-typed accessors used by the ported readers.
[[nodiscard]] auto array_as_int32(const std::shared_ptr<ColumnArray>& a)
    -> std::shared_ptr<Int32Array>;
[[nodiscard]] auto array_as_double(const std::shared_ptr<ColumnArray>& a)
    -> std::shared_ptr<DoubleArray>;
[[nodiscard]] auto array_as_float(const std::shared_ptr<ColumnArray>& a)
    -> std::shared_ptr<FloatArray>;

/// A column: one or more chunks (gtopt builds single-chunk columns; the
/// chunk API exists so the readers keep their Arrow shape).
class ChunkedArray
{
public:
  explicit ChunkedArray(std::shared_ptr<ColumnArray> chunk, ColumnType type)
      : m_chunks_ {std::move(chunk)}
      , m_type_(type)
  {
  }
  ChunkedArray(std::vector<std::shared_ptr<ColumnArray>> chunks,
               ColumnType type)
      : m_chunks_(std::move(chunks))
      , m_type_(type)
  {
  }

  [[nodiscard]] ColumnType type() const noexcept { return m_type_; }
  [[nodiscard]] std::size_t num_chunks() const noexcept
  {
    return m_chunks_.size();
  }
  [[nodiscard]] const std::vector<std::shared_ptr<ColumnArray>>& chunks()
      const noexcept
  {
    return m_chunks_;
  }
  [[nodiscard]] std::shared_ptr<ColumnArray> chunk(std::size_t i) const
  {
    return m_chunks_.at(i);
  }
  [[nodiscard]] std::int64_t length() const;
  [[nodiscard]] std::int64_t null_count() const;

  /// Single chunk with the column's values (gtopt columns are built
  /// single-chunk; throws on a multi-chunk column).
  [[nodiscard]] auto single_chunk() const -> std::shared_ptr<ColumnArray>;

private:
  std::vector<std::shared_ptr<ColumnArray>> m_chunks_;
  ColumnType m_type_;
};

/// A per-column type override of a typed CSV read (both table backends).
struct ColumnTypeOverride
{
  std::string name;
  ColumnType type {ColumnType::null};
  /// A declared-but-absent column is added all-null (arrow's
  /// ``include_missing_columns``, used for the scenario/stage/block uid
  /// columns of the model-input reader).
  bool include_if_missing {false};
};

/// The override list of a typed CSV read.
using SchemaOverrides = std::vector<ColumnTypeOverride>;

/// Columnar table: flat schema + one chunked column per field.
class Table
{
public:
  Table(std::shared_ptr<Schema> schema,
        std::vector<std::shared_ptr<ChunkedArray>> columns,
        std::int64_t num_rows)
      : m_schema_(std::move(schema))
      , m_columns_(std::move(columns))
      , m_num_rows_(num_rows)
  {
  }

  [[nodiscard]] std::int64_t num_rows() const noexcept { return m_num_rows_; }
  [[nodiscard]] std::size_t num_columns() const noexcept
  {
    return m_columns_.size();
  }
  [[nodiscard]] std::shared_ptr<Schema> schema() const noexcept
  {
    return m_schema_;
  }
  [[nodiscard]] std::shared_ptr<ChunkedArray> column(std::size_t i) const
  {
    return m_columns_.at(i);
  }
  /// Column of field @p name, or nullptr.
  [[nodiscard]] auto get_column(std::string_view name) const noexcept
      -> std::shared_ptr<ChunkedArray>;
  /// Arrow-spelled alias of `get_column` (see `Array::IsNull`).
  [[nodiscard]] auto GetColumnByName(std::string_view name) const noexcept
      -> std::shared_ptr<ChunkedArray>
  {
    return get_column(name);
  }
  /// Arrow's own signature (`const std::string&`), so shared code that
  /// builds a `std::string` for Arrow passes it here unconverted.
  [[nodiscard]] auto GetColumnByName(const std::string& name) const noexcept
      -> std::shared_ptr<ChunkedArray>
  {
    return get_column(name);
  }
  /// String literals: exact match, not ambiguous between the two above.
  [[nodiscard]] auto GetColumnByName(const char* name) const noexcept
      -> std::shared_ptr<ChunkedArray>
  {
    return get_column(name);
  }
  /// Column of field @p name; expected error naming the table when absent.
  [[nodiscard]] auto get_column_expected(std::string_view name) const
      -> std::expected<std::shared_ptr<ChunkedArray>, std::string>;

private:
  std::shared_ptr<Schema> m_schema_;
  std::vector<std::shared_ptr<ChunkedArray>> m_columns_;
  std::int64_t m_num_rows_;
};

/// Column of @p table named @p name; expected error naming the column.
[[nodiscard]] auto table_get_column(const std::shared_ptr<Table>& table,
                                    std::string_view name)
    -> std::expected<std::shared_ptr<ChunkedArray>, std::string>;

// ---------------------------------------------------------------------------
// Builders
// ---------------------------------------------------------------------------

namespace detail
{

template<ColumnType Type>
class NumericBuilder
{
public:
  using array_type = TypedArray<Type>;
  using value_type = typename array_type::value_type;

  /// Preallocate @p n values (best effort, like Arrow's Reserve).
  void reserve(std::size_t n)
  {
    m_values_.reserve(n);
    m_nulls_.reserve(n);
  }
  void append(value_type v)
  {
    m_values_.push_back(v);
    m_nulls_.push_back(false);
  }
  void append_null()
  {
    m_values_.push_back({});
    m_nulls_.push_back(true);
  }
  [[nodiscard]] std::int64_t length() const noexcept
  {
    return static_cast<std::int64_t>(m_values_.size());
  }
  [[nodiscard]] auto finish() -> std::shared_ptr<ColumnArray>
  {
    return std::make_shared<array_type>(std::move(m_values_),
                                        std::move(m_nulls_));
  }

private:
  std::vector<value_type> m_values_;
  std::vector<bool> m_nulls_;
};

}  // namespace detail

using Int8Builder = detail::NumericBuilder<ColumnType::int8>;
using Int16Builder = detail::NumericBuilder<ColumnType::int16>;
using Int32Builder = detail::NumericBuilder<ColumnType::int32>;
using Int64Builder = detail::NumericBuilder<ColumnType::int64>;
using UInt8Builder = detail::NumericBuilder<ColumnType::uint8>;
using UInt16Builder = detail::NumericBuilder<ColumnType::uint16>;
using UInt32Builder = detail::NumericBuilder<ColumnType::uint32>;
using UInt64Builder = detail::NumericBuilder<ColumnType::uint64>;
using FloatBuilder = detail::NumericBuilder<ColumnType::float32>;
using DoubleBuilder = detail::NumericBuilder<ColumnType::float64>;

/// Boolean column builder.
class BooleanBuilder
{
public:
  void reserve(std::size_t n) { m_values_.reserve(n); }
  void append(bool v)
  {
    m_values_.push_back(v);
    m_nulls_.push_back(false);
  }
  void append_null()
  {
    m_values_.push_back(false);
    m_nulls_.push_back(true);
  }
  [[nodiscard]] std::int64_t length() const noexcept
  {
    return static_cast<std::int64_t>(m_values_.size());
  }
  [[nodiscard]] auto finish() -> std::shared_ptr<ColumnArray>;

private:
  /// The BooleanArray storage (values + nulls).
  std::vector<bool> m_values_;
  std::vector<bool> m_nulls_;
};

/// The concrete boolean chunk (values + nulls).
class BooleanArray final : public ColumnArray
{
public:
  /// The `type()` tag of every chunk of this class (see `column_as`).
  static constexpr ColumnType column_type = ColumnType::boolean;

  BooleanArray(std::vector<bool> values, std::vector<bool> nulls)
      : m_values_(std::move(values))
      , m_nulls_(std::move(nulls))
  {
    if (m_nulls_.empty() && !m_values_.empty()) {
      m_nulls_.assign(m_values_.size(), false);
    }
  }

  [[nodiscard]] ColumnType type() const noexcept override
  {
    return ColumnType::boolean;
  }
  [[nodiscard]] std::int64_t length() const noexcept override
  {
    return static_cast<std::int64_t>(m_values_.size());
  }
  [[nodiscard]] bool is_null(std::int64_t i) const override
  {
    return m_nulls_[static_cast<std::size_t>(i)];
  }
  [[nodiscard]] auto value(std::int64_t i) const -> bool
  {
    return m_values_[static_cast<std::size_t>(i)];
  }
  [[nodiscard]] auto string_value(std::int64_t i) const
      -> std::string_view override;
  [[nodiscard]] auto value_to_string(std::int64_t i) const
      -> std::string override;

private:
  std::vector<bool> m_values_;
  std::vector<bool> m_nulls_;
};

/// String column builder.
class StringBuilder
{
public:
  void reserve(std::size_t n)
  {
    m_values_.reserve(n);
    m_nulls_.reserve(n);
  }
  void append(std::string_view v)
  {
    m_values_.emplace_back(v);
    m_nulls_.push_back(false);
  }
  /// String literals: an exact-match overload so `append("x")` is not
  /// ambiguous between the `std::string_view` and `std::string` ones.
  void append(const char* v) { append(std::string_view {v}); }
  void append(const std::string& v)
  {
    m_values_.push_back(v);
    m_nulls_.push_back(false);
  }
  void append(std::string&& v)
  {
    m_values_.push_back(std::move(v));
    m_nulls_.push_back(false);
  }
  void append_null()
  {
    m_values_.emplace_back();
    m_nulls_.push_back(true);
  }
  [[nodiscard]] std::int64_t length() const noexcept
  {
    return static_cast<std::int64_t>(m_values_.size());
  }
  [[nodiscard]] auto finish() -> std::shared_ptr<ColumnArray>;

private:
  std::vector<std::string> m_values_;
  std::vector<bool> m_nulls_;
};

/// The concrete string chunk (Arrow's StringArray equivalent).
class StringArray final : public ColumnArray
{
public:
  /// The `type()` tag of every chunk of this class (see `column_as`).
  static constexpr ColumnType column_type = ColumnType::string;

  StringArray(std::vector<std::string> values, std::vector<bool> nulls)
      : m_values_(std::move(values))
      , m_nulls_(std::move(nulls))
  {
    if (m_nulls_.empty() && !m_values_.empty()) {
      m_nulls_.assign(m_values_.size(), false);
    }
  }

  [[nodiscard]] ColumnType type() const noexcept override
  {
    return ColumnType::string;
  }
  [[nodiscard]] std::int64_t length() const noexcept override
  {
    return static_cast<std::int64_t>(m_values_.size());
  }
  [[nodiscard]] bool is_null(std::int64_t i) const override
  {
    return m_nulls_[static_cast<std::size_t>(i)];
  }
  [[nodiscard]] auto value(std::int64_t i) const -> std::string_view
  {
    return m_values_[static_cast<std::size_t>(i)];
  }
  [[nodiscard]] auto string_value(std::int64_t i) const
      -> std::string_view override
  {
    return value(i);
  }
  [[nodiscard]] auto value_to_string(std::int64_t i) const
      -> std::string override;

private:
  std::vector<std::string> m_values_;
  std::vector<bool> m_nulls_;
};

/// All-null column of @p n rows.
[[nodiscard]] auto make_null_array(ColumnType type, std::int64_t n)
    -> std::shared_ptr<ColumnArray>;

/// The concrete all-null chunk (a typed column every cell of which is null).
class NullArray final : public ColumnArray
{
public:
  explicit NullArray(std::int64_t length)
      : m_length_(length)
  {
  }

  [[nodiscard]] ColumnType type() const noexcept override
  {
    return ColumnType::null;
  }
  [[nodiscard]] std::int64_t length() const noexcept override
  {
    return m_length_;
  }
  [[nodiscard]] bool is_null(std::int64_t /*i*/) const override { return true; }
  [[nodiscard]] auto string_value(std::int64_t /*i*/) const
      -> std::string_view override
  {
    throw std::runtime_error("null column is not a string column");
  }
  [[nodiscard]] auto value_to_string(std::int64_t /*i*/) const
      -> std::string override
  {
    return "null";
  }

private:
  std::int64_t m_length_;
};

/// Downcast @p column to its concrete chunk class @p A (``Int32Array``,
/// ``DoubleArray``, ``StringArray`` ...).  Every concrete chunk class is
/// final and identified by its ``type()`` tag, so the caller checks
/// ``column.type() == A::column_type`` (asserted here) and the cast is
/// exact.
template<typename A>
[[nodiscard]] auto column_as(const ColumnArray& column) noexcept -> const A&
{
  assert(column.type() == A::column_type);
  // Exact type: checked by the type() tag above.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  return static_cast<const A&>(column);
}

/// Concatenate single-type chunks into one chunk (nulls preserved).
/// Errors when the chunks are not all of @p type.
[[nodiscard]] auto concatenate_chunks(
    const std::vector<std::shared_ptr<ColumnArray>>& chunks, ColumnType type)
    -> std::expected<std::shared_ptr<ColumnArray>, std::string>;

/// Cast a column chunk to @p target (numeric widening/narrowing,
/// int→double); nulls stay nulls.  Errors name the conversion.
[[nodiscard]] auto cast_array(const std::shared_ptr<ColumnArray>& chunk,
                              ColumnType target)
    -> std::expected<std::shared_ptr<ColumnArray>, std::string>;

/// Cast every chunk of @p col to @p target.
[[nodiscard]] auto cast_chunked(const std::shared_ptr<ChunkedArray>& col,
                                ColumnType target)
    -> std::expected<std::shared_ptr<ChunkedArray>, std::string>;

/// `chunk` as Int32Array when it is an integer array every value of which
/// fits int32 (values cast, range-checked); else nullptr.  Mirrors Arrow
/// backend's `cast_to_int32_array`.
[[nodiscard]] auto cast_to_int32_array(
    const std::shared_ptr<ColumnArray>& chunk) -> std::shared_ptr<Int32Array>;

/// `chunk` as Int32Array when it already is one; else nullptr.
[[nodiscard]] auto as_int32_array(const std::shared_ptr<ColumnArray>& chunk)
    -> std::shared_ptr<Int32Array>;

/// `chunk` as DoubleArray (float32 widened); else nullptr.
[[nodiscard]] auto cast_to_double_array(
    const std::shared_ptr<ColumnArray>& chunk) -> std::shared_ptr<DoubleArray>;

/// Build a single-chunk column table from parallel builders: one builder per
/// field, all with the same row count.  Builders are consumed.
[[nodiscard]] auto make_table(std::vector<Field> fields,
                              std::vector<std::shared_ptr<ColumnArray>> chunks,
                              std::shared_ptr<KeyValueMetadata> metadata = {})
    -> std::shared_ptr<Table>;

}  // namespace gtopt
