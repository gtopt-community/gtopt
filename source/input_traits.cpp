/**
 * @file      input_traits.cpp
 * @brief     Out-of-line table chunk access of input_traits.hpp
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `InputTraits::access_sched` is instantiated by every LP element that
 * reads a schedule; resolving the table chunk here keeps the table API
 * (Arrow or gtopt's own, issue #1053) out of those translation units.
 */

#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <stdexcept>

#include <gtopt/arrow_types.hpp>
#include <gtopt/input_traits.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system_context.hpp>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif

namespace gtopt
{

namespace
{

#if GTOPT_USE_ARROW

[[nodiscard]] auto sched_chunk(const ArrowChunkedArray& array) -> ArrowArray
{
  auto chunk = array->chunk(0);
  if (!chunk) {
    SPDLOG_ERROR("access_sched: null chunk in arrow array");
    throw std::runtime_error("Null chunk in array");
  }

  SPDLOG_DEBUG("access_sched: chunk type='{}' length={}",
               chunk->type()->ToString(),
               chunk->length());
  return chunk;
}

template<typename T, typename ArrayType>
[[nodiscard]] auto sched_values(std::shared_ptr<ArrayType> array_value)
    -> ArrowSchedValues<T>
{
  const std::span<const T> values {
      array_value->raw_values(),
      static_cast<std::size_t>(array_value->length()),
  };
  return {
      .owner = std::move(array_value),
      .values = values,
  };
}

#else  // GTOPT_USE_ARROW

[[nodiscard]] auto sched_chunk(const ArrowChunkedArray& array) -> ArrowArray
{
  auto chunk = array->chunk(0);
  if (!chunk) {
    SPDLOG_ERROR("access_sched: null chunk in table column");
    throw std::runtime_error("Null chunk in column");
  }

  SPDLOG_DEBUG("access_sched: chunk type='{}' length={}",
               column_type_name(chunk->type()),
               chunk->length());
  return chunk;
}

template<typename T, typename ArrayType>
[[nodiscard]] auto sched_values(std::shared_ptr<ArrayType> array_value)
    -> ArrowSchedValues<T>
{
  const std::span<const T> values {
      array_value->raw(),
      static_cast<std::size_t>(array_value->length()),
  };
  return {
      .owner = std::move(array_value),
      .values = values,
  };
}

#endif  // GTOPT_USE_ARROW

}  // namespace

#if GTOPT_USE_ARROW

auto sched_int32_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<std::int32_t>
{
  const auto chunk = sched_chunk(array);
  auto array_value = as_int32_array(chunk);
  if (!array_value) {
    SPDLOG_ERROR("access_sched: type mismatch: expected int32 got {}",
                 chunk->type()->ToString());
    throw std::runtime_error(std::format("Type mismatch: expected int32 got {}",
                                         chunk->type()->ToString()));
  }
  return sched_values<std::int32_t>(std::move(array_value));
}

auto sched_double_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<double>
{
  const auto chunk = sched_chunk(array);
  if (!is_compatible_double_type(chunk->type_id())) {
    SPDLOG_ERROR(
        "access_sched: type mismatch for double cast: "
        "expected {} got {}",
        arrow::DoubleType::type_name(),
        chunk->type()->ToString());
    throw std::runtime_error(std::format("Type mismatch: expected {} got {}",
                                         arrow::DoubleType::type_name(),
                                         chunk->type()->ToString()));
  }

  auto array_value = cast_to_double_array(chunk);
  if (!array_value) {
    SPDLOG_ERROR("access_sched: failed to cast column to double");
    throw std::runtime_error("Failed to cast column to double");
  }
  return sched_values<double>(std::move(array_value));
}

auto try_sched_int32_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<std::int32_t>
{
  if (!array || array->num_chunks() < 1) {
    return {};
  }
  auto array_value = as_int32_array(array->chunk(0));
  if (!array_value) {
    return {};
  }
  return sched_values<std::int32_t>(std::move(array_value));
}

auto try_sched_double_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<double>
{
  if (!array || array->num_chunks() < 1) {
    return {};
  }
  // Exact double only: a float column would need a widened copy, and the
  // caller (`resolve_sched_values`) keeps a non-owning view.
  const auto chunk = array->chunk(0);
  if (!chunk || chunk->type_id() != arrow::Type::DOUBLE) {
    return {};
  }
  auto array_value = cast_to_double_array(chunk);
  if (!array_value) {
    return {};
  }
  return sched_values<double>(std::move(array_value));
}

#else  // GTOPT_USE_ARROW — the native table backend (issue #1053)

auto sched_int32_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<std::int32_t>
{
  const auto chunk = sched_chunk(array);
  auto array_value = as_int32_array(chunk);
  if (!array_value) {
    SPDLOG_ERROR("access_sched: type mismatch: expected int32 got {}",
                 column_type_name(chunk->type()));
    throw std::runtime_error(std::format("Type mismatch: expected int32 got {}",
                                         column_type_name(chunk->type())));
  }
  return sched_values<std::int32_t>(std::move(array_value));
}

auto sched_double_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<double>
{
  const auto chunk = sched_chunk(array);
  if (!is_compatible_double_type(chunk->type())) {
    SPDLOG_ERROR(
        "access_sched: type mismatch for double cast: "
        "expected double got {}",
        column_type_name(chunk->type()));
    throw std::runtime_error(
        std::format("Type mismatch: expected double got {}",
                    column_type_name(chunk->type())));
  }

  auto array_value = cast_to_double_array(chunk);
  if (!array_value) {
    SPDLOG_ERROR("access_sched: failed to cast column to double");
    throw std::runtime_error("Failed to cast column to double");
  }
  return sched_values<double>(std::move(array_value));
}

auto try_sched_int32_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<std::int32_t>
{
  if (!array || array->num_chunks() < 1) {
    return {};
  }
  auto array_value = as_int32_array(array->chunk(0));
  if (!array_value) {
    return {};
  }
  return sched_values<std::int32_t>(std::move(array_value));
}

auto try_sched_double_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<double>
{
  if (!array || array->num_chunks() < 1) {
    return {};
  }
  // Exact double only: a float column would need a widened copy, and the
  // caller (`resolve_sched_values`) keeps a non-owning view.
  const auto chunk = array->chunk(0);
  if (!chunk || chunk->type() != ColumnType::float64) {
    return {};
  }
  auto array_value = cast_to_double_array(chunk);
  if (!array_value) {
    return {};
  }
  return sched_values<double>(std::move(array_value));
}

#endif  // GTOPT_USE_ARROW

auto schedule_value_cache_enabled(const SystemContext& sc) -> bool
{
  return sc.options().input_options().effective_schedule_value_cache();
}

}  // namespace gtopt
