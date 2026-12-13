/**
 * @file      json_lp_validation.hpp
 * @brief     JSON serialization for LpValidationOptions
 * @date      2026-05-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/lp_validation.hpp>

namespace daw::json
{
using gtopt::LpValidationOptions;

struct LpValidationOptionsConstructor
{
  [[nodiscard]] LpValidationOptions operator()(
      OptBool enable,
      OptReal coeff_warn_max,
      OptReal coeff_warn_min,
      OptReal bound_warn_max,
      OptReal rhs_warn_max,
      OptReal obj_warn_max,
      OptInt max_warnings_per_kind,
      OptBool non_finite_fatal,
      OptBool aggregate_warnings,
      OptBool warn_structural_free) const
  {
    LpValidationOptions opts;
    opts.enable = enable;
    opts.coeff_warn_max = coeff_warn_max;
    opts.coeff_warn_min = coeff_warn_min;
    opts.bound_warn_max = bound_warn_max;
    opts.rhs_warn_max = rhs_warn_max;
    opts.obj_warn_max = obj_warn_max;
    opts.max_warnings_per_kind = max_warnings_per_kind;
    opts.non_finite_fatal = non_finite_fatal;
    opts.aggregate_warnings = aggregate_warnings;
    opts.warn_structural_free = warn_structural_free;
    return opts;
  }
};

template<>
struct json_data_contract<LpValidationOptions>
{
  using constructor_t = LpValidationOptionsConstructor;

  using type =
      json_member_list<json_bool_null<"enable", OptBool>,
                       json_number_null<"coeff_warn_max", OptReal>,
                       json_number_null<"coeff_warn_min", OptReal>,
                       json_number_null<"bound_warn_max", OptReal>,
                       json_number_null<"rhs_warn_max", OptReal>,
                       json_number_null<"obj_warn_max", OptReal>,
                       json_number_null<"max_warnings_per_kind", OptInt>,
                       json_bool_null<"non_finite_fatal", OptBool>,
                       json_bool_null<"aggregate_warnings", OptBool>,
                       json_bool_null<"warn_structural_free", OptBool>>;

  static auto to_json_data(LpValidationOptions const& opt)
  {
    return gtopt::json_tuple(opt.enable,
                             opt.coeff_warn_max,
                             opt.coeff_warn_min,
                             opt.bound_warn_max,
                             opt.rhs_warn_max,
                             opt.obj_warn_max,
                             opt.max_warnings_per_kind,
                             opt.non_finite_fatal,
                             opt.aggregate_warnings,
                             opt.warn_structural_free);
  }
};

}  // namespace daw::json
