/**
 * @file      validate_option_ranges.hpp
 * @brief     Range check of the numeric option values a user gives
 * @date      2026-12-13
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The defaults schema (defaults_schema.hpp, `*_defaults.hpp`) declares a
 * numeric range for every integer / real entry of the built-in defaults
 * file.  `check_option_ranges` applies the same ranges to the values a
 * user sets (planning JSON, `--config` file, `--set`, CLI flags), in the
 * global option groups and in every cascade level override, plus a few
 * targeted ranges of the solver options (which have no defaults-file
 * entry).  A value out of range is an input error (exit code 2): before,
 * `scale_objective = -1` flipped the objective sign and
 * `demand_fail_cost = -1` paid the solver to shed load.
 */

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/planning_options.hpp>

namespace gtopt
{

/// The options as one input layer left them, as JSON
/// (`planning_options_to_json`).  Layers are given in precedence order
/// (lowest first); the last one holds the final values.
struct OptionLayer
{
  std::string_view name;  ///< e.g. "planning JSON", "--set"
  std::string json;  ///< `planning_options_to_json` after this layer
};

/**
 * @brief Check the final option values (the last layer) against the
 *        ranges of the defaults schema and the solver-option ranges.
 *
 * @return one message per value out of range, naming the option path,
 *         the value, the allowed range and the layer that set it (the
 *         lowest layer from which the value is unchanged).  Empty when
 *         every value is in range.
 */
[[nodiscard]] std::vector<std::string> check_option_ranges(
    std::span<const OptionLayer> layers);

/**
 * @brief Clamp every `threads` of the solver options above the machine's
 *        logical CPU count to that count, with one warning per option.
 *
 * Same bound as the HiGHS backend's clamp (issue #1079): an explicit
 * value within the hardware is the operator's choice, an absurd one
 * (`threads = 100000`) would make a backend size its thread pool from it.
 * `0` (automatic) is never touched.  Negative values are rejected earlier
 * by `check_option_ranges`.
 */
void clamp_solver_threads(PlanningOptions& options);

}  // namespace gtopt
