/**
 * @file      json_write.hpp
 * @brief     The one entry point to daw_json_link's writer: UTF-8 is
 *            checked (and repaired) before daw sees a string
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link 3.31 (also 3.38.1 and the `v3` head) escapes a string
 * with an unchecked UTF-8 iterator: a string that ends in a truncated
 * sequence (`"..\xE2"`) is read past its end, and a lead byte followed
 * by ASCII swallows the ASCII. The loaders refuse
 * invalid UTF-8 (`validate_json_utf8`), but strings also reach the
 * writers from elsewhere: paths (argv, the filesystem: Linux paths are
 * bytes), environment values, names read from Parquet / CSV.
 *
 * `to_json_text(value, what)` walks @p value the way daw will serialise
 * it, through the same `json_data_contract<T>::to_json_data` tuples, and
 * checks every string (also map keys) with `find_invalid_utf8`.  Valid
 * text, the normal case, goes to `daw::json::to_json` unchanged: one
 * read-only pass, no copy.  Otherwise the value is copied, every invalid
 * sequence of the copy is replaced by U+FFFD (`repair_utf8`) with one
 * warning per field ("<what>: invalid UTF-8 in <path> replaced by
 * U+FFFD"), and the copy is serialised.  A string the repair cannot
 * reach (one a contract builds on the fly from non-string data) throws
 * `std::invalid_argument` naming the field, before daw runs: output never
 * over-reads, whatever the source of the text.
 *
 * Contracts return their members by reference (`json_tuple`, or
 * `std::forward_as_tuple`), so the repair of the copy reaches them; a
 * `std::make_tuple` copy of a member would hide it from the repair.
 * The walk sees the `json_data_contract`s visible where it is
 * instantiated, the same ones daw needs there to serialise the value; a
 * class type with no visible contract is skipped (so call
 * `find_invalid_utf8_fields` where the contract headers are included).
 */

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/utf8.hpp>

