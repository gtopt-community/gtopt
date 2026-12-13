/**
 * @file      malloc_tuning.cpp
 * @brief     Opt-in allocator tuning of the standalone binary (jemalloc THP)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/malloc_tuning.hpp>

namespace gtopt
{

std::optional<bool> parse_malloc_switch(std::string_view value) noexcept
{
  constexpr std::array<std::string_view, 4> yes {
      "1",
      "true",
      "yes",
      "on",
  };
  constexpr std::array<std::string_view, 4> no {
      "0",
      "false",
      "no",
      "off",
  };
  const auto matches = [value](std::string_view name) noexcept
  { return value == name; };
  if (std::ranges::any_of(yes, matches)) {
    return true;
  }
  if (std::ranges::any_of(no, matches)) {
    return false;
  }
  return std::nullopt;
}

bool malloc_thp_requested(std::span<const std::string> args,
                          const char* env_value) noexcept
{
  // Same reading as cli::command_line_parser for a bool option with an
  // implicit value: `--flag=<v>`, or `--flag <v>` when the next token does
  // not start with '-', else the bare flag (= true).
  std::optional<bool> from_args;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view a = args[i];
    if (a == malloc_thp_flag) {
      if (i + 1 < args.size() && !args[i + 1].starts_with('-')) {
        ++i;
        from_args = parse_malloc_switch(args[i]).value_or(false);
      } else {
        from_args = true;
      }
    } else if (a.starts_with(malloc_thp_flag)
               && a.size() > malloc_thp_flag.size()
               && a[malloc_thp_flag.size()] == '=')
    {
      from_args = parse_malloc_switch(a.substr(malloc_thp_flag.size() + 1))
                      .value_or(false);
    }
  }
  if (from_args) {
    return *from_args;
  }
  if (env_value != nullptr) {
    return parse_malloc_switch(env_value).value_or(false);
  }
  return false;
}

std::string malloc_conf_with_thp(std::string_view current_conf)
{
  // jemalloc's own option syntax ("key:value,key:value"), not CSV data:
  // the switch's options first, then the user's, joined by jemalloc's
  // ',' separator; an empty group adds nothing.
  const std::array<std::string_view, 2> groups {
      malloc_thp_conf,
      current_conf,
  };
  return std::ranges::to<std::string>(
      groups
      | std::views::filter([](std::string_view group) noexcept
                           { return !group.empty(); })
      | std::views::join_with(','));
}

MallocThpPlan plan_malloc_thp(std::span<const std::string> args,
                              const char* env_thp,
                              const char* env_applied,
                              const char* env_malloc_conf)
{
  if (!malloc_thp_requested(args, env_thp)) {
    return {};
  }
  if (env_applied != nullptr && std::string_view {env_applied} == "1") {
    return {
        .action = MallocThpAction::applied,
    };
  }
  return {
      .action = MallocThpAction::reexec,
      .malloc_conf = malloc_conf_with_thp(
          env_malloc_conf != nullptr ? std::string_view {env_malloc_conf}
                                     : std::string_view {}),
  };
}

std::optional<std::string> active_thp_mode(std::string_view sysfs_text)
{
  const auto open = sysfs_text.find('[');
  if (open == std::string_view::npos) {
    return std::nullopt;
  }
  const auto close = sysfs_text.find(']', open + 1);
  if (close == std::string_view::npos || close == open + 1) {
    return std::nullopt;
  }
  return std::string {sysfs_text.substr(open + 1, close - open - 1)};
}

}  // namespace gtopt
