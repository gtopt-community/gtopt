/**
 * @file      slack_mode.hpp
 * @brief     Hard / soft mode of a constraint that can be relaxed at a cost
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Several elements have a constraint that is hard by default and soft
 * (relaxed by a slack column priced at a cost) on request:
 * `UserConstraint.penalty`, the storage `efin_cost`, `pmin_fcost`, ...
 * Before 1.4.1 the cost field alone decided: unset or `0` meant HARD,
 * which contradicts the mathematics (a slack at cost 0 is a free slack),
 * issue #1104.
 *
 * The rule is now "0 always means 0": the mode is a WORD in its own field
 * `<x>_mode` (`hard` | `soft`) next to the numeric cost field (the cost
 * field stays numeric: in a schedule field a string is a file name).
 *
 * | `<x>_mode` | cost       | result                                    |
 * |------------|------------|-------------------------------------------|
 * | unset      | unset      | hard                                      |
 * | unset      | > 0        | soft at the cost                          |
 * | unset      | 0          | error: say `soft` (free slack) or `hard`  |
 * | `hard`     | unset      | hard                                      |
 * | `hard`     | set        | error: a cost under `hard`                |
 * | `soft`     | unset      | error: soft needs a cost                  |
 * | `soft`     | >= 0       | soft at the cost (0 = free slack)         |
 * | any        | < 0 / NaN / inf | error                                |
 *
 * `resolve_slack()` applies the table once, at element construction, so
 * the LP builders only see "hard" or "soft at cost c".
 */

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// Whether a relaxable constraint is hard or soft (slack at a cost).
enum class SlackMode : uint8_t
{
  hard = 0,  ///< No slack: the constraint must hold
  soft = 1,  ///< Slack column priced at the element's cost (0 = free)
};

inline constexpr auto slack_mode_entries = std::to_array<EnumEntry<SlackMode>>({
    {.name = "hard", .value = SlackMode::hard},
    {.name = "soft", .value = SlackMode::soft},
});

[[nodiscard]] constexpr auto enum_entries(SlackMode /*tag*/) noexcept
{
  return std::span {slack_mode_entries};
}

/// JSON field names of one mode / cost pair, for the error messages.
struct SlackFieldNames
{
  std::string_view mode {};  ///< e.g. "penalty_mode", "efin_mode"
  std::string_view cost {};  ///< e.g. "penalty", "efin_cost"
};

/// Result of `resolve_slack()`: hard, or soft at a finite cost >= 0.
struct ResolvedSlack
{
  SlackMode mode {SlackMode::hard};
  double cost {0.0};  ///< Meaningful only when `mode == soft`

  [[nodiscard]] constexpr bool is_soft() const noexcept
  {
    return mode == SlackMode::soft;
  }

  /// The soft cost, or nullopt when hard.
  [[nodiscard]] constexpr std::optional<double> soft_cost() const noexcept
  {
    return is_soft() ? std::optional<double> {cost} : std::nullopt;
  }

  friend constexpr bool operator==(const ResolvedSlack&,
                                   const ResolvedSlack&) = default;
};

/**
 * @brief Resolve the mode / cost pair of one element (see the file table).
 *
 * @param owner  "<class> '<name>'" of the element, for the messages
 * @param names  the JSON field names of the pair
 * @param mode   the `<x>_mode` field as written (unset = inferred)
 * @param cost   the cost field as written
 * @return the resolved slack, or an error message naming the element and
 *         the fields
 */
[[nodiscard]] inline std::expected<ResolvedSlack, std::string> resolve_slack(
    std::string_view owner,
    SlackFieldNames names,
    const std::optional<std::string>& mode,
    std::optional<double> cost)
{
  if (cost.has_value() && !std::isfinite(*cost)) {
    return std::unexpected(
        std::format("{}: {} = {} is not finite; an infinite cost is not a "
                    "hard constraint, write {} = \"hard\"",
                    owner,
                    names.cost,
                    *cost,
                    names.mode));
  }
  if (cost.has_value() && *cost < 0.0) {
    return std::unexpected(std::format(
        "{}: {} = {:g} is negative (a slack cost is >= 0; a negative cost "
        "pays the solver to violate the constraint)",
        owner,
        names.cost,
        *cost));
  }

  if (!mode.has_value() || mode->empty()) {
    if (!cost.has_value()) {
      return ResolvedSlack {.mode = SlackMode::hard};
    }
    if (*cost == 0.0) {
      return std::unexpected(std::format(
          "{}: {} = 0 is ambiguous: before 1.4.1 it made the constraint "
          "hard; 0 now always means 0.  Write {} = \"soft\" for a free "
          "slack, or {} = \"hard\" (and drop {})",
          owner,
          names.cost,
          names.mode,
          names.mode,
          names.cost));
    }
    return ResolvedSlack {.mode = SlackMode::soft, .cost = *cost};
  }

  const auto parsed = enum_from_name<SlackMode>(*mode);
  if (!parsed.has_value()) {
    return std::unexpected(std::format(
        "{}: unknown {} '{}' (valid: hard, soft)", owner, names.mode, *mode));
  }
  if (*parsed == SlackMode::hard) {
    if (cost.has_value()) {
      return std::unexpected(
          std::format("{}: {} = \"hard\" with {} = {:g}; a hard constraint "
                      "has no slack cost (drop {}, or use \"soft\")",
                      owner,
                      names.mode,
                      names.cost,
                      *cost,
                      names.cost));
    }
    return ResolvedSlack {.mode = SlackMode::hard};
  }
  if (!cost.has_value()) {
    return std::unexpected(
        std::format("{}: {} = \"soft\" needs {} (the slack cost; 0 = "
                    "free slack)",
                    owner,
                    names.mode,
                    names.cost));
  }
  return ResolvedSlack {.mode = SlackMode::soft, .cost = *cost};
}

}  // namespace gtopt
