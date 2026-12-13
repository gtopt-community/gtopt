/**
 * @file      approx_bytes.hpp
 * @brief     Approximate heap bytes held by index holders (accounting logs)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `approx_heap_bytes(x)`: the heap bytes owned by @p x, recursing into
 * nested containers — `size() × sizeof(value_type)` for a map (flat or
 * hashed; the node / bucket overhead of a hashed map is not counted),
 * `capacity() × sizeof(T)` for a vector, the payload of an optional.
 * Plain values own no heap bytes.  Meant for memory ACCOUNTING logs
 * (resident collection sizes), not for allocation decisions.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <ranges>
#include <type_traits>
#include <vector>

namespace gtopt
{

namespace detail
{
template<typename T>
struct is_std_vector : std::false_type
{
};
template<typename T, typename A>
struct is_std_vector<std::vector<T, A>> : std::true_type
{
};

template<typename T>
struct is_std_optional : std::false_type
{
};
template<typename T>
struct is_std_optional<std::optional<T>> : std::true_type
{
};
}  // namespace detail

/// Heap bytes of a type with its own accounting hook.
template<typename T>
concept HasApproxHeapBytes = requires(const T& t) {
  { t.approx_heap_bytes() } -> std::convertible_to<std::size_t>;
};

template<typename T>
[[nodiscard]] constexpr std::size_t approx_heap_bytes(const T& x) noexcept
{
  if constexpr (HasApproxHeapBytes<T>) {
    return x.approx_heap_bytes();
  } else if constexpr (detail::is_std_optional<T>::value) {
    return x.has_value() ? approx_heap_bytes(*x) : 0;
  } else if constexpr (detail::is_std_vector<T>::value) {
    std::size_t n = x.capacity() * sizeof(typename T::value_type);
    if constexpr (!std::is_trivially_copyable_v<typename T::value_type>) {
      for (const auto& v : x) {
        n += approx_heap_bytes(v);
      }
    }
    return n;
  } else if constexpr (requires {
                         typename T::key_type;
                         typename T::mapped_type;
                         x.size();
                       })
  {
    using K = typename T::key_type;
    using M = typename T::mapped_type;
    std::size_t n = x.size() * (sizeof(K) + sizeof(M));
    if constexpr (!std::is_trivially_copyable_v<M>) {
      for (const auto& [k, v] : x) {
        n += approx_heap_bytes(v);
      }
    }
    return n;
  } else {
    return 0;
  }
}

}  // namespace gtopt
