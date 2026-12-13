// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      state_codec.hpp
 * @brief     Byte codec of element index state (index holders, POD fields)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `aperture_resident_storage = compressed | disk`: the index state an
 * aperture-updatable element reads in `update_aperture` (its column / row
 * index holders and per-stage info) is written to one byte buffer per
 * cell, packed with the low_memory snapshot codec, and freed; the element
 * objects themselves stay.  Before the next aperture visit (or write-out)
 * the bytes are read back into the same objects.
 *
 * Supported values: trivially copyable types (memcpy), `std::tuple` /
 * `std::pair` (element-wise), `std::optional`, `std::vector`, ordered maps
 * (size, then the pairs in key order: reloaded with an end hint, linear)
 * and any type with `write_state(StateWriter&) const` /
 * `read_state(StateReader&)` members.  The buffer lives only in this
 * process (no endianness / versioning concerns).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace gtopt
{

class StateWriter;
class StateReader;

template<typename T>
concept HasStateCodec =
    requires(const T& c, T& m, StateWriter& w, StateReader& r) {
      c.write_state(w);
      m.read_state(r);
    };

namespace detail
{
template<typename T>
struct is_tuple_like_state : std::false_type
{
};
template<typename... A>
struct is_tuple_like_state<std::tuple<A...>> : std::true_type
{
};
template<typename A, typename B>
struct is_tuple_like_state<std::pair<A, B>> : std::true_type
{
};
template<typename T>
struct is_optional_state : std::false_type
{
};
template<typename T>
struct is_optional_state<std::optional<T>> : std::true_type
{
};
template<typename T>
struct is_vector_state : std::false_type
{
};
template<typename T, typename A>
struct is_vector_state<std::vector<T, A>> : std::true_type
{
};
template<typename T>
concept MapLikeState = requires(T& m) {
  typename T::key_type;
  typename T::mapped_type;
  m.size();
  m.clear();
  m.emplace_hint(m.end(),
                 std::declval<typename T::key_type>(),
                 std::declval<typename T::mapped_type>());
};
}  // namespace detail

class StateWriter
{
public:
  template<typename T>
  void put(const T& v)
  {
    if constexpr (HasStateCodec<T>) {
      v.write_state(*this);
    } else if constexpr (detail::is_tuple_like_state<T>::value) {
      put_tuple(v, std::make_index_sequence<std::tuple_size_v<T>> {});
    } else if constexpr (detail::is_optional_state<T>::value) {
      put(static_cast<std::uint8_t>(v.has_value() ? 1 : 0));
      if (v.has_value()) {
        put(*v);
      }
    } else if constexpr (detail::is_vector_state<T>::value) {
      put(static_cast<std::uint64_t>(v.size()));
      for (const auto& e : v) {
        put(e);
      }
    } else if constexpr (detail::MapLikeState<T>) {
      put(static_cast<std::uint64_t>(v.size()));
      for (const auto& [k, m] : v) {
        put(k);
        put(m);
      }
    } else {
      static_assert(std::is_trivially_copyable_v<T>,
                    "StateWriter: unsupported type");
      const auto at = m_bytes_.size();
      m_bytes_.resize(at + sizeof(T));
      std::memcpy(m_bytes_.data() + at, &v, sizeof(T));
    }
  }

  [[nodiscard]] const std::vector<char>& bytes() const noexcept
  {
    return m_bytes_;
  }

  template<typename T, std::size_t... I>
  void put_tuple(const T& v, std::index_sequence<I...> /*seq*/)
  {
    (put(std::get<I>(v)), ...);
  }
  [[nodiscard]] std::vector<char> take() noexcept
  {
    return std::move(m_bytes_);
  }

private:
  std::vector<char> m_bytes_;
};

class StateReader
{
public:
  explicit StateReader(std::span<const char> bytes) noexcept
      : m_bytes_(bytes)
  {
  }

  template<typename T>
  void get(T& v)
  {
    if constexpr (HasStateCodec<T>) {
      v.read_state(*this);
    } else if constexpr (detail::is_tuple_like_state<T>::value) {
      get_tuple(v, std::make_index_sequence<std::tuple_size_v<T>> {});
    } else if constexpr (detail::is_optional_state<T>::value) {
      std::uint8_t has = 0;
      get(has);
      if (has != 0) {
        typename T::value_type inner {};
        get(inner);
        v = std::move(inner);
      } else {
        v.reset();
      }
    } else if constexpr (detail::is_vector_state<T>::value) {
      std::uint64_t n = 0;
      get(n);
      v.clear();
      v.reserve(static_cast<std::size_t>(n));
      for (std::uint64_t i = 0; i < n; ++i) {
        typename T::value_type e {};
        get(e);
        v.push_back(std::move(e));
      }
    } else if constexpr (detail::MapLikeState<T>) {
      std::uint64_t n = 0;
      get(n);
      v.clear();
      for (std::uint64_t i = 0; i < n; ++i) {
        typename T::key_type k {};
        typename T::mapped_type m {};
        get(k);
        get(m);
        v.emplace_hint(v.end(), std::move(k), std::move(m));
      }
    } else {
      static_assert(std::is_trivially_copyable_v<T>,
                    "StateReader: unsupported type");
      if (m_at_ + sizeof(T) > m_bytes_.size()) {
        throw std::runtime_error("state codec: truncated state buffer");
      }
      std::memcpy(&v, m_bytes_.data() + m_at_, sizeof(T));
      m_at_ += sizeof(T);
    }
  }

  template<typename T, std::size_t... I>
  void get_tuple(T& v, std::index_sequence<I...> /*seq*/)
  {
    (get(std::get<I>(v)), ...);
  }

  [[nodiscard]] bool done() const noexcept { return m_at_ == m_bytes_.size(); }

private:
  std::span<const char> m_bytes_;
  std::size_t m_at_ {0};
};

}  // namespace gtopt
