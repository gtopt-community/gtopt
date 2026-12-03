/**
 * @file      json_pampl_limits.hpp
 * @brief     JSON serialization for PamplLimits
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/pampl_limits.hpp>

namespace daw::json
{
using gtopt::PamplLimits;

template<>
struct json_data_contract<PamplLimits>
{
  using type =
      json_member_list<json_bool_null<"enable", OptBool>,
                       json_number_null<"max_file_bytes", OptInt>,
                       json_number_null<"max_statements", OptInt>,
                       json_number_null<"max_expression_tokens", OptInt>,
                       json_number_null<"max_nesting_depth", OptInt>,
                       json_number_null<"max_identifier_length", OptInt>,
                       json_number_null<"max_string_length", OptInt>,
                       json_number_null<"max_expansion_size", OptInt>,
                       json_number_null<"max_abs_value", OptReal>,
                       json_bool_null<"reject_reserved_names", OptBool>,
                       json_bool_null<"reject_trivial_constraints", OptBool>,
                       json_bool_null<"require_utf8", OptBool>>;

  static auto to_json_data(PamplLimits const& opt)
  {
    return std::forward_as_tuple(opt.enable,
                                 opt.max_file_bytes,
                                 opt.max_statements,
                                 opt.max_expression_tokens,
                                 opt.max_nesting_depth,
                                 opt.max_identifier_length,
                                 opt.max_string_length,
                                 opt.max_expansion_size,
                                 opt.max_abs_value,
                                 opt.reject_reserved_names,
                                 opt.reject_trivial_constraints,
                                 opt.require_utf8);
  }
};

}  // namespace daw::json
