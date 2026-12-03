/**
 * @file      json_demand.hpp
 * @brief     JSON serialization for Demand and DemandAttrs
 * @date      Fri Mar 28 17:12:24 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides the daw::json data contract specializations for
 * serializing and deserializing Demand attributes to and from JSON.
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/demand.hpp>
#include <gtopt/json/json_fail_segment.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{

using gtopt::DemandAttrs;

template<>
struct json_data_contract<DemandAttrs>
{
  using type = json_member_list<
      json_string_null<"type", OptName>,
      json_string_null<"description", OptName>,
      json_variant<"bus", SingleId>,
      json_variant_null<"lmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lossfactor",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"fcost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_array_null<"fail_segments",
                      std::vector<gtopt::FailSegment>,
                      gtopt::FailSegment>,
      json_bool_null<"forced", OptBool>,
      json_variant_null<"emin", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"ecost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expcap", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expmod", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capmax", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"annual_derating",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_bool_null<"integer_expmod", OptBool>>;

  constexpr static auto to_json_data(DemandAttrs const& attrs)
  {
    return std::forward_as_tuple(attrs.type,
                                 attrs.description,
                                 attrs.bus,
                                 attrs.lmax,
                                 attrs.lmin,
                                 attrs.lossfactor,
                                 attrs.fcost,
                                 attrs.fail_segments,
                                 attrs.forced,
                                 attrs.emin,
                                 attrs.ecost,
                                 attrs.capacity,
                                 attrs.expcap,
                                 attrs.expmod,
                                 attrs.capmax,
                                 attrs.annual_capcost,
                                 attrs.annual_derating,
                                 attrs.integer_expmod);
  }
};

using gtopt::Demand;

template<>
struct json_data_contract<Demand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_string_null<"description", OptName>,
      json_variant<"bus", SingleId>,
      json_variant_null<"lmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lossfactor",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"fcost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_array_null<"fail_segments",
                      std::vector<gtopt::FailSegment>,
                      gtopt::FailSegment>,
      json_bool_null<"forced", OptBool>,
      json_variant_null<"emin", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"ecost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expcap", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expmod", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capmax", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"annual_derating",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_bool_null<"integer_expmod", OptBool>,
      json_variant_null<"overnight_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"economic_life",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"wacc", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"fixed_om_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_number_null<"power_factor", OptReal>,
      json_variant_null<"qload", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"sink_price",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_string_null<"emin_period", OptName>>;

  constexpr static auto to_json_data(Demand const& demand)
  {
    return std::forward_as_tuple(demand.uid,
                                 demand.name,
                                 demand.active,
                                 demand.type,
                                 demand.description,
                                 demand.bus,
                                 demand.lmax,
                                 demand.lmin,
                                 demand.lossfactor,
                                 demand.fcost,
                                 demand.fail_segments,
                                 demand.forced,
                                 demand.emin,
                                 demand.ecost,
                                 demand.capacity,
                                 demand.expcap,
                                 demand.expmod,
                                 demand.capmax,
                                 demand.annual_capcost,
                                 demand.annual_derating,
                                 demand.integer_expmod,
                                 demand.overnight_capcost,
                                 demand.economic_life,
                                 demand.wacc,
                                 demand.fixed_om_cost,
                                 demand.power_factor,
                                 demand.qload,
                                 demand.sink_price,
                                 demand.emin_period);
  }
};

}  // namespace daw::json
