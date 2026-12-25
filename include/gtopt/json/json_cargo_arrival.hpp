/**
 * @file      json_cargo_arrival.hpp
 * @brief     JSON serialization for CargoArrival (supply ``arrivals``)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/cargo_arrival.hpp>
#include <gtopt/json/json_basic_types.hpp>

namespace daw::json
{
using gtopt::CargoArrival;
using gtopt::CargoDelay;

template<>
struct json_data_contract<CargoDelay>
{
  using type = json_member_list<json_number<"scenario", Uid>,
                                json_number<"hours", Real>>;

  constexpr static auto to_json_data(CargoDelay const& d)
  {
    return std::forward_as_tuple(d.scenario, d.hours);
  }
};

template<>
struct json_data_contract<CargoArrival>
{
  using type = json_member_list<
      json_string_null<"name", OptName>,
      json_number<"cargo", Real>,
      json_number<"arrival", Real>,
      json_number_null<"unloading_rate", OptReal>,
      json_string_null<"berth", OptName>,
      json_number_null<"price", OptReal>,
      json_array_null<"delay", Array<CargoDelay>, CargoDelay>,
      json_array_null<"cancelled", Array<Uid>, json_number_no_name<Uid>>>;

  constexpr static auto to_json_data(CargoArrival const& c)
  {
    return std::forward_as_tuple(c.name,
                                 c.cargo,
                                 c.arrival,
                                 c.unloading_rate,
                                 c.berth,
                                 c.price,
                                 c.delay,
                                 c.cancelled);
  }
};

}  // namespace daw::json