namespace gtopt
{

/// The tuple a `to_json_data` returns: lvalue arguments (members) by
/// const reference, prvalues (values computed on the fly) by value.
/// Unlike `std::make_tuple` it copies nothing, and unlike
/// `std::forward_as_tuple` it never holds a reference to a temporary.
template<typename... Args>
[[nodiscard]] constexpr auto json_tuple(Args&&... args)
{
  return std::tuple<Args...>(std::forward<Args>(args)...);
}

namespace json_write_detail
{

/// One step of the JSON path of the walk: a member name, an array
/// index, or a map key (repaired when the path is rendered).
struct PathStep
{
  enum class Kind : std::uint8_t
  {
    field,
    index,
    key,
  };
  Kind kind {Kind::field};
  std::string_view text {};  ///< field / key; the key outlives the step
  std::size_t index {0};
};

/// One pass over a value: collects the JSON paths of strings that are not
/// valid UTF-8; with `repair`, also fixes them in place (only ever used
/// on a private, non-const copy, see `to_json_text`).  The path is kept
/// as a stack of steps and rendered only for a bad string, so the walk
/// of valid text (the normal case) builds no string.
struct Utf8Walk
{
  bool repair {false};
  std::vector<std::string> bad {};
  std::vector<PathStep> steps {};
};

/// The path of @p w as text: `system.stage_array[0].name`, `<value>`
/// for the value itself, `?` for an unnamed member.
[[nodiscard]] inline std::string render_path(const Utf8Walk& w)
{
  if (w.steps.empty()) {
    return "<value>";
  }
  std::string out;
  for (const auto& step : w.steps) {
    if (step.kind == PathStep::Kind::index) {
      out += std::format("[{}]", step.index);
      continue;
    }
    if (!out.empty()) {
      out += '.';
    }
    if (step.kind == PathStep::Kind::key) {
      const auto key = repaired_utf8(step.text);
      out += key.empty() ? std::string_view {"?"} : std::string_view {key};
    } else {
      out += step.text.empty() ? std::string_view {"?"} : step.text;
    }
  }
  return out;
}

template<typename T>
concept JsonContracted =
    requires(const T& v) { daw::json::json_data_contract<T>::to_json_data(v); };

template<typename T>
concept MapLike = requires {
  typename T::key_type;
  typename T::mapped_type;
} && std::ranges::range<T>;

template<typename T>
concept StringKeyedMap =
    MapLike<T> && std::same_as<typename T::key_type, std::string>
    && requires(T m) { m.extract(m.begin()); };

/// A range whose elements are not the range itself
/// (`std::filesystem::path` iterates over paths).
template<typename T>
concept WalkableRange = std::ranges::range<T>
    && !std::same_as<std::remove_cvref_t<std::ranges::range_value_t<T>>, T>;

template<typename T>
concept TupleLike = requires { std::tuple_size<T>::value; };

template<typename T>
struct IsOptional : std::false_type
{
};
template<typename T>
struct IsOptional<std::optional<T>> : std::true_type
{
};

template<typename T>
struct IsVariant : std::false_type
{
};
template<typename... Ts>
struct IsVariant<std::variant<Ts...>> : std::true_type
{
};

/// The member names of a `json_member_list` (empty for other contracts).
template<typename List>
struct MemberNames
{
  [[nodiscard]] static constexpr std::string_view at(std::size_t /*i*/)
  {
    return {};
  }
};

template<typename Member>
[[nodiscard]] constexpr std::string_view member_name()
{
  if constexpr (requires {
                  Member::name.data();
                  Member::name.size();
                })
  {
    return std::string_view {Member::name.data(), Member::name.size()};
  } else {
    return {};
  }
}

template<typename... Members>
struct MemberNames<daw::json::json_member_list<Members...>>
{
  [[nodiscard]] static std::string_view at(std::size_t i)
  {
    static constexpr std::array<std::string_view, sizeof...(Members)> names {
        member_name<Members>()...,
    };
    return i < names.size() ? names[i] : std::string_view {};
  }
};

/// Pushes one step on the walk path, pops it on scope exit.
class PathScope
{
public:
  PathScope(Utf8Walk& walk, PathStep step)
      : m_walk_(walk)
  {
    walk.steps.push_back(step);
  }
  PathScope(const PathScope&) = delete;
  PathScope(PathScope&&) = delete;
  PathScope& operator=(const PathScope&) = delete;
  PathScope& operator=(PathScope&&) = delete;
  ~PathScope() { m_walk_.steps.pop_back(); }

private:
  Utf8Walk& m_walk_;
};

/// Whether `walk` can meet a string inside a @p T, decided at compile
/// time with the same dispatch as `walk`: a range of numbers (schedules,
/// profiles: most of a planning document) is skipped as a whole instead
/// of visiting every element.  Contracted types answer true (their
/// tuples are only known per value), which also ends the recursion.
template<typename T>
[[nodiscard]] constexpr bool may_hold_string()
{
  using U = std::remove_cvref_t<T>;
  if constexpr (std::same_as<U, std::string>
                || std::same_as<U, std::string_view>
                || std::same_as<U, std::filesystem::path>
                || std::same_as<U, const char*> || std::same_as<U, char*>)
  {
    return true;
  } else if constexpr (std::is_arithmetic_v<U> || std::is_enum_v<U>) {
    return false;
  } else if constexpr (IsOptional<U>::value) {
    return may_hold_string<typename U::value_type>();
  } else if constexpr (IsVariant<U>::value) {
    return []<typename... Ts>(std::type_identity<std::variant<Ts...>>)
    { return (may_hold_string<Ts>() || ...); }(std::type_identity<U> {});
  } else if constexpr (JsonContracted<U>) {
    return true;
  } else if constexpr (MapLike<U>) {
    return std::same_as<std::remove_cvref_t<typename U::key_type>, std::string>
        || may_hold_string<typename U::mapped_type>();
  } else if constexpr (TupleLike<U>) {
    return []<std::size_t... I>(std::index_sequence<I...>)
    {
      return (may_hold_string<std::tuple_element_t<I, U>>() || ...);
    }(std::make_index_sequence<std::tuple_size_v<U>> {});
  } else if constexpr (WalkableRange<U>) {
    return may_hold_string<std::ranges::range_value_t<U>>();
  } else {
    return false;  // the fall-through of `walk`: nothing it checks
  }
}

template<typename T>
void walk(const T& value, Utf8Walk& w);

inline void walk_string(const std::string& s, Utf8Walk& w)
{
  if (!find_invalid_utf8(s)) {
    return;
  }
  w.bad.push_back(render_path(w));
  if (w.repair) {
    // The walk in repair mode only runs on to_json_text's own copy: the
    // string is a member of a non-const object (or of a by-value tuple
    // element, whose repair the re-check then reports).
    repair_utf8(const_cast<std::string&>(s));  // NOLINT
  }
}

inline void walk_view(std::string_view s, Utf8Walk& w)
{
  if (find_invalid_utf8(s)) {
    w.bad.push_back(render_path(w));
  }
}

template<typename T>
void walk(const T& value, Utf8Walk& w)
{
  using U = std::remove_cvref_t<T>;
  if constexpr (!may_hold_string<U>()) {
    // numbers, enums, ranges / tuples of them: nothing to check
  } else if constexpr (std::same_as<U, std::string>) {
    walk_string(value, w);
  } else if constexpr (std::same_as<U, std::string_view>
                       || std::same_as<U, std::filesystem::path>)
  {
    // views and paths are checked, not repaired (re-check reports them)
    if constexpr (std::same_as<U, std::filesystem::path>) {
      walk_view(value.native(), w);
    } else {
      walk_view(value, w);
    }
  } else if constexpr (std::same_as<U, const char*> || std::same_as<U, char*>) {
    walk_view(value == nullptr ? std::string_view {} : std::string_view {value},
              w);
  } else if constexpr (IsOptional<U>::value) {
    if (value.has_value()) {
      walk(*value, w);
    }
  } else if constexpr (IsVariant<U>::value) {
    std::visit([&w](const auto& alt) { walk(alt, w); }, value);
  } else if constexpr (JsonContracted<U>) {
    using Contract = daw::json::json_data_contract<U>;
    // Bound to a const reference: a tuple of references into @p value,
    // or of values the contract computed (kept alive here).
    const auto& data = Contract::to_json_data(value);
    using Data = std::remove_cvref_t<decltype(data)>;
    if constexpr (TupleLike<Data>) {
      using Names = MemberNames<typename Contract::type>;
      [&]<std::size_t... I>(std::index_sequence<I...>)
      {
        (
            [&]
            {
              const PathScope scope {w, PathStep {.text = Names::at(I)}};
              walk(std::get<I>(data), w);
            }(),
            ...);
      }(std::make_index_sequence<std::tuple_size_v<Data>> {});
    } else {
      walk(data, w);
    }
  } else if constexpr (MapLike<U>) {
    for (const auto& [key, mapped] : value) {
      if constexpr (std::same_as<std::remove_cvref_t<decltype(key)>,
                                 std::string>)
      {
        if (find_invalid_utf8(key)) {
          const PathScope scope {w, PathStep {.text = "<key>"}};
          w.bad.push_back(render_path(w));  // keys are not repaired in place
        }
        const PathScope scope {
            w,
            PathStep {.kind = PathStep::Kind::key, .text = key},
        };
        walk(mapped, w);
      } else {
        walk(mapped, w);
      }
    }
  } else if constexpr (TupleLike<U>) {
    std::apply([&w](const auto&... e) { (walk(e, w), ...); }, value);
  } else if constexpr (WalkableRange<U>) {
    std::size_t i = 0;
    for (const auto& e : value) {
      const PathScope scope {
          w,
          PathStep {.kind = PathStep::Kind::index, .index = i++},
      };
      walk(e, w);
    }
  }
  // anything else (strong number types, custom-serialised scalars) holds
  // no string daw would escape
}

/// Rebuild a `std::map<std::string, V>` (also nested in the value) with
/// repaired keys: in-place repair cannot touch a key.
template<typename T>
void repair_map_keys(T& value)
{
  using U = std::remove_cvref_t<T>;
  if constexpr (StringKeyedMap<U>) {
    std::vector<typename U::key_type> bad;
    for (const auto& [key, mapped] : value) {
      if (find_invalid_utf8(key)) {
        bad.push_back(key);
      }
    }
    for (const auto& key : bad) {
      auto node = value.extract(key);
      repair_utf8(node.key());
      value.insert(std::move(node));  // a collision drops the entry
    }
  }
}

void warn_utf8_repaired(std::string_view what, std::string_view path);

}  // namespace json_write_detail

/// The JSON paths of the strings of @p value that are not valid UTF-8
/// (empty when the whole value is valid), as `to_json_text` sees them.
template<typename T>
[[nodiscard]] std::vector<std::string> find_invalid_utf8_fields(const T& value)
{
  json_write_detail::Utf8Walk w;
  json_write_detail::walk(value, w);
  return std::move(w.bad);
}

/// `daw::json::to_json<JsonClass>(value, args...)` with the UTF-8 guard
/// described in the file comment.  @p what names the output in the
/// warning / error ("solver status", "--json-file").
template<typename JsonClass = daw::use_default, typename T, typename... Args>
[[nodiscard]] std::string to_json_text(const T& value,
                                       std::string_view what,
                                       Args&&... args)
{
  if (find_invalid_utf8_fields(value).empty()) {
    return daw::json::to_json<JsonClass>(value, std::forward<Args>(args)...);
  }
  if constexpr (std::copy_constructible<T>) {
    T copy = value;
    json_write_detail::repair_map_keys(copy);
    json_write_detail::Utf8Walk fix {.repair = true};
    json_write_detail::walk(copy, fix);
    for (const auto& path : fix.bad) {
      json_write_detail::warn_utf8_repaired(what, path);
    }
    if (const auto left = find_invalid_utf8_fields(copy); left.empty()) {
      return daw::json::to_json<JsonClass>(copy, std::forward<Args>(args)...);
    } else {
      throw std::invalid_argument(std::format(
          "{}: cannot write field '{}': invalid UTF-8 the repair cannot "
          "reach",
          what,
          left.front()));
    }
  } else {
    throw std::invalid_argument(
        std::format("{}: cannot write field '{}': invalid UTF-8",
                    what,
                    find_invalid_utf8_fields(value).front()));
  }
}

}  // namespace gtopt
