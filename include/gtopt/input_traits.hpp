/**
 * @file      input_traits.hpp
 * @brief     Input data access traits
 * @date      Mon Mar 24 01:48:02 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines traits for input data access
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <gtopt/field_sched.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/overload.hpp>  // Add Overload include
#include <gtopt/uid_traits.hpp>

namespace gtopt
{

/// The values of a schedule's Arrow column (its chunk 0) as a span, plus
/// the array that owns them.  `Value(i)` is `arrow::NumericArray::Value`.
template<typename T>
struct ArrowSchedValues
{
  std::shared_ptr<arrow::Array> owner {};
  std::span<const T> values {};

  [[nodiscard]] constexpr auto Value(std::int64_t i) const -> T
  {
    return values[static_cast<std::size_t>(i)];
  }

  [[nodiscard]] auto get() const noexcept -> const void* { return owner.get(); }
};

/// Non-owning view of an Arrow schedule column's values: just the raw
/// pointer (8 bytes per schedule).  Only built for a column already of the
/// schedule's exact type (int32 / double, no float widening), so the
/// values belong to chunk 0 of the `ArrowChunkedArray` the same schedule
/// holds in its uid index -- that array keeps them alive for every copy of
/// the schedule.  A null `data` means "not cached".
template<typename T>
struct ArrowSchedView
{
  const T* data {};

  [[nodiscard]] constexpr auto Value(std::int64_t i) const noexcept -> T
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    return data[static_cast<std::size_t>(i)];
  }

  [[nodiscard]] constexpr auto get() const noexcept -> const void*
  {
    return data;
  }

  [[nodiscard]] constexpr explicit operator bool() const noexcept
  {
    return data != nullptr;
  }
};

/// Chunk 0 of an int32 schedule column.  Throws std::runtime_error (and
/// logs) when the chunk is null or not int32.
[[nodiscard]] auto sched_int32_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<std::int32_t>;

/// Chunk 0 of a double schedule column, a float column widened to double.
/// Throws std::runtime_error (and logs) when the chunk is null or of
/// another type.
[[nodiscard]] auto sched_double_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<double>;

/// Non-throwing, non-logging variants of `sched_int32_values` /
/// `sched_double_values`: an empty `ArrowSchedValues` (null `owner`) when
/// the column cannot be read that way.  `try_sched_double_values` accepts
/// an exact double column only (no float widening: no copy is made).  Used
/// to resolve a schedule's Arrow values ONCE at construction; a failure
/// leaves the cache empty so the per-access path reports (and throws, or
/// widens a float column) exactly as before.
[[nodiscard]] auto try_sched_int32_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<std::int32_t>;
[[nodiscard]] auto try_sched_double_values(const ArrowChunkedArray& array)
    -> ArrowSchedValues<double>;

/**
 * @brief Input data access traits
 *
 * Inherits from UidTraits and adds input-specific functionality
 */

class SystemContext;

/// `options.input_options.schedule_value_cache` of the run (default true):
/// whether a file schedule resolves its Arrow value pointer once at
/// construction.  Out of line so this header needs no SystemContext.
[[nodiscard]] auto schedule_value_cache_enabled(const SystemContext& sc)
    -> bool;

namespace detail
{
template<typename T>
inline constexpr bool is_std_tuple_v = false;
template<typename... A>
inline constexpr bool is_std_tuple_v<std::tuple<A...>> = true;
}  // namespace detail

struct InputTraits : UidTraits
{
  /// The Arrow value view a schedule of `Type` reads: int32 for the
  /// integer schedules, double for the floating ones.
  template<typename Type>
  using sched_values_t = ArrowSchedView<
      std::conditional_t<std::is_integral_v<Type>, std::int32_t, double>>;

