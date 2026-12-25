/**
 * @file      json_trailing_alias.hpp
 * @brief     daw_json constructor that folds a trailing legacy-alias key
 * @date      Mon Dec  7 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Aggregate element contracts list their JSON members in struct order, so
 * daw_json builds the struct positionally.  A deprecated alias key (e.g.
 * `mean_production_factor` for `energy_equivalent_factor`) is appended as
 * the LAST member of the list; `TrailingAliasConstructor<T, Target>` moves
 * it into the struct member at position @p Target (when that one is unset)
 * and builds `T` from the remaining arguments.  Setting both keys is an
 * error.  `to_json_data` emits an empty optional for the alias slot, so
 * round-tripped JSON uses the canonical name only.
 */

#pragma once

#include <cstddef>
#include <format>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace gtopt
{

template<typename T,
         std::size_t Target,
         const std::string_view& Canonical,
         const std::string_view& Alias>
struct TrailingAliasConstructor
{
  template<typename... Args>
  [[nodiscard]] T operator()(Args&&... args) const
  {
    constexpr std::size_t n = sizeof...(Args);
    static_assert(n >= 2 && Target < n - 1);
    auto tup = std::forward_as_tuple(std::forward<Args>(args)...);
    auto& target = std::get<Target>(tup);
    auto& alias = std::get<n - 1>(tup);
    // A member inserted before the canonical one shifts it: the index
    // then names another member (an efin_mode string or a bool), which
    // either fails to compile here or, worse, silently converts.
    static_assert(std::is_same_v<std::remove_cvref_t<decltype(target)>,
                                 std::remove_cvref_t<decltype(alias)>>,
                  "TrailingAliasConstructor: Target index does not name "
                  "the canonical member (its type differs from the alias)");
    if (alias.has_value()) {
      if (target.has_value()) {
        throw std::invalid_argument(
            std::format("{}: cannot set both '{}' and '{}' ({} is a "
                        "deprecated alias of {})",
                        T::class_name.full_name(),
                        Canonical,
                        Alias,
                        Alias,
                        Canonical));
      }
      target = std::move(alias);
    }
    return [&]<std::size_t... I>(std::index_sequence<I...>)
    {
      return T {std::move(std::get<I>(tup))...};
    }(std::make_index_sequence<n - 1> {});
  }
};

}  // namespace gtopt
