/**
 * @file      json_commodity_demand.hpp
 * @brief     JSON serialisation for ``CommodityDemand``
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/commodity_demand.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::CommodityDemand;

template<>
struct json_data_contract<CommodityDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant_null<"commodity_node", OptSingleId, jvtl_SingleId>,
      json_variant_null<"lmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"min_energy", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"max_energy", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"min_energy_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"price", OptTBRealFieldSched, jvtl_TBRealFieldSched>>;

  [[nodiscard]] constexpr static auto to_json_data(
      CommodityDemand const& cd) noexcept
  {
    return std::forward_as_tuple(cd.uid,
                                 cd.name,
                                 cd.active,
                                 cd.type,
                                 cd.commodity_node,
                                 cd.lmax,
                                 cd.lmin,
                                 cd.min_energy,
                                 cd.max_energy,
                                 cd.min_energy_cost,
                                 cd.price);
  }
};
}  // namespace daw::json
