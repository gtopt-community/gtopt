/**
 * @file      ampl_options.cpp
 * @brief     Run-time PAMPL options `ampl.<module>.<param>`
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/ampl_options.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system.hpp>
#include <gtopt/utf8_names.hpp>

namespace gtopt
{

namespace
{

/// The options of @p system as `<module>.<param>` names (sorted).
[[nodiscard]] std::vector<std::string> ampl_declared_option_names(
    const System& system)
{
  std::vector<std::string> names;
  for (const auto& p : system.user_param_array) {
    if (p.option.value_or(false)) {
      names.push_back(p.name);
    }
  }
  std::ranges::sort(names);
  return names;
}

/// The modules of @p system (every param that carries one).
[[nodiscard]] std::set<std::string, std::less<>> ampl_declared_modules(
    const System& system)
{
  std::set<std::string, std::less<>> modules;
  for (const auto& p : system.user_param_array) {
    if (p.module.has_value()) {
      modules.insert(*p.module);
    }
  }
  return modules;
}

/// " (did you mean 'ampl.a.b', ...?)" or empty.
[[nodiscard]] std::string ampl_suggestion(std::string_view key,
                                          std::span<const std::string> names)
{
  std::vector<std::string_view> views(names.begin(), names.end());
  const auto best = closest_names(key, views, 3);
  std::string hint;
  for (const auto& b : best) {
    hint += hint.empty() ? " (did you mean 'ampl." : "', 'ampl.";
    hint += b;
  }
  if (!hint.empty()) {
    hint += "'?)";
  } else if (names.empty()) {
    hint =
        " (the case declares no option: a PAMPL option is a `param <name> "
        "default <value>;` of a file with a `module <name>;` line)";
  }
  return hint;
}

[[nodiscard]] UserParam* ampl_find_param(System& system,
                                         std::string_view qualified)
{
  const auto it =
      std::ranges::find(system.user_param_array, qualified, &UserParam::name);
  return it == system.user_param_array.end() ? nullptr : &*it;
}

/// The checks shared by the global and the level maps: the key names an
/// option, and @p value is in its domain.
[[nodiscard]] std::expected<UserParam*, std::string> ampl_resolve_key(
    System& system,
    std::string_view module,
    std::string_view param,
    double value,
    std::string_view where)
{
  const auto qualified = ampl_qualified_name(module, param);
  auto* p = ampl_find_param(system, qualified);
  if (p == nullptr || p->module.value_or("") != module) {
    const auto names = ampl_declared_option_names(system);
    return std::unexpected(std::format("{}: unknown AMPL option 'ampl.{}'{}",
                                       where,
                                       qualified,
                                       ampl_suggestion(qualified, names)));
  }
  if (!p->option.value_or(false)) {
    return std::unexpected(std::format(
        "{}: 'ampl.{}' is not an option: param '{}' of module '{}' is fixed "
        "data (defined with '='); declare it `param {} default <value>;` "
        "to make it settable",
        where,
        qualified,
        param,
        module,
        param));
  }
  if (auto err = ampl_option_domain_error(*p, value)) {
    return std::unexpected(
        std::format("{}: 'ampl.{}' = {}: {}", where, qualified, value, *err));
  }
  return p;
}

[[nodiscard]] std::string ampl_default_text(const UserParam& p)
{
  return p.option_default.has_value() ? std::format("{}", *p.option_default)
                                      : std::string {"-"};
}

/// The parse-time uses that already hold the value of @p p as a number,
/// when @p value differs from it: "penalty of constraint 'c', ...".
/// Setting the param then would leave those numbers at the old value.
[[nodiscard]] std::optional<std::string> ampl_stale_folds(const UserParam& p,
                                                          double value)
{
  if (!p.folded.has_value() || p.folded->empty()
      || p.value.value_or(0.0) == value)
  {
    return std::nullopt;
  }
  std::string uses;
  for (const auto& use : *p.folded) {
    uses += uses.empty() ? "" : ", ";
    uses += use;
  }
  return uses;
}

}  // namespace

std::string ampl_qualified_name(std::string_view module, std::string_view param)
{
  return std::format("{}.{}", module, param);
}

std::string_view ampl_bare_name(const UserParam& param) noexcept
{
  const std::string_view name {param.name};
  if (param.module.has_value() && name.size() > param.module->size()
      && name.starts_with(*param.module) && name[param.module->size()] == '.')
  {
    return name.substr(param.module->size() + 1);
  }
  return name;
}

std::optional<std::string> ampl_option_domain_error(const UserParam& param,
                                                    double value)
{
  if (!std::isfinite(value)) {
    return std::string {"the value is not finite"};
  }
  if (param.lower.has_value() && value < *param.lower) {
    return std::format("below the declared lower bound >= {}", *param.lower);
  }
  if (param.upper.has_value() && value > *param.upper) {
    return std::format("above the declared upper bound <= {}", *param.upper);
  }
  const auto domain = param.domain.value_or("");
  if (domain == "binary" && value != 0.0 && value != 1.0) {
    return std::string {"the param is declared binary (0 or 1)"};
  }
  if (domain == "integer" && value != std::floor(value)) {
    return std::string {"the param is declared integer"};
  }
  return std::nullopt;
}

std::vector<std::string> ampl_keys_of_set_options(
    std::span<const std::string> set_options)
{
  std::vector<std::string> keys;
  for (const auto& opt : set_options) {
    std::string_view key {opt};
    key = key.substr(0, key.find('='));
    for (const std::string_view root : {"planning_options.", "options."}) {
      if (key.starts_with(root)) {
        key.remove_prefix(root.size());
        break;
      }
    }
    constexpr std::string_view prefix = "ampl.";
    if (key.starts_with(prefix)) {
      keys.emplace_back(key.substr(prefix.size()));
    }
  }
  return keys;
}

std::expected<void, std::string> check_ampl_options(
    System& system,
    const OptAmplOptions& ampl,
    std::span<const std::string> cli_keys)
{
  if (ampl.has_value()) {
    for (const auto& [module, values] : *ampl) {
      for (const auto& [param, value] : values) {
        auto resolved =
            ampl_resolve_key(system, module, param, value, "options.ampl");
        if (!resolved) {
          return std::unexpected(std::move(resolved.error()));
        }
        auto& p = **resolved;
        const auto qualified = ampl_qualified_name(module, param);
        p.source = std::ranges::contains(cli_keys, qualified)
            ? std::string {"cli"}
            : std::string {"json"};
        // On a parse of the PAMPL file the parser has already applied
        // `ampl`, so the value is equal.  It differs only for a param read
        // from JSON (gtopt_state.json), whose folds cannot be redone.
        if (const auto uses = ampl_stale_folds(p, value)) {
          return std::unexpected(std::format(
              "'ampl.{}' = {} cannot replace {}: this case holds the param "
              "already folded into a number in {} (run the original case "
              "with its PAMPL files to change it)",
              p.name,
              value,
              p.value.value_or(0.0),
              *uses));
        }
        p.value = value;
      }
    }
  }
  for (auto& p : system.user_param_array) {
    if (!p.option.value_or(false)) {
      continue;
    }
    if (!p.source.has_value()) {
      p.source = "default";
    }
    SPDLOG_INFO("ampl.{} = {} ({}; default {})",
                p.name,
                p.value.value_or(0.0),
                *p.source,
                ampl_default_text(p));
  }
  return {};
}

std::expected<std::size_t, std::string> apply_level_ampl_options(
    System& level_system,
    const System& full_system,
    const AmplOptionMap& level_ampl,
    std::string_view level_name)
{
  const auto where = std::format("cascade level '{}' ampl", level_name);
  const auto kept_modules = ampl_declared_modules(level_system);
  const auto all_modules = ampl_declared_modules(full_system);
  std::size_t applied = 0;
  for (const auto& [module, values] : level_ampl) {
    if (!kept_modules.contains(module) && all_modules.contains(module)) {
      SPDLOG_WARN(
          "{}: module '{}' is left out of this level by its exclude_files / "
          "only_files: its {} option(s) are ignored",
          where,
          module,
          values.size());
      continue;
    }
    for (const auto& [param, value] : values) {
      auto resolved =
          ampl_resolve_key(level_system, module, param, value, where);
      if (!resolved) {
        return std::unexpected(std::move(resolved.error()));
      }
      auto& p = **resolved;
      if (const auto uses = ampl_stale_folds(p, value)) {
        return std::unexpected(std::format(
            "{}: 'ampl.{}' cannot be set per level: the PAMPL parser folded "
            "it into a number in {} (set it in options.ampl or with --set, "
            "which apply before the files are parsed)",
            where,
            p.name,
            *uses));
      }
      const auto previous = p.value.value_or(0.0);
      p.value = value;
      p.source = std::format("level:{}", level_name);
      ++applied;
      SPDLOG_INFO("Cascade [{}]: ampl.{} = {} (level; was {}, default {})",
                  level_name,
                  p.name,
                  value,
                  previous,
                  ampl_default_text(p));
    }
  }
  return applied;
}

std::vector<AmplOptionInfo> list_ampl_options(const System& system)
{
  std::vector<AmplOptionInfo> out;
  for (const auto& p : system.user_param_array) {
    if (!p.option.value_or(false)) {
      continue;
    }
    out.push_back(AmplOptionInfo {
        .module = p.module.value_or(""),
        .name = std::string {ampl_bare_name(p)},
        .default_value = p.option_default,
        .value = p.value,
        .lower = p.lower,
        .upper = p.upper,
        .domain = p.domain,
        .doc = p.doc,
        .source = p.source,
        .folded = p.folded.value_or(std::vector<Name> {}),
    });
  }
  std::ranges::sort(
      out,
      [](const AmplOptionInfo& a, const AmplOptionInfo& b)
      { return a.module != b.module ? a.module < b.module : a.name < b.name; });
  return out;
}

std::string format_ampl_options(std::span<const AmplOptionInfo> options)
{
  if (options.empty()) {
    return "no AMPL options declared (a PAMPL option is a `param <name> "
           "default <value>;` of a file with a `module <name>;` line)\n";
  }
  const auto num = [](const OptReal& v)
  { return v.has_value() ? std::format("{}", *v) : std::string {"-"}; };
  std::string out;
  out += std::format("{:<44} {:>12} {:>12} {:<20} {:<8} {}\n",
                     "option",
                     "default",
                     "value",
                     "domain",
                     "source",
                     "doc");
  for (const auto& o : options) {
    std::string domain;
    if (o.domain.has_value()) {
      domain = *o.domain;
    }
    if (o.lower.has_value()) {
      domain += std::format("{}>= {}", domain.empty() ? "" : ", ", *o.lower);
    }
    if (o.upper.has_value()) {
      domain += std::format("{}<= {}", domain.empty() ? "" : ", ", *o.upper);
    }
    std::string doc = o.doc.value_or("");
    if (!o.folded.empty()) {
      doc += std::format(
          "{}[folded: {}]", doc.empty() ? "" : " ", o.folded.size());
    }
    out += std::format("{:<44} {:>12} {:>12} {:<20} {:<8} {}\n",
                       std::format("ampl.{}.{}", o.module, o.name),
                       num(o.default_value),
                       num(o.value),
                       domain.empty() ? std::string {"-"} : domain,
                       o.source.value_or("default"),
                       doc);
  }
  return out;
}

}  // namespace gtopt
