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

using gtopt::ZipLoad;

template<>
struct json_data_contract<ZipLoad>
{
  /// Build the struct from the parsed members: an absent coefficient is
  /// 0 (a fixed PQ load is the all-zero default).
  struct constructor_t
  {
    [[nodiscard]] gtopt::ZipLoad operator()(OptReal pz,
                                            OptReal pi,
                                            OptReal pp,
                                            OptReal qz,
                                            OptReal qi,
                                            OptReal qp) const
    {
      return gtopt::ZipLoad {.pz = pz.value_or(0.0),
                             .pi = pi.value_or(0.0),
                             .pp = pp.value_or(0.0),
                             .qz = qz.value_or(0.0),
                             .qi = qi.value_or(0.0),
                             .qp = qp.value_or(0.0)};
    }
  };

  using type = json_member_list<json_number_null<"pz", OptReal>,
                                json_number_null<"pi", OptReal>,
                                json_number_null<"pp", OptReal>,
                                json_number_null<"qz", OptReal>,
                                json_number_null<"qi", OptReal>,
                                json_number_null<"qp", OptReal>>;

  constexpr static auto to_json_data(ZipLoad const& z)
  {
    // by value: daw::json stores the tuple; rvalue refs would dangle
    return std::make_tuple(OptReal {z.pz},
                           OptReal {z.pi},
                           OptReal {z.pp},
                           OptReal {z.qz},
                           OptReal {z.qi},
                           OptReal {z.qp});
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
      json_variant_null<"pricing_node", OptSingleId, jvtl_SingleId>,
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
      json_number_null<"lifetime", OptReal>,
      json_number_null<"power_factor", OptReal>,
      json_variant_null<"qload", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_class_null<"zip", gtopt::OptZipLoad>,
      json_variant_null<"sink_price",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_string_null<"emin_mode", OptName>,
      json_string_null<"emin_period", OptName>,
      json_number_null<"lat", OptReal>,
      json_number_null<"lon", OptReal>,
      json_variant_null<"customers", OptTRealFieldSched, jvtl_TRealFieldSched>>;

  constexpr static auto to_json_data(Demand const& demand)
  {
    return std::forward_as_tuple(demand.uid,
                                 demand.name,
                                 demand.active,
                                 demand.type,
                                 demand.description,
                                 demand.bus,
                                 demand.pricing_node,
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
                                 demand.lifetime,
                                 demand.power_factor,
                                 demand.qload,
                                 demand.zip,
                                 demand.sink_price,
                                 demand.emin_mode,
                                 demand.emin_period,
                                 demand.lat,
                                 demand.lon,
                                 demand.customers);
  }
};

}  // namespace daw::json
