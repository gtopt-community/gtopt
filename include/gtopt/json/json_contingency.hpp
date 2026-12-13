/**
 * @file      json_contingency.hpp
 * @brief     JSON serialization for Contingency
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/contingency.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::Contingency;

template<>
struct json_data_contract<Contingency>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_string_null<"description", OptName>,
      json_array_null<"lines",
                      gtopt::Array<SingleId>,
                      json_variant_no_name<SingleId, jvtl_SingleId>>,
      json_array_null<"generators",
                      gtopt::Array<SingleId>,
                      json_variant_no_name<SingleId, jvtl_SingleId>>,
      json_string_null<"rating", OptName>,
      json_number_null<"penalty", OptReal>,
      json_array_null<"monitored",
                      std::optional<gtopt::Array<SingleId>>,
                      json_variant_no_name<SingleId, jvtl_SingleId>>>;

  constexpr static auto to_json_data(Contingency const& obj)
  {
    return std::forward_as_tuple(obj.uid,
                                 obj.name,
                                 obj.active,
                                 obj.type,
                                 obj.description,
                                 obj.lines,
                                 obj.generators,
                                 obj.rating,
                                 obj.penalty,
                                 obj.monitored);
  }
};

}  // namespace daw::json
