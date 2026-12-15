/**
 * @file      json_carrier_process.hpp
 * @brief     JSON serialisation for ``CarrierProcess`` and ``ProcessFlow``
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A flow is ``{"node_carrier": "commodity", "node": "DSL", "ratio": 0.7,
 * "mode": 1}``; ``node_carrier`` defaults to ``commodity``, ``ratio`` to 1
 * and ``mode`` to 1.  The carrier string is parsed with
 * ``require_enum`` (an unknown carrier names the valid ones).
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/carrier.hpp>
#include <gtopt/carrier_process.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/json/json_write.hpp>

namespace daw::json
{
using gtopt::CarrierProcess;
using gtopt::ProcessFlow;

/// Builds a flow from its nullable JSON members, applying the defaults.
struct ProcessFlowConstructor
{
  [[nodiscard]] ProcessFlow operator()(const OptName& node_carrier,
                                       const OptSingleId& node,
                                       OptReal ratio,
                                       OptInt mode) const
  {
    ProcessFlow f;
    if (node_carrier.has_value() && !node_carrier->empty()) {
      f.node_carrier =
          gtopt::require_enum<gtopt::Carrier>("node_carrier", *node_carrier);
    }
    f.node = node.value_or(gtopt::SingleId {gtopt::unknown_uid});
    f.ratio = ratio.value_or(1.0);
    f.mode = mode;
    return f;
  }
};

template<>
struct json_data_contract<ProcessFlow>
{
  using constructor_t = ProcessFlowConstructor;

  using type =
      json_member_list<json_string_null<"node_carrier", OptName>,
                       json_variant_null<"node", OptSingleId, jvtl_SingleId>,
                       json_number_null<"ratio", OptReal>,
                       json_number_null<"mode", OptInt>>;

  static auto to_json_data(ProcessFlow const& f)
  {
    return gtopt::json_tuple(
        OptName {std::string {gtopt::enum_name(f.node_carrier)}},
        OptSingleId {f.node},
        OptReal {f.ratio},
        f.mode);
  }
};

template<>
struct json_data_contract<CarrierProcess>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_array_null<"inputs", std::vector<ProcessFlow>, ProcessFlow>,
      json_array_null<"outputs", std::vector<ProcessFlow>, ProcessFlow>,
      json_variant_null<"vcost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"capacity_factor",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_number_null<"capacity_to_activity", OptReal>,
      json_variant_null<"annual_fixed_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"capmin", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"lifetime", OptReal>,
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
      json_variant_null<"wacc", OptTRealFieldSched, jvtl_TRealFieldSched>>;

  [[nodiscard]] constexpr static auto to_json_data(
      CarrierProcess const& p) noexcept
  {
    return std::forward_as_tuple(p.uid,
                                 p.name,
                                 p.active,
                                 p.type,
                                 p.inputs,
                                 p.outputs,
                                 p.vcost,
                                 p.capacity_factor,
                                 p.capacity_to_activity,
                                 p.annual_fixed_cost,
                                 p.capmin,
                                 p.lifetime,
                                 p.capacity,
                                 p.expcap,
                                 p.expmod,
                                 p.capmax,
                                 p.annual_capcost,
                                 p.annual_derating,
                                 p.integer_expmod,
                                 p.overnight_capcost,
                                 p.economic_life,
                                 p.wacc);
  }
};
}  // namespace daw::json