  /// Resolve the Arrow value view of a file-backed schedule ONCE (chunk 0,
  /// type check) so `at` / `optval` skip the per-access chunk fetch and its
  /// two `shared_ptr` refcount round trips.  Empty (null `data`) for a
  /// non-file schedule, a float column (widened per access, as before, so
  /// no schedule keeps a private widened copy) or a column that cannot be
  /// read; the access path then resolves per call, as before.
  template<typename Type, typename UidIdxV>
  [[nodiscard]] static auto resolve_sched_values(const UidIdxV& uid_idx)
      -> sched_values_t<Type>
  {
    sched_values_t<Type> out {};
    std::visit(
        [&out]<typename T>(const T& alt)
        {
          if constexpr (detail::is_std_tuple_v<std::remove_cvref_t<T>>) {
            const auto& array = std::get<0>(alt);
            if (array) {
              if constexpr (std::is_integral_v<Type>) {
                out.data = try_sched_int32_values(array).values.data();
              } else if constexpr (std::is_floating_point_v<Type>) {
                out.data = try_sched_double_values(array).values.data();
              }
            }
          }
        },
        uid_idx);
    return out;
  }

  /// Project a UID tuple onto the dimensions present in @p mask.  Slots
  /// whose corresponding bit is zero are replaced by a default-constructed
  /// UID — this is the same sentinel that the loader stored in the row
  /// index when the column was absent, so the projected key always finds
  /// the row that the file intends to broadcast.
  template<typename Tuple, std::size_t... I>
  [[nodiscard]] static constexpr auto project_key_impl(
      const Tuple& key,
      PresentMask mask,
      std::index_sequence<I...> /*seq*/) noexcept -> Tuple
  {
    return Tuple {(((mask >> I) & 1U) ? std::get<I>(key)
                                      : std::tuple_element_t<I, Tuple> {})...};
  }

  template<typename Tuple>
  [[nodiscard]] static constexpr auto project_key(const Tuple& key,
                                                  PresentMask mask) noexcept
      -> Tuple
  {
    return project_key_impl(
        key, mask, std::make_index_sequence<std::tuple_size_v<Tuple>> {});
  }

  template<typename Type,
           typename RType = Type,
           typename FSched,
           typename UidIdx,
           typename AccessOper,
           typename... Uid>
  static constexpr auto access_sched(const FSched& sched,
                                     const UidIdx& uid_idx,
                                     const sched_values_t<Type>* cached,
                                     AccessOper access_oper,
                                     Uid... uid) -> RType
  {
    using value_type = Type;
    using vector_uid_idx_t = vector_uid_idx_t<Uid...>;
    using idx_key_t = UidToVectorIdx<Uid...>::IndexKey;
    using vector_traits = mvector_traits<value_type, idx_key_t>;
    using vector_type = vector_traits::vector_type;
    using file_sched = FileSched;

    auto visitor = Overload {
        [](const value_type& val) -> RType { return RType {val}; },
        [&](const vector_type& vec) -> RType
        {
          const auto& v_uid_idx = std::get<vector_uid_idx_t>(uid_idx);
          const idx_key_t idx_key = v_uid_idx->at(std::make_tuple(uid...));
          return RType {vector_traits::at_value(vec, idx_key)};
        },
        [&]([[maybe_unused]] const file_sched& arr_idx) -> RType
        {
          using a_uid_idx_type = arrow_array_uid_idx_t<Uid...>;
          const auto& [array, a_uid_idx, present_mask] =
              std::get<a_uid_idx_type>(uid_idx);
          if (!array || !a_uid_idx) {
            SPDLOG_ERROR("access_sched: invalid arrow array or index");
            throw std::runtime_error("Invalid arrow array or index");
          }
          const auto raw_key = std::make_tuple(uid...);
          const auto lookup_key = project_key(raw_key, present_mask);

          // Long-direct indexes are sparse: an absent (uid, key) cell must
          // resolve to 0, per the long format's zero-drop convention (a
          // dropped row is a present zero).  Non-sparse indexes keep the
          // strict throw-on-missing-key behaviour.
          const bool sparse_zero =
              (present_mask & kArrowSparseZeroFillBit) != 0;

          // Values resolved once at schedule construction (see
          // `resolve_sched_values`): no chunk fetch, no refcount traffic.
          if (cached != nullptr && *cached) {
            return RType {
                access_oper(*cached, a_uid_idx, lookup_key, sparse_zero),
            };
          }

          // Chunk 0 resolved and type-checked out of line (input_traits.cpp)
          // so this template needs only the Arrow forward declarations.
          if constexpr (std::is_integral_v<Type>) {
            // Input tables are normalised to int32 once at read time
            // (`normalize_integer_columns_to_int32`): every integer
            // schedule column is an Int32Array here, and every integer
            // schedule is int32 (Int / IntBool / Uid).
            static_assert(std::is_same_v<Type, std::int32_t>,
                          "integer schedules are int32");
            return RType {
                access_oper(sched_int32_values(array),
                            a_uid_idx,
                            lookup_key,
                            sparse_zero),
            };
          } else {
            static_assert(std::is_floating_point_v<Type>
                              && sizeof(Type) >= sizeof(double),
                          "floating schedules are double");
            return RType {
                access_oper(sched_double_values(array),
                            a_uid_idx,
                            lookup_key,
                            sparse_zero),
            };
          }
        },
    };

    return std::visit(visitor, sched);
  }

