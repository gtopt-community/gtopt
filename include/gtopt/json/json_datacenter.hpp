/**
 * @file      json_datacenter.hpp
 * @brief     JSON serialisation for ``DataCenter`` and its nested parts
 * @date      Wed Dec  9 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/datacenter.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::DataCenter;
using gtopt::DataCenterCohort;
using gtopt::DataCenterShift;
using gtopt::TokenTranche;

template<>
struct json_data_contract<TokenTranche>
{
  using type = json_member_list<
      json_variant_null<"price", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"quantity", OptTRealFieldSched, jvtl_TRealFieldSched>>;

  constexpr static auto to_json_data(TokenTranche const& t)
  {
    return std::forward_as_tuple(t.price, t.quantity);
  }
};

template<>
struct json_data_contract<DataCenterShift>
{
  using type = json_member_list<
      json_variant<"datacenter", SingleId>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"quantity", OptTRealFieldSched, jvtl_TRealFieldSched>>;

  constexpr static auto to_json_data(DataCenterShift const& s)
  {
    return std::forward_as_tuple(s.datacenter, s.cost, s.quantity);
  }
};

template<>
struct json_data_contract<DataCenterCohort>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_number_null<"tokens_per_mwh", OptReal>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expcap", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expmod", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capmax", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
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
      json_bool_null<"integer_expmod", OptBool>>;

  constexpr static auto to_json_data(DataCenterCohort const& c)
  {
    return std::forward_as_tuple(c.uid,
                                 c.name,
                                 c.active,
                                 c.tokens_per_mwh,
                                 c.capacity,
                                 c.expcap,
                                 c.expmod,
                                 c.capmax,
                                 c.annual_capcost,
                                 c.overnight_capcost,
                                 c.economic_life,
                                 c.wacc,
                                 c.fixed_om_cost,
                                 c.lifetime,
                                 c.integer_expmod);
  }
};

template<>
struct json_data_contract<DataCenter>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"bus", SingleId>,
      json_variant_null<"pricing_node", OptSingleId, jvtl_SingleId>,
      json_array_null<"cohort_array",
                      std::vector<DataCenterCohort>,
                      DataCenterCohort>,
      json_array_null<"token_tranches",
                      std::vector<TokenTranche>,
                      TokenTranche>,
      json_number_null<"firm_share", OptReal>,
      json_number_null<"utilization", OptReal>,
      json_number_null<"curtail_budget", OptReal>,
      json_string_null<"flex_window", OptName>,
      json_array_null<"shift_array",
                      std::vector<DataCenterShift>,
                      DataCenterShift>,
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
      json_number_null<"lifetime", OptReal>>;

  constexpr static auto to_json_data(DataCenter const& dc)
  {
    return std::forward_as_tuple(dc.uid,
                                 dc.name,
                                 dc.active,
                                 dc.type,
                                 dc.bus,
                                 dc.pricing_node,
                                 dc.cohort_array,
                                 dc.token_tranches,
                                 dc.firm_share,
                                 dc.utilization,
                                 dc.curtail_budget,
                                 dc.flex_window,
                                 dc.shift_array,
                                 dc.capacity,
                                 dc.expcap,
                                 dc.expmod,
                                 dc.capmax,
                                 dc.annual_capcost,
                                 dc.annual_derating,
                                 dc.integer_expmod,
                                 dc.overnight_capcost,
                                 dc.economic_life,
                                 dc.wacc,
                                 dc.fixed_om_cost,
                                 dc.lifetime);
  }
};
}  // namespace daw::json
