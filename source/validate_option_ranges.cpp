/**
 * @file      validate_option_ranges.cpp
 * @brief     Range check of the numeric option values a user gives
 * @date      2026-12-13
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See validate_option_ranges.hpp.  The option values are read from the
 * JSON form of `PlanningOptions` (`planning_options_to_json`): the JSON
 * member names are the snake_case form of the defaults-file keys, so one
 * walk over the schema covers every numeric option of a group without a
 * hand-kept field list.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/defaults_schema.hpp>
#include <gtopt/hardware_info.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/validate_option_ranges.hpp>

namespace gtopt
{

namespace
{

/// One step of an option path: a member name, or an array index.
struct PathStep
{
  std::string_view key {};
  std::size_t index {0};
};

using OptionPath = std::vector<PathStep>;

[[nodiscard]] std::string path_text(const OptionPath& path)
{
  std::string out;
  for (const auto& step : path) {
    if (step.key.data() != nullptr) {
      out += out.empty() ? "" : ".";
      out += step.key;
    } else {
      out += std::format(".{}", step.index);
    }
  }
  return out;
}

/// The value at @p path, or nullopt when a step is missing.
[[nodiscard]] std::optional<JsonValue> find_value(const JsonValue& root,
                                                  const OptionPath& path)
{
  JsonValue cur = root;
  for (const auto& step : path) {
    std::optional<JsonValue> next;
    if (step.key.data() != nullptr) {
      if (!cur.is_class()) {
        return std::nullopt;
      }
      for (const auto& jp : cur) {
        if (jp.name && *jp.name == step.key) {
          next = jp.value;
          break;
        }
      }
    } else {
      if (!cur.is_array()) {
        return std::nullopt;
      }
      std::size_t i = 0;
      for (const auto& jp : cur) {
        if (i++ == step.index) {
          next = jp.value;
          break;
        }
      }
    }
    if (!next) {
      return std::nullopt;
    }
    cur = *next;
  }
  return cur;
}

[[nodiscard]] std::optional<double> number_at(const JsonValue& root,
                                              const OptionPath& path)
{
  const auto v = find_value(root, path);
  if (!v || !v->is_number()) {
    return std::nullopt;
  }
  return v->as<double>();
}

/// A numeric range with its type, as the schema states it.
struct OptionRange
{
  std::string_view key {};  ///< JSON member name (snake_case)
  DefaultRange range {};
  bool integer {false};
};

[[nodiscard]] bool in_range(double v, const DefaultRange& r) noexcept
{
  if (!std::isfinite(v)) {
    return false;
  }
  if (r.min_open ? !(v > r.min) : !(v >= r.min)) {
    return false;
  }
  return r.max_open ? v < r.max : v <= r.max;
}

[[nodiscard]] std::string range_text(const DefaultRange& r)
{
  const bool has_min = std::isfinite(r.min);
  const bool has_max = std::isfinite(r.max);
  if (has_min && has_max) {
    return std::format("in {}{:g}, {:g}{}",
                       r.min_open ? '(' : '[',
                       r.min,
                       r.max,
                       r.max_open ? ')' : ']');
  }
  if (has_min) {
    return std::format("{} {:g}", r.min_open ? ">" : ">=", r.min);
  }
  if (has_max) {
    return std::format("{} {:g}", r.max_open ? "<" : "<=", r.max);
  }
  return "finite";
}

/// Largest cost (any `$` unit) or future-cost bound accepted: far above
/// any value of lost load, far below where the LP (and `alpha_min`, which
/// at 1e20 left the α column out of a phase LP) breaks.
constexpr double k_max_cost_value = 1e12;
constexpr double k_max_alpha_bound = 1e15;

/// The kebab-case defaults-file keys of @p section as snake_case JSON
/// member names (stable storage: the schema is constexpr).
[[nodiscard]] std::vector<std::pair<std::string, OptionRange>> section_ranges(
    std::string_view section)
{
  std::vector<std::pair<std::string, OptionRange>> out;
  for (const auto& spec : k_default_specs) {
    if (spec.section != section
        || (spec.type != DefaultType::integer
            && spec.type != DefaultType::real))
    {
      continue;
    }
    DefaultRange r {
        .min = spec.min,
        .max = spec.max,
        .min_open = spec.min_open,
        .max_open = spec.max_open,
    };
    if (!std::isfinite(r.min) && !std::isfinite(r.max)) {
      continue;  // defaults_range::any: nothing to check
    }
    // A cost ($ unit) above k_max_cost_value overflows the LP numerics
    // (demand_fail_cost = 9.2e18 made a small SDDP case hang): cap it.
    if (spec.unit.starts_with('$') && !std::isfinite(r.max)) {
      r.max = k_max_cost_value;
    }
    std::string name {spec.key};
    std::ranges::replace(name, '-', '_');
    out.emplace_back(std::move(name),
                     OptionRange {
                         .range = r,
                         .integer = spec.type == DefaultType::integer,
                     });
  }
  return out;
}

/// Options of the sddp group with no defaults-file entry.
[[nodiscard]] std::vector<std::pair<std::string, OptionRange>>
sddp_extra_ranges()
{
  auto out = section_ranges("sddp");
  out.emplace_back("alpha_min",
                   OptionRange {
                       .range = defaults_range::between(-k_max_alpha_bound,
                                                        k_max_alpha_bound),
                   });
  return out;
}

/// Solver options have no defaults-file entry: their ranges are stated
/// here (solver_options.hpp documents each one).
[[nodiscard]] std::vector<std::pair<std::string, OptionRange>> solver_ranges()
{
  using defaults_range::non_negative;
  using defaults_range::positive;
  return {
      {"threads", {.range = non_negative, .integer = true}},
      {"max_fallbacks", {.range = non_negative, .integer = true}},
      {"optimal_eps", {.range = positive}},
      {"feasible_eps", {.range = positive}},
      {"barrier_eps", {.range = positive}},
      {"mip_gap", {.range = non_negative}},
      {"mip_gap_abs", {.range = non_negative}},
      {"time_limit", {.range = non_negative}},
      {"mip_heuristic_effort", {.range = defaults_range::unit_interval}},
  };
}

/// One group of options to check: where it is and which ranges apply.
struct Group
{
  OptionPath path;
  const std::vector<std::pair<std::string, OptionRange>>* ranges;
};

[[nodiscard]] std::size_t level_count(const JsonValue& root)
{
  const auto levels = find_value(root,
                                 {
                                     {.key = "cascade_options"},
                                     {.key = "level_array"},
                                 });
  if (!levels || !levels->is_array()) {
    return 0;
  }
  return static_cast<std::size_t>(std::ranges::distance(*levels));
}

/// The layer that set the final value at @p path: the lowest layer from
/// which the value no longer changes.
[[nodiscard]] std::string_view origin_of(std::span<const JsonValue> roots,
                                         std::span<const OptionLayer> layers,
                                         const OptionPath& path,
                                         double final_value)
{
  std::size_t k = roots.size() - 1;
  while (k > 0) {
    const auto prev = number_at(roots[k - 1], path);
    if (!prev || *prev != final_value) {
      break;
    }
    --k;
  }
  return layers[k].name;
}

}  // namespace

std::vector<std::string> check_option_ranges(
    std::span<const OptionLayer> layers)
{
  std::vector<std::string> errors;
  if (layers.empty()) {
    return errors;
  }
  std::vector<JsonValue> roots;
  roots.reserve(layers.size());
  for (const auto& layer : layers) {
    roots.emplace_back(daw::string_view {layer.json.data(), layer.json.size()});
  }
  const JsonValue& final_root = roots.back();

  static const auto model = section_ranges("model");
  static const auto sddp = sddp_extra_ranges();
  static const auto sanity = section_ranges("sanity");
  static const auto cascade = section_ranges("cascade");
  static const auto solver = solver_ranges();

  std::vector<Group> groups {
      {.path = {{.key = "model_options"}}, .ranges = &model},
      {.path = {{.key = "sddp_options"}}, .ranges = &sddp},
      {.path = {{.key = "sanity_options"}}, .ranges = &sanity},
      {.path = {{.key = "cascade_options"}}, .ranges = &cascade},
      {.path = {{.key = "solver_options"}}, .ranges = &solver},
      {.path = {{.key = "monolithic_options"}, {.key = "solver_options"}},
       .ranges = &solver},
      {.path = {{.key = "sddp_options"}, {.key = "forward_solver_options"}},
       .ranges = &solver},
      {.path = {{.key = "sddp_options"}, {.key = "backward_solver_options"}},
       .ranges = &solver},
  };
  const auto n_levels = level_count(final_root);
  for (std::size_t i = 0; i < n_levels; ++i) {
    const OptionPath level {
        {.key = "cascade_options"},
        {.key = "level_array"},
        {.index = i},
    };
    const auto at = [&level](std::initializer_list<std::string_view> keys)
    {
      OptionPath p = level;
      for (const auto k : keys) {
        p.push_back({.key = k});
      }
      return p;
    };
    groups.push_back({.path = at({"model_options"}), .ranges = &model});
    groups.push_back({.path = at({"sddp_options"}), .ranges = &sddp});
    groups.push_back({.path = at({"sddp_options", "forward_solver_options"}),
                      .ranges = &solver});
    groups.push_back({.path = at({"sddp_options", "backward_solver_options"}),
                      .ranges = &solver});
  }

  for (const auto& group : groups) {
    const auto obj = find_value(final_root, group.path);
    if (!obj || !obj->is_class()) {
      continue;
    }
    for (const auto& [name, rule] : *group.ranges) {
      OptionPath path = group.path;
      path.push_back({.key = name});
      const auto value = number_at(final_root, path);
      if (!value) {
        continue;
      }
      const bool bad_int = rule.integer && *value != std::floor(*value);
      if (in_range(*value, rule.range) && !bad_int) {
        continue;
      }
      errors.push_back(std::format(
          "Invalid option value: {} = {:g} is out of range (allowed: {}{}; "
          "set by {})",
          path_text(path),
          *value,
          rule.integer ? "an integer " : "",
          range_text(rule.range),
          origin_of(roots, layers, path, *value)));
    }
  }
  return errors;
}

void clamp_solver_threads(PlanningOptions& options)
{
  const int max_threads = std::max({
      1,
      static_cast<int>(std::thread::hardware_concurrency()),
      static_cast<int>(detected_physical_concurrency()),
  });
  const auto clamp = [max_threads](SolverOptions& so, std::string_view where)
  {
    if (so.threads > max_threads) {
      SPDLOG_WARN(
          "{}.threads = {} exceeds the {} logical CPUs of this machine: "
          "clamped to {}",
          where,
          so.threads,
          max_threads,
          max_threads);
      so.threads = max_threads;
    }
  };
  const auto clamp_opt =
      [&clamp](std::optional<SolverOptions>& so, std::string_view where)
  {
    if (so) {
      clamp(*so, where);
    }
  };
  clamp(options.solver_options, "solver_options");
  clamp_opt(options.monolithic_options.solver_options,
            "monolithic_options.solver_options");
  clamp_opt(options.sddp_options.forward_solver_options,
            "sddp_options.forward_solver_options");
  clamp_opt(options.sddp_options.backward_solver_options,
            "sddp_options.backward_solver_options");
  auto& levels = options.cascade_options.level_array;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    auto& method = levels[i].sddp_options;
    if (!method) {
      continue;
    }
    clamp_opt(method->forward_solver_options,
              std::format("cascade_options.level_array.{}.sddp_options."
                          "forward_solver_options",
                          i));
    clamp_opt(method->backward_solver_options,
              std::format("cascade_options.level_array.{}.sddp_options."
                          "backward_solver_options",
                          i));
  }
}

}  // namespace gtopt
