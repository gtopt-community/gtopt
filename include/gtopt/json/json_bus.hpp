#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/bus.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>

namespace daw::json
{

using gtopt::Bus;

template<>
struct json_data_contract<Bus>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>,
                       json_string_null<"description", OptName>,
                       json_number_null<"voltage", OptReal>,
                       json_number_null<"reference_theta", OptReal>,
                       json_bool_null<"use_kirchhoff", OptBool>,
                       json_number_null<"vmin_pu", OptReal>,
                       json_number_null<"vmax_pu", OptReal>,
                       json_number_null<"reference_voltage", OptReal>,
                       json_number_null<"shunt_q", OptReal>,
                       json_number_null<"shunt_p", OptReal>,
                       json_bool_null<"ldf_radial", OptBool>,
                       json_string_null<"network_model", OptName>,
                       json_number_null<"lat", OptReal>,
                       json_number_null<"lon", OptReal>,
                       json_bool_null<"pricing_node", OptBool>,
                       json_string_null<"pricing_node_key", OptName>>;

  constexpr static auto to_json_data(Bus const& bus)
  {
    return std::forward_as_tuple(bus.uid,
                                 bus.name,
                                 bus.active,
                                 bus.type,
                                 bus.description,
                                 bus.voltage,
                                 bus.reference_theta,
                                 bus.use_kirchhoff,
                                 bus.vmin_pu,
                                 bus.vmax_pu,
                                 bus.reference_voltage,
                                 bus.shunt_q,
                                 bus.shunt_p,
                                 bus.ldf_radial,
                                 bus.network_model,
                                 bus.lat,
                                 bus.lon,
                                 bus.pricing_node,
                                 bus.pricing_node_key);
  }
};

}  // namespace daw::json
