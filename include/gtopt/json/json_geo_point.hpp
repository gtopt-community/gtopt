/**
 * @file      json_geo_point.hpp
 * @brief     JSON contract for GeoPoint (WGS84 line route vertex: point or
 * tower)
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/geo_point.hpp>

namespace daw::json
{
using gtopt::GeoPoint;

template<>
struct json_data_contract<GeoPoint>
{
  using type =
      json_member_list<json_number<"lat", gtopt::Real>,
                       json_number<"lon", gtopt::Real>,
                       json_string_null<"kind", gtopt::OptName>,
                       json_string_null<"name", gtopt::OptName>,
                       json_number_null<"elevation", gtopt::OptReal>,
                       json_string_null<"structure_type", gtopt::OptName>,
                       json_number_null<"attachment", gtopt::OptReal>,
                       json_number_null<"structure_height", gtopt::OptReal>>;

  constexpr static auto to_json_data(GeoPoint const& point)
  {
    return std::forward_as_tuple(point.lat,
                                 point.lon,
                                 point.kind,
                                 point.name,
                                 point.elevation,
                                 point.structure_type,
                                 point.attachment,
                                 point.structure_height);
  }
};

}  // namespace daw::json