  template<typename Type, typename FSched, typename UidIdx, typename... Uid>
  constexpr static auto at_sched(const FSched& sched,
                                 const UidIdx& uid_idx,
                                 Uid... uid) -> Type
  {
    return at_sched_cached<Type>(sched, uid_idx, nullptr, uid...);
  }

  template<typename Type, typename FSched, typename UidIdx, typename... Uid>
  constexpr static auto at_sched_cached(const FSched& sched,
                                        const UidIdx& uid_idx,
                                        const sched_values_t<Type>* cached,
                                        Uid... uid) -> Type
  {
    return access_sched<Type>(
        sched,
        uid_idx,
        cached,
        [&](const auto& values,
            const auto& uid_idx,
            const auto& key,
            const bool sparse_zero) -> Type
        {
          if (sparse_zero) {
            const auto it = uid_idx->find(key);
            if (it == uid_idx->end()) {
              return Type {};
            }
            return values.Value(it->second);
          }
          try {
            const auto idx = uid_idx->at(key);
            const auto value = values.Value(idx);
            SPDLOG_DEBUG("at_sched: key {} idx {} value {} values {}",
                         gtopt::as_string(key),
                         idx,
                         value,
                         values.get());
            return value;
          } catch (const std::out_of_range& e) {
            SPDLOG_ERROR("Key {} not found in uid index: {}",
                         gtopt::as_string(key),
                         e.what());
            throw;
          }
        },
        uid...);
  }

  template<typename Type, typename FSched, typename UidIdx, typename... Uid>
  constexpr static auto optval_sched(const FSched& sched,
                                     const UidIdx& uid_idx,
                                     Uid... uid) -> std::optional<Type>
  {
    return optval_sched_cached<Type>(sched, uid_idx, nullptr, uid...);
  }

  template<typename Type, typename FSched, typename UidIdx, typename... Uid>
  constexpr static auto optval_sched_cached(const FSched& sched,
                                            const UidIdx& uid_idx,
                                            const sched_values_t<Type>* cached,
                                            Uid... uid) -> std::optional<Type>
  {
    return access_sched<Type, std::optional<Type>>(
        sched,
        uid_idx,
        cached,
        [&](const auto& values,
            const auto& uid_idx,
            const auto& key,
            const bool sparse_zero) -> std::optional<Type>
        {
          if (sparse_zero) {
            // Long zero-fill: an absent (uid, key) is a present zero (the
            // long format drops exact zeros).
            const auto it = uid_idx->find(key);
            if (it == uid_idx->end()) {
              return Type {};
            }
            return values.Value(it->second);
          }
          try {
            const auto idx = uid_idx->at(key);
            const auto value = values.Value(idx);
            SPDLOG_DEBUG("optval_sched: key {} idx {} value {} values {}",
                         gtopt::as_string(key),
                         idx,
                         value,
                         values.get());
            return value;

          } catch (const std::out_of_range& e) {
            SPDLOG_ERROR("Key {} not found in uid index: {}",
                         gtopt::as_string(key),
                         e.what());
            return std::nullopt;
          }
        },
        uid...);
  }
};

}  // namespace gtopt
