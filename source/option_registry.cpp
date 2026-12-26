/**
 * @file      option_registry.cpp
 * @brief     Central option registry: JSON paths, classes, JSON dump
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/json/json_option_registry.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/option_registry.hpp>

namespace gtopt
{

std::string option_json_path(const DefaultSpec& spec)
{
  if (std::ranges::any_of(
          k_option_no_json_path,
          [&](const OptionNoJsonPath& o)
          { return o.section == spec.section && o.key == spec.key; }))
  {
    return {};
  }
  std::string leaf {spec.key};
  std::ranges::replace(leaf, '-', '_');
  std::string out {option_section_json_group(spec.section)};
  if (out.empty()) {
    return leaf;
  }
  out += '.';
  out += leaf;
  return out;
}

OptionRegistry make_option_registry(const DefaultsTable& table)
{
  OptionRegistry reg;
  reg.defaults_sha256 = table.sha256();
  reg.options.reserve(table.size());
  for (std::size_t i = 0; i < table.size(); ++i) {
    const auto& spec = table.specs()[i];
    OptionRegistryEntry e {
        .section = std::string {spec.section},
        .key = std::string {spec.key},
        .json_path = option_json_path(spec),
        .type = std::string {default_type_name(spec.type)},
        .cls = std::string {enum_name(option_class(spec))},
        .default_value = table.text(i),
        .min_open = spec.min_open,
        .max_open = spec.max_open,
        .unit = std::string {spec.unit},
        .doc = std::string {spec.doc},
    };
    const bool numeric =
        spec.type == DefaultType::integer || spec.type == DefaultType::real;
    if (numeric && std::isfinite(spec.min)) {
      e.min = spec.min;
    }
    if (numeric && std::isfinite(spec.max)) {
      e.max = spec.max;
    }
    // Both lists are the ", "-joined canonical names.
    if (const std::string all = spec.enum_choices != nullptr
            ? spec.enum_choices()
            : std::string {spec.choices};
        !all.empty())
    {
      for (const auto part : std::views::split(all, std::string_view {", "})) {
        if (!part.empty()) {
          e.choices.emplace_back(part.begin(), part.end());
        }
      }
    }
    reg.options.push_back(std::move(e));
  }
  return reg;
}

std::string option_registry_to_json(const OptionRegistry& registry)
{
  return to_json_text(registry, "option registry");
}

}  // namespace gtopt
