/**
 * @file      json_operating_map.hpp
 * @brief     JSON serialisation for OperatingMap, UserSet and UserTable
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/operating_map.hpp>
#include <gtopt/user_table.hpp>

namespace daw::json
{
using gtopt::MapAxis;
using gtopt::MapFlowBinding;
using gtopt::MapValue;
using gtopt::OperatingMap;
using gtopt::UserSet;
using gtopt::UserTable;

template<>
struct json_data_contract<MapAxis>
{
  using type = json_member_list<
      json_string<"name", Name>,
      json_string_null<"source", OptName>,
      json_string_null<"unit", OptName>,
      json_variant_null<"value", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_string_null<"grid", OptName>,
      json_number_null<"reference", OptReal>,
      json_string_null<"ref", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(MapAxis const& a) noexcept
  {
    return std::forward_as_tuple(
        a.name, a.source, a.unit, a.value, a.grid, a.reference, a.ref);
  }
};

template<>
struct json_data_contract<MapValue>
{
  using type = json_member_list<json_string<"name", Name>,
                                json_string_null<"unit", OptName>,
                                json_string_null<"param", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(MapValue const& v) noexcept
  {
    return std::forward_as_tuple(v.name, v.unit, v.param);
  }
};

template<>
struct json_data_contract<MapFlowBinding>
{
  using type = json_member_list<json_string<"flow", Name>,
                                json_string<"value", Name>,
                                json_number_null<"factor", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(
      MapFlowBinding const& f) noexcept
  {
    return std::forward_as_tuple(f.flow, f.value, f.factor);
  }
};

template<>
struct json_data_contract<OperatingMap>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"host", gtopt::SingleId, jvtl_SingleId>,
      json_string_null<"host_class", OptName>,
      json_array_null<"axes", std::vector<MapAxis>, MapAxis>,
      json_array_null<"values", std::vector<MapValue>, MapValue>,
      json_array_null<"points",
                      std::vector<std::vector<Real>>,
                      json_link_no_name<std::vector<Real>>>,
      json_array_null<"flows", std::vector<MapFlowBinding>, MapFlowBinding>,
      json_string_null<"formulation", OptName>,
      json_string_null<"extrapolate", OptName>,
      json_string_null<"capacity_value", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(
      OperatingMap const& m) noexcept
  {
    return std::forward_as_tuple(m.uid,
                                 m.name,
                                 m.active,
                                 m.type,
                                 m.host,
                                 m.host_class,
                                 m.axes,
                                 m.values,
                                 m.points,
                                 m.flows,
                                 m.formulation,
                                 m.extrapolate,
                                 m.capacity_value);
  }
};

template<>
struct json_data_contract<UserSet>
{
  using type = json_member_list<
      json_string<"name", Name>,
      json_array_null<"elements", std::vector<Real>, json_number_no_name<Real>>,
      json_string_null<"unit", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(UserSet const& s) noexcept
  {
    return std::forward_as_tuple(s.name, s.elements, s.unit);
  }
};

template<>
struct json_data_contract<UserTable>
{
  using type = json_member_list<
      json_string<"name", Name>,
      json_array_null<"index_sets", std::vector<Name>, std::string>,
      json_array_null<"keys",
                      std::vector<std::vector<Real>>,
                      json_link_no_name<std::vector<Real>>>,
      json_array_null<"values", std::vector<Real>, json_number_no_name<Real>>,
      json_string_null<"unit", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(UserTable const& t) noexcept
  {
    return std::forward_as_tuple(
        t.name, t.index_sets, t.keys, t.values, t.unit);
  }
};

}  // namespace daw::json
