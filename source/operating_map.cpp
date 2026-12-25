/**
 * @file      operating_map.cpp
 * @brief     OperatingMap helpers: flow references, sources, formulation
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <optional>
#include <ranges>
#include <string_view>
#include <variant>

#include <gtopt/operating_map.hpp>

namespace gtopt
{

std::optional<MapFlowRef> parse_map_flow_ref(std::string_view text) noexcept
{
  MapFlowRef ref;
  constexpr std::string_view in_prefix {"inputs["};
  constexpr std::string_view out_prefix {"outputs["};
  if (text.starts_with(in_prefix)) {
    text.remove_prefix(in_prefix.size());
  } else if (text.starts_with(out_prefix)) {
    ref.output = true;
    text.remove_prefix(out_prefix.size());
  } else {
    return std::nullopt;
  }
  if (!text.ends_with(']') || text.size() < 2) {
    return std::nullopt;
  }
  text.remove_suffix(1);
  std::size_t index = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), index);
  if (ec != std::errc {} || ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  ref.index = index;
  return ref;
}

MapHostClass map_host_class(const OperatingMap& map)
{
  if (!map.host_class || map.host_class->empty()) {
    return MapHostClass::carrier_process;
  }
  return require_enum<MapHostClass>("operating_map host_class",
                                    *map.host_class);
}

bool map_hosts_process(const OperatingMap& map, Uid uid, std::string_view name)
{
  const auto host = enum_from_name<MapHostClass>(
      map.host_class.value_or(Name {"carrier_process"}));
  if (host != MapHostClass::carrier_process) {
    return false;
  }
  return std::holds_alternative<Uid>(map.host)
      ? std::get<Uid>(map.host) == uid
      : std::get<Name>(map.host) == name;
}

std::optional<SingleId> parse_reservoir_axis_ref(std::string_view text)
{
  constexpr std::string_view prefix {"reservoir("};
  constexpr std::string_view suffix {").vavg"};
  if (!text.starts_with(prefix) || !text.ends_with(suffix)) {
    return std::nullopt;
  }
  text.remove_prefix(prefix.size());
  text.remove_suffix(suffix.size());
  if (text.size() >= 2
      && ((text.front() == '"' && text.back() == '"')
          || (text.front() == '\'' && text.back() == '\'')))
  {
    text.remove_prefix(1);
    text.remove_suffix(1);
    if (text.empty()) {
      return std::nullopt;
    }
    return SingleId {Name {text}};
  }
  Uid uid {};
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), uid);
  if (text.empty() || ec != std::errc {} || ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return SingleId {uid};
}

MapAxisSource map_axis_source(const MapAxis& axis)
{
  if (!axis.source || axis.source->empty()) {
    return MapAxisSource::schedule;
  }
  return require_enum<MapAxisSource>("operating_map axis source", *axis.source);
}

MapFormulation map_formulation(const OperatingMap& map,
                               const OptName& override_mode)
{
  if (override_mode && !override_mode->empty()) {
    return require_enum<MapFormulation>("model_options.operating_map_mode",
                                        *override_mode);
  }
  if (map.formulation && !map.formulation->empty()) {
    return require_enum<MapFormulation>("operating_map formulation",
                                        *map.formulation);
  }
  const auto is = [&](MapAxisSource src)
  {
    return std::ranges::all_of(
        map.axes, [&](const MapAxis& a) { return map_axis_source(a) == src; });
  };
  if (is(MapAxisSource::schedule)) {
    return MapFormulation::indexed;
  }
  const bool choice_or_schedule = std::ranges::all_of(
      map.axes,
      [](const MapAxis& a)
      {
        const auto src = map_axis_source(a);
        return src == MapAxisSource::schedule || src == MapAxisSource::choice;
      });
  return choice_or_schedule ? MapFormulation::modes : MapFormulation::iterative;
}

}  // namespace gtopt
