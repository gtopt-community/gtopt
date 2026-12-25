/**
 * @file      json_sanity_options.hpp
 * @brief     JSON serialization for SanityOptions
 * @date      2026-11-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/enum_option.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_pampl_limits.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/sanity_options.hpp>

namespace daw::json
{
using gtopt::SanityOptions;

/// Custom construction: `seepage_check` / `bound_check` are named enums (string
/// in JSON), parsed with `require_enum` so a typo is a hard error.
struct SanityOptionsConstructor
{
  [[nodiscard]] SanityOptions operator()(
      OptBool enable,
      OptReal reward_fail_cost_ratio,
      OptReal profile_tolerance,
      OptReal line_x_outlier_factor,
      OptInt line_x_min_class_size,
      OptReal line_x_pu_max,
      OptReal line_xr_max,
      OptReal transformer_xr_max,
      OptInt max_offenders,
      OptName seepage_check,
      OptReal seepage_tolerance,
      OptName bound_check,
      OptInt bound_check_max_lines,
      std::optional<gtopt::PamplLimits> pampl_limits,
      OptBool state_bound_rule_check,
      OptInt validation_threads,
      OptReal hydro_factor_tolerance) const
  {
    SanityOptions opts {
        .enable = enable,
        .reward_fail_cost_ratio = reward_fail_cost_ratio,
        .profile_tolerance = profile_tolerance,
        .line_x_outlier_factor = line_x_outlier_factor,
        .line_x_min_class_size = line_x_min_class_size,
        .line_x_pu_max = line_x_pu_max,
        .line_xr_max = line_xr_max,
        .transformer_xr_max = transformer_xr_max,
        .max_offenders = max_offenders,
        .seepage_tolerance = seepage_tolerance,
        .bound_check_max_lines = bound_check_max_lines,
        .state_bound_rule_check = state_bound_rule_check,
        .validation_threads = validation_threads,
        .hydro_factor_tolerance = hydro_factor_tolerance,
        .pampl_limits = pampl_limits.value_or(gtopt::PamplLimits {}),
    };
    if (seepage_check) {
      opts.seepage_check = gtopt::require_enum<gtopt::SeepageCheckMode>(
          "seepage_check", *seepage_check);
    }
    if (bound_check) {
      opts.bound_check = gtopt::require_enum<gtopt::BoundCheckMode>(
          "bound_check", *bound_check);
    }
    return opts;
  }
};

template<>
struct json_data_contract<SanityOptions>
{
  using constructor_t = SanityOptionsConstructor;

  using type = json_member_list<
      json_bool_null<"enable", OptBool>,
      json_number_null<"reward_fail_cost_ratio", OptReal>,
      json_number_null<"profile_tolerance", OptReal>,
      json_number_null<"line_x_outlier_factor", OptReal>,
      json_number_null<"line_x_min_class_size", OptInt>,
      json_number_null<"line_x_pu_max", OptReal>,
      json_number_null<"line_xr_max", OptReal>,
      json_number_null<"transformer_xr_max", OptReal>,
      json_number_null<"max_offenders", OptInt>,
      json_string_null<"seepage_check", OptName>,
      json_number_null<"seepage_tolerance", OptReal>,
      json_string_null<"bound_check", OptName>,
      json_number_null<"bound_check_max_lines", OptInt>,
      json_class_null<"pampl_limits", std::optional<gtopt::PamplLimits>>,
      json_bool_null<"state_bound_rule_check", OptBool>,
      json_number_null<"validation_threads", OptInt>,
      json_number_null<"hydro_factor_tolerance", OptReal>>;

  static auto to_json_data(SanityOptions const& opt)
  {
    const OptName seepage_check_name = opt.seepage_check
        ? OptName {std::string(gtopt::enum_name(*opt.seepage_check))}
        : OptName {};
    const OptName bound_check_name = opt.bound_check
        ? OptName {std::string(gtopt::enum_name(*opt.bound_check))}
        : OptName {};
    return gtopt::json_tuple(
        opt.enable,
        opt.reward_fail_cost_ratio,
        opt.profile_tolerance,
        opt.line_x_outlier_factor,
        opt.line_x_min_class_size,
        opt.line_x_pu_max,
        opt.line_xr_max,
        opt.transformer_xr_max,
        opt.max_offenders,
        OptName {seepage_check_name},
        opt.seepage_tolerance,
        OptName {bound_check_name},
        opt.bound_check_max_lines,
        std::optional<gtopt::PamplLimits> {opt.pampl_limits},
        opt.state_bound_rule_check,
        opt.validation_threads,
        opt.hydro_factor_tolerance);
  }
};

}  // namespace daw::json
