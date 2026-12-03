/**
 * @file      json_resource_limits.hpp
 * @brief     JSON serialization for ResourceLimits
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/resource_limits.hpp>

namespace daw::json
{
using gtopt::ResourceLimits;

template<>
struct json_data_contract<ResourceLimits>
{
  using type =
      json_member_list<json_number_null<"max_scenarios", OptInt>,
                       json_number_null<"max_stages", OptInt>,
                       json_number_null<"max_blocks", OptInt>,
                       json_number_null<"max_lp_rows", OptInt>,
                       json_number_null<"max_lp_cols", OptInt>,
                       json_number_null<"max_lp_nonzeros", OptInt>,
                       json_number_null<"max_input_file_size", OptReal>>;

  static auto to_json_data(ResourceLimits const& opt)
  {
    return std::forward_as_tuple(opt.max_scenarios,
                                 opt.max_stages,
                                 opt.max_blocks,
                                 opt.max_lp_rows,
                                 opt.max_lp_cols,
                                 opt.max_lp_nonzeros,
                                 opt.max_input_file_size);
  }
};

}  // namespace daw::json
