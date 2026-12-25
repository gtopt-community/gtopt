/**
 * @file      json_flow_ramp.hpp
 * @brief     JSON serialization for FlowRamp
 * @date      Mon Dec 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/flow_ramp.hpp>

namespace daw::json
{
using gtopt::FlowRamp;

template<>
struct json_data_contract<FlowRamp>
{
  using type =
      json_member_list<json_number_null<"ramp_up", gtopt::OptReal>,
                       json_number_null<"ramp_down", gtopt::OptReal>,
                       json_number_null<"daily_band", gtopt::OptReal>,
                       json_number_null<"initial_flow", gtopt::OptReal>,
                       json_bool_null<"soft", gtopt::OptBool>,
                       json_number_null<"penalty", gtopt::OptReal>,
                       json_number_null<"energy_factor", gtopt::OptReal>>;

  constexpr static auto to_json_data(FlowRamp const& ramp)
  {
    return std::forward_as_tuple(ramp.ramp_up,
                                 ramp.ramp_down,
                                 ramp.daily_band,
                                 ramp.initial_flow,
                                 ramp.soft,
                                 ramp.penalty,
                                 ramp.energy_factor);
  }
};
}  // namespace daw::json
