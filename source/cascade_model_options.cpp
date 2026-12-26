/**
 * @file      cascade_model_options.cpp
 * @brief     Cascade level model-options resolution and inherited-override
 *            audit
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/builtin_defaults.hpp>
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
  // Path traversal only: characters a file system forbids are replaced
  // by `cascade_level_dir_name` (#988), not rejected.
  auto why = unsafe_relative_path(*level.name);
  if (!why && level.name->find_first_of("/\\") != std::string::npos) {
    why = "contains a path separator";
  }
  if (!why && *level.name == ".") {
    why = "is '.'";
  }
  if (why) {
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

auto cascade_level_dir_name(std::string_view name, std::size_t index)
    -> std::string
{
  constexpr std::size_t max_len = 64;
  constexpr std::string_view kept_punct = "-_.+=,;()[]{}@#~!$%&'^ ";
  std::string out;
  out.reserve(std::min(name.size(), max_len));
  for (const char c : name.substr(0, max_len)) {
    const auto u = static_cast<unsigned char>(c);
    const bool alnum = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z')
        || (u >= 'a' && u <= 'z');
    out.push_back(alnum || kept_punct.contains(c) ? c : '_');
  }
  while (!out.empty() && (out.back() == '.' || out.back() == ' ')) {
    out.pop_back();
  }
  const auto first = out.find_first_not_of(' ');
  out.erase(0, first == std::string::npos ? out.size() : first);
  if (out.empty()) {
    return std::format("level_{}", index);
  }
  // Reserved Windows device names, with or without an extension.
  std::string stem = out.substr(0, out.find('.'));
  std::ranges::transform(stem,
                         stem.begin(),
                         [](unsigned char ch)
                         { return static_cast<char>(std::toupper(ch)); });
  const bool numbered = stem.size() == 4
      && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '1'
      && stem[3] <= '9';
  if (numbered || stem == "CON" || stem == "PRN" || stem == "AUX"
      || stem == "NUL")
  {
    out.insert(out.begin(), '_');
  }
  return out;
}

auto cascade_level_dir_names(const std::vector<CascadeLevel>& levels)
    -> std::vector<std::string>
{
  const auto folded = [](std::string s)
  {
    std::ranges::transform(s,
                           s.begin(),
                           [](unsigned char ch)
                           { return static_cast<char>(std::tolower(ch)); });
    return s;
  };
  std::vector<std::string> out;
  out.reserve(levels.size());
  std::set<std::string, std::less<>> taken;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    const auto& name = levels[i].name;
    auto dir = name.has_value() ? cascade_level_dir_name(*name, i)
                                : std::format("level_{}", i);
    if (taken.contains(folded(dir))) {
      dir += std::format("_{}", i);
      while (taken.contains(folded(dir))) {
        dir += '_';
      }
    }
    taken.insert(folded(dir));
    out.push_back(std::move(dir));
  }
  return out;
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

bool inherited_lossless_defeats(const ModelOptions& declared,
                                const ModelOptions& merged) noexcept
{
  const bool asks_losses = declared.use_line_losses.value_or(
      declared.line_losses_mode.value_or("none") != "none");
  return asks_losses && !declared.lossless.has_value()
      && merged.lossless.value_or(DefaultRef<Bool> {"model", "lossless"});
}

auto resolve_inherited_line_loss_mode(const std::optional<ModelOptions>& level,
                                      ModelOptions effective) -> ModelOptions
{
  if (level.has_value() && inherited_line_loss_mode_defeats(*level, effective))
  {
    effective.line_losses_mode.reset();
  }
  if (level.has_value() && inherited_lossless_defeats(*level, effective)) {
    effective.lossless.reset();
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
