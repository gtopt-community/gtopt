/**
 * @file      json_fuel_period.hpp
 * @brief     JSON serialization for FuelPeriod (Generator.fuel_schedule)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/fuel_period.hpp>
#include <gtopt/json/json_basic_types.hpp>

namespace daw::json
{
using gtopt::FuelPeriod;

template<>
struct json_data_contract<FuelPeriod>
{
  using type = json_member_list<json_number<"stage", Uid>,
                                json_number_null<"block", OptUid>,
                                json_string<"fuel_carrier", Name>>;

  constexpr static auto to_json_data(FuelPeriod const& p)
  {
    return std::forward_as_tuple(p.stage, p.block, p.fuel_carrier);
  }
};

}  // namespace daw::json
