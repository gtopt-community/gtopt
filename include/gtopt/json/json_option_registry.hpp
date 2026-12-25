/**
 * @file      json_option_registry.hpp
 * @brief     JSON contract of the option registry (`--options-registry-json`)
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <optional>
#include <string>
#include <tuple>

#include <daw/json/daw_json_link.h>
#include <gtopt/option_registry.hpp>

namespace daw::json
{

template<>
struct json_data_contract<gtopt::OptionRegistryEntry>
{
  using type = json_member_list<json_string<"section", std::string>,
                                json_string<"key", std::string>,
                                json_string<"json_path", std::string>,
                                json_string<"type", std::string>,
                                json_string<"class", std::string>,
                                json_string<"default", std::string>,
                                json_number_null<"min", std::optional<double>>,
                                json_number_null<"max", std::optional<double>>,
                                json_bool<"min_open", bool>,
                                json_bool<"max_open", bool>,
                                json_array<"choices", std::string>,
                                json_string<"unit", std::string>,
                                json_string<"doc", std::string>>;

  [[nodiscard]] static auto to_json_data(gtopt::OptionRegistryEntry const& e)
  {
    return std::forward_as_tuple(e.section,
                                 e.key,
                                 e.json_path,
                                 e.type,
                                 e.cls,
                                 e.default_value,
                                 e.min,
                                 e.max,
                                 e.min_open,
                                 e.max_open,
                                 e.choices,
                                 e.unit,
                                 e.doc);
  }
};

template<>
struct json_data_contract<gtopt::OptionRegistry>
{
  using type =
      json_member_list<json_number<"schema_version", int>,
                       json_string<"defaults_sha256", std::string>,
                       json_array<"options", gtopt::OptionRegistryEntry>>;

  [[nodiscard]] static auto to_json_data(gtopt::OptionRegistry const& r)
  {
    return std::forward_as_tuple(
        r.schema_version, r.defaults_sha256, r.options);
  }
};

}  // namespace daw::json
