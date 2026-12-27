/**
 * @file      json_flowgate.hpp
 * @brief     JSON serialization for Flowgate
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/flowgate.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::Flowgate;

template<>
struct json_data_contract<Flowgate>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"description", OptName>,
      json_array_null<"lines",
                      gtopt::Array<SingleId>,
                      json_variant_no_name<SingleId, jvtl_SingleId>>,
      json_array_null<"coefficients", Array<Real>, json_number_no_name<Real>>,
      json_variant_null<"min_flow", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"max_flow", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"penalty", OptReal>,
      json_string_null<"penalty_mode", OptName>>;

  constexpr static auto to_json_data(Flowgate const& obj)
  {
    return std::forward_as_tuple(obj.uid,
                                 obj.name,
                                 obj.active,
                                 obj.description,
                                 obj.lines,
                                 obj.coefficients,
                                 obj.min_flow,
                                 obj.max_flow,
                                 obj.penalty,
                                 obj.penalty_mode);
  }
};

}  // namespace daw::json
