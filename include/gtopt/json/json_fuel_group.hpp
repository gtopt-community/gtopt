/**
 * @file      json_fuel_group.hpp
 * @brief     JSON serialization for FuelGroup
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/fuel_group.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::FuelGroup;

template<>
struct json_data_contract<FuelGroup>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"description", OptName>,
      json_array_null<"fuels",
                      gtopt::Array<SingleId>,
                      json_variant_no_name<SingleId, jvtl_SingleId>>,
      json_array_null<"coefficients", Array<Real>, json_number_no_name<Real>>,
      json_variant_null<"max_offtake_day",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"max_offtake_day_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_number_null<"offtake_day_start_hour", OptReal>>;

  constexpr static auto to_json_data(FuelGroup const& obj)
  {
    return std::forward_as_tuple(obj.uid,
                                 obj.name,
                                 obj.active,
                                 obj.description,
                                 obj.fuels,
                                 obj.coefficients,
                                 obj.max_offtake_day,
                                 obj.max_offtake_day_cost,
                                 obj.offtake_day_start_hour);
  }
};

}  // namespace daw::json
