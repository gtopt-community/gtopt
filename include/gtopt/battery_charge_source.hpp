/**
 * @file      battery_charge_source.hpp
 * @brief     Co-located charge sources of a battery
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A battery coupled to a plant can charge only from that plant's output,
 * so its charge capability in a block is
 * `min(pmax_charge, pmax of the source)`.  Two couplings are recognised:
 *
 *  - `Battery.source_generator` (before `System::expand_batteries()`),
 *    or, after the expansion, the generators on the battery's internal
 *    charge bus `<battery>_int_bus`;
 *  - `Battery.charge_source` (native `charge ≤ generation` row);
 *  - the user constraints the converters emit for a co-located charge
 *    source, matched on the expression text:
 *      plp2gtopt     `demand('<bat>_dem').load - generator('<src>')
 *                    .generation <= 0` [`, for(block in {b1, b2, ...})`]
 *      plexos2gtopt  `1 * battery("<bat>").charge - 1 * generator("<src>")
 *                    .generation <= 0`
 *
 * Any other user constraint (other coefficients, sums of plants, a PAMPL
 * file) is not recognised: the battery then counts as chargeable up to
 * `pmax_charge` (no false alarm, no relaxation).
 */

#pragma once

#include <algorithm>
#include <charconv>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/block.hpp>

namespace gtopt
{

/// One co-located charge source: the plant's generator name and the
/// blocks (uids) the coupling covers (`nullopt`: every block).
struct ChargeSource
{
  Name generator {};
  std::optional<std::vector<BlockUid>> blocks {};

  [[nodiscard]] bool covers(BlockUid block) const noexcept
  {
    return !blocks || std::ranges::contains(*blocks, block);
  }
};

/// Parse a converter-emitted charge-source expression of battery
/// @p battery; `nullopt` when @p expression is not one of the recognised
/// forms for that battery.
[[nodiscard]] inline std::optional<ChargeSource> parse_charge_source(
    std::string_view battery, std::string_view expression)
{
  // Cheap pre-filter: the regexes only run on plausible candidates.
  if (!expression.contains(".generation") || !expression.contains(battery)) {
    return std::nullopt;
  }
  static const std::regex plp {
      R"(^\s*demand\(\s*['"]([^'"]+)_dem['"]\s*\)\.load\s*-\s*)"
      R"(generator\(\s*['"]([^'"]+)['"]\s*\)\.generation\s*<=\s*0\s*)"
      R"((?:,\s*for\s*\(\s*block\s+in\s*\{([^}]*)\}\s*\)\s*)?$)",
  };
  static const std::regex plexos {
      R"(^\s*(?:1\s*\*\s*)?battery\(\s*['"]([^'"]+)['"]\s*\)\.charge\s*-\s*)"
      R"((?:1\s*\*\s*)?generator\(\s*['"]([^'"]+)['"]\s*\)\.generation)"
      R"(\s*<=\s*0\s*$)",
  };
  const std::string text {expression};
  std::smatch m;
  if (std::regex_match(text, m, plexos)) {
    if (m[1].str() != battery) {
      return std::nullopt;
    }
    return ChargeSource {.generator = m[2].str()};
  }
  if (!std::regex_match(text, m, plp) || m[1].str() != battery) {
    return std::nullopt;
  }
  ChargeSource out {.generator = m[2].str()};
  if (m[3].matched) {
    std::vector<BlockUid> blocks;
    const auto list = m[3].str();
    std::size_t pos = 0;
    while (pos < list.size()) {
      const auto end = list.find(',', pos);
      auto item = std::string_view {list}.substr(
          pos, end == std::string::npos ? std::string::npos : end - pos);
      while (!item.empty() && item.front() == ' ') {
        item.remove_prefix(1);
      }
      while (!item.empty() && item.back() == ' ') {
        item.remove_suffix(1);
      }
      int value = 0;
      const auto [ptr, ec] =
          std::from_chars(item.data(), item.data() + item.size(), value);
      if (ec != std::errc {} || ptr != item.data() + item.size()) {
        return std::nullopt;  // not a plain uid list: not recognised
      }
      blocks.push_back(make_uid<Block>(value));
      if (end == std::string::npos) {
        break;
      }
      pos = end + 1;
    }
    out.blocks = std::move(blocks);
  }
  return out;
}

/// Charge sources of battery @p battery in @p system: its
/// `source_generator`, its `charge_source`, the generators on
/// `<battery>_int_bus` (after `expand_batteries()`), and the recognised
/// user constraints.
/// `SystemT` is `System` (a template only to keep this header light).
template<typename SystemT, typename BatteryT>
[[nodiscard]] std::vector<ChargeSource> find_charge_sources(
    const SystemT& system, const BatteryT& battery)
{
  std::vector<ChargeSource> out;
  const auto name_of_gen = [&](const auto& id) -> std::optional<Name>
  {
    for (const auto& g : system.generator_array) {
      if (const auto* u = std::get_if<Uid>(&id); u != nullptr && g.uid == *u) {
        return g.name;
      }
      if (const auto* n = std::get_if<Name>(&id); n != nullptr && g.name == *n)
      {
        return g.name;
      }
    }
    return std::nullopt;
  };
  if (battery.source_generator) {
    if (auto n = name_of_gen(*battery.source_generator)) {
      out.push_back(ChargeSource {.generator = std::move(*n)});
    }
  }
  if (battery.charge_source) {
    if (auto n = name_of_gen(*battery.charge_source)) {
      out.push_back(ChargeSource {.generator = std::move(*n)});
    }
  }
  const auto int_bus = battery.name + "_int_bus";
  for (const auto& bus : system.bus_array) {
    if (bus.name != int_bus) {
      continue;
    }
    for (const auto& g : system.generator_array) {
      const auto* u = std::get_if<Uid>(&g.bus);
      const auto* n = std::get_if<Name>(&g.bus);
      if ((u != nullptr && *u == bus.uid) || (n != nullptr && *n == bus.name)) {
        out.push_back(ChargeSource {.generator = g.name});
      }
    }
  }
  for (const auto& uc : system.user_constraint_array) {
    if (!uc.active.value_or(true)) {
      continue;
    }
    if (auto src = parse_charge_source(battery.name, uc.expression)) {
      out.push_back(std::move(*src));
    }
  }
  return out;
}

}  // namespace gtopt
