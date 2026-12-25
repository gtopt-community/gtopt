#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_flow_ramp.hpp>
#include <gtopt/json/json_right_bound_rule.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/waterway.hpp>

namespace daw::json
{
using gtopt::Waterway;

template<>
struct json_data_contract<Waterway>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_string_null<"description", OptName>,
      json_variant<"junction_a", SingleId>,
      json_variant_null<"junction_b", OptSingleId, jvtl_SingleId>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"lossfactor", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmin_fcost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fcost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"travel_time", OptReal>,
      json_string_null<"travel_mode", OptName>,
      json_number_null<"travel_buffers", OptInt>,
      json_number_null<"initial_transit_flow", OptReal>,
      json_class_null<"fmin_rule", std::optional<gtopt::RightBoundRule>>,
      json_class_null<"flow_ramp", std::optional<gtopt::FlowRamp>>>;

  constexpr static auto to_json_data(Waterway const& waterway)
  {
    return std::forward_as_tuple(waterway.uid,
                                 waterway.name,
                                 waterway.active,
                                 waterway.type,
                                 waterway.description,
                                 waterway.junction_a,
                                 waterway.junction_b,
                                 waterway.capacity,
                                 waterway.lossfactor,
                                 waterway.fmin,
                                 waterway.fmin_fcost,
                                 waterway.fmax,
                                 waterway.fcost,
                                 waterway.travel_time,
                                 waterway.travel_mode,
                                 waterway.travel_buffers,
                                 waterway.initial_transit_flow,
                                 waterway.fmin_rule,
                                 waterway.flow_ramp);
  }
};
}  // namespace daw::json
