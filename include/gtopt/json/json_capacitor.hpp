/**
 * @file      json_capacitor.hpp
 * @brief     JSON serialisation for ``Capacitor``
 * @date      Fri Nov 28 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/capacitor.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::Capacitor;

template<>
struct json_data_contract<Capacitor>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_variant<"bus", SingleId>,
      json_number_null<"q_step", OptReal>,
      json_bool_null<"switched", OptBool>,
      json_bool_null<"integer_steps", OptBool>,
      json_variant_null<"ldf_vsq", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"vmin_pu", OptReal>,
      json_number_null<"vmax_pu", OptReal>,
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
      json_number_null<"lat", OptReal>,
      json_number_null<"lon", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(Capacitor const& c) noexcept
  {
    return std::forward_as_tuple(c.uid,
                                 c.name,
                                 c.active,
                                 c.bus,
                                 c.q_step,
                                 c.switched,
                                 c.integer_steps,
                                 c.ldf_vsq,
                                 c.vmin_pu,
                                 c.vmax_pu,
                                 c.capacity,
                                 c.expcap,
                                 c.expmod,
                                 c.capmax,
                                 c.annual_capcost,
                                 c.annual_derating,
                                 c.integer_expmod,
                                 c.lat,
                                 c.lon);
  }
};
}  // namespace daw::json
