/**
 * @file      cascade_model_options.cpp
 * @brief     Cascade level model-options resolution and inherited-override
 *            audit
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/path_sandbox.hpp>

namespace gtopt
{

namespace
{

/// Split the top level of a JSON object (as written by
/// `daw::json::to_json`) into `key → raw value text`.  Nested arrays /
/// objects and strings (with escapes) are kept verbatim; `null` values
/// are skipped.
auto split_json_object(std::string_view js)
    -> std::map<std::string, std::string, std::less<>>
{
  std::map<std::string, std::string, std::less<>> out;
  std::size_t i = 0;
  const auto n = js.size();
  const auto skip_ws = [&]
  {
    while (i < n
           && (js[i] == ' ' || js[i] == '\n' || js[i] == '\t' || js[i] == '\r'))
    {
      ++i;
    }
  };
  // Advance past a JSON string starting at js[i] == '"'.
  const auto skip_string = [&]
  {
    ++i;
    while (i < n && js[i] != '"') {
      i += (js[i] == '\\') ? 2 : 1;
    }
    ++i;
  };

  skip_ws();
  if (i >= n || js[i] != '{') {
    return out;
  }
  ++i;
  while (true) {
    skip_ws();
    if (i >= n || js[i] != '"') {
      break;  // '}' or malformed
    }
    const auto key_begin = i + 1;
    skip_string();
    const auto key = js.substr(key_begin, i - 1 - key_begin);
    skip_ws();
    if (i >= n || js[i] != ':') {
      break;
    }
    ++i;
    skip_ws();
    const auto value_begin = i;
    int depth = 0;
    while (i < n) {
      const char c = js[i];
      if (c == '"') {
        skip_string();
        continue;
      }
      if (c == '{' || c == '[') {
        ++depth;
      } else if (c == '}' || c == ']') {
        if (depth == 0) {
          break;
        }
        --depth;
      } else if (c == ',' && depth == 0) {
        break;
      }
      ++i;
    }
    auto value = js.substr(value_begin, i - value_begin);
    while (!value.empty()
           && (value.back() == ' ' || value.back() == '\n'
               || value.back() == '\t' || value.back() == '\r'))
    {
      value.remove_suffix(1);
    }
    if (value != "null") {
      out.emplace(std::string {key}, std::string {value});
    }
    if (i < n && js[i] == ',') {
      ++i;
    }
  }
  return out;
}

}  // namespace

auto model_option_values(const ModelOptions& opts)
    -> std::map<std::string, std::string, std::less<>>
{
  return split_json_object(to_json_text(opts, "cascade model options"));
}

auto cascade_level_name_error(const CascadeLevel& level, std::size_t index)
    -> std::optional<std::string>
{
  if (!level.name) {
    return std::nullopt;
  }
  if (auto why = unsafe_path_component(*level.name)) {
    return std::format(
        "cascade_options.level_array[{}].name '{}' {}: a level name is the "
        "sub-directory of the level's output and must be one plain path "
        "component",
        index,
        *level.name,
        *why);
  }
  return std::nullopt;
}

auto resolve_model_options_inherit(const CascadeLevel& level,
                                   const CascadeOptions& cascade)
    -> ModelOptionsInherit
{
  const auto& name = level.model_options_inherit.has_value()
      ? level.model_options_inherit
      : cascade.model_options_inherit;
  if (!name.has_value()) {
    return default_cascade_model_options_inherit;
  }
  return require_enum<ModelOptionsInherit>("model_options_inherit", *name);
}

auto resolve_level_model_options(const ModelOptions& base,
                                 const ModelOptions& previous,
                                 const std::optional<ModelOptions>& level,
                                 ModelOptionsInherit mode) -> ModelOptions
{
  auto effective = mode == ModelOptionsInherit::base ? base : previous;
  if (level.has_value()) {
    effective.merge(*level);
  }
  return effective;
}

auto inherited_model_options(const ModelOptions& base,
                             const ModelOptions& previous,
                             const std::optional<ModelOptions>& level)
    -> std::vector<InheritedModelOption>
{
  const auto cumulative = model_option_values(resolve_level_model_options(
      base, previous, level, ModelOptionsInherit::cumulative));
  const auto from_base = model_option_values(resolve_level_model_options(
      base, previous, level, ModelOptionsInherit::base));

  std::vector<InheritedModelOption> out;
  for (const auto& [key, value] : cumulative) {
    const auto it = from_base.find(key);
    if (it != from_base.end() && it->second == value) {
      continue;
    }
    out.push_back(InheritedModelOption {
        .key = key,
        .value = value,
        .base_value = it != from_base.end() ? it->second : "unset",
    });
  }
  return out;
}

bool inherited_line_loss_mode_defeats(const ModelOptions& declared,
                                      const ModelOptions& merged) noexcept
{
  return declared.use_line_losses.value_or(false)
      && !declared.line_losses_mode.has_value()
      && merged.line_losses_mode.has_value()
      && *merged.line_losses_mode == "none";
}

auto resolve_inherited_line_loss_mode(const std::optional<ModelOptions>& level,
                                      ModelOptions effective) -> ModelOptions
{
  if (level.has_value() && inherited_line_loss_mode_defeats(*level, effective))
  {
    effective.line_losses_mode.reset();
  }
  return effective;
}

auto inherited_line_loss_mode_message(std::string_view layer) -> std::string
{
  return std::format(
      "use_line_losses = true on '{}' would be silently defeated by the "
      "inherited line_losses_mode 'none' (the level would run WITHOUT line "
      "losses): the inherited 'none' is ignored and the default loss mode "
      "applies.  Declare line_losses_mode on '{}' to choose the mode (or "
      "to keep 'none' on purpose)",
      layer,
      layer);
}

}  // namespace gtopt
