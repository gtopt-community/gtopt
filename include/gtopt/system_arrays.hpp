/**
 * @file      system_arrays.hpp
 * @brief     Visit every element array of a System with its JSON key
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `for_each_system_array(sys, f)` calls `f(key, array)` for each of the
 * 95 `*_array` members of `System`, in the order of its JSON contract
 * (`json/json_system.hpp`), `key` being the JSON member name.  The
 * test `test_system_arrays.cpp` pins the list against the contract.
 *
 * `element_identity(e)` is the (uid, name) of an element: `unknown_uid` /
 * empty for a class without a plain `Uid uid` / `Name name` member.
 */

#pragma once

#include <concepts>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtopt/basic_types.hpp>
#include <gtopt/element_origin.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

/// Call @p f (key, array) for every element array of @p sys.
template<typename SystemT, typename F>
  requires std::same_as<std::remove_const_t<SystemT>, System>
constexpr void for_each_system_array(SystemT& sys, F&& f)
{
  f(std::string_view {"bus_array"}, sys.bus_array);
  f(std::string_view {"demand_array"}, sys.demand_array);
  f(std::string_view {"generator_array"}, sys.generator_array);
  f(std::string_view {"line_array"}, sys.line_array);
  f(std::string_view {"generator_profile_array"}, sys.generator_profile_array);
  f(std::string_view {"demand_profile_array"}, sys.demand_profile_array);
  f(std::string_view {"capacity_profile_array"}, sys.capacity_profile_array);
  f(std::string_view {"datacenter_array"}, sys.datacenter_array);
  f(std::string_view {"battery_array"}, sys.battery_array);
  f(std::string_view {"capacitor_array"}, sys.capacitor_array);
  f(std::string_view {"converter_array"}, sys.converter_array);
  f(std::string_view {"thermal_node_array"}, sys.thermal_node_array);
  f(std::string_view {"thermal_storage_array"}, sys.thermal_storage_array);
  f(std::string_view {"hydrogen_node_array"}, sys.hydrogen_node_array);
  f(std::string_view {"hydrogen_storage_array"}, sys.hydrogen_storage_array);
  f(std::string_view {"hydrogen_demand_array"}, sys.hydrogen_demand_array);
  f(std::string_view {"ammonia_node_array"}, sys.ammonia_node_array);
  f(std::string_view {"ammonia_storage_array"}, sys.ammonia_storage_array);
  f(std::string_view {"diesel_node_array"}, sys.diesel_node_array);
  f(std::string_view {"diesel_tank_array"}, sys.diesel_tank_array);
  f(std::string_view {"diesel_route_array"}, sys.diesel_route_array);
  f(std::string_view {"diesel_supply_array"}, sys.diesel_supply_array);
  f(std::string_view {"diesel_demand_array"}, sys.diesel_demand_array);
  f(std::string_view {"diesel_generator_link_array"},
    sys.diesel_generator_link_array);
  f(std::string_view {"fuel_oil_node_array"}, sys.fuel_oil_node_array);
  f(std::string_view {"fuel_oil_tank_array"}, sys.fuel_oil_tank_array);
  f(std::string_view {"fuel_oil_route_array"}, sys.fuel_oil_route_array);
  f(std::string_view {"fuel_oil_supply_array"}, sys.fuel_oil_supply_array);
  f(std::string_view {"fuel_oil_demand_array"}, sys.fuel_oil_demand_array);
  f(std::string_view {"fuel_oil_generator_link_array"},
    sys.fuel_oil_generator_link_array);
  f(std::string_view {"coal_grade_array"}, sys.coal_grade_array);
  f(std::string_view {"coal_node_array"}, sys.coal_node_array);
  f(std::string_view {"coal_stockpile_array"}, sys.coal_stockpile_array);
  f(std::string_view {"coal_route_array"}, sys.coal_route_array);
  f(std::string_view {"coal_supply_array"}, sys.coal_supply_array);
  f(std::string_view {"coal_demand_array"}, sys.coal_demand_array);
  f(std::string_view {"coal_generator_link_array"},
    sys.coal_generator_link_array);
  f(std::string_view {"firewood_node_array"}, sys.firewood_node_array);
  f(std::string_view {"firewood_supply_array"}, sys.firewood_supply_array);
  f(std::string_view {"firewood_demand_array"}, sys.firewood_demand_array);
  f(std::string_view {"firewood_generator_link_array"},
    sys.firewood_generator_link_array);
  f(std::string_view {"lpg_node_array"}, sys.lpg_node_array);
  f(std::string_view {"lpg_supply_array"}, sys.lpg_supply_array);
  f(std::string_view {"lpg_demand_array"}, sys.lpg_demand_array);
  f(std::string_view {"kerosene_node_array"}, sys.kerosene_node_array);
  f(std::string_view {"kerosene_supply_array"}, sys.kerosene_supply_array);
  f(std::string_view {"kerosene_demand_array"}, sys.kerosene_demand_array);
  f(std::string_view {"thermal_demand_array"}, sys.thermal_demand_array);
  f(std::string_view {"carrier_converter_array"}, sys.carrier_converter_array);
  f(std::string_view {"commodity_node_array"}, sys.commodity_node_array);
  f(std::string_view {"commodity_storage_array"}, sys.commodity_storage_array);
  f(std::string_view {"commodity_demand_array"}, sys.commodity_demand_array);
  f(std::string_view {"carrier_process_array"}, sys.carrier_process_array);
  f(std::string_view {"operating_map_array"}, sys.operating_map_array);
  f(std::string_view {"allowance_pool_array"}, sys.allowance_pool_array);
  f(std::string_view {"lng_terminal_array"}, sys.lng_terminal_array);
  f(std::string_view {"gas_node_array"}, sys.gas_node_array);
  f(std::string_view {"gas_supply_array"}, sys.gas_supply_array);
  f(std::string_view {"gas_demand_array"}, sys.gas_demand_array);
  f(std::string_view {"gas_pipe_array"}, sys.gas_pipe_array);
  f(std::string_view {"gas_compressor_array"}, sys.gas_compressor_array);
  f(std::string_view {"gas_turbine_array"}, sys.gas_turbine_array);
  f(std::string_view {"reserve_zone_array"}, sys.reserve_zone_array);
  f(std::string_view {"reserve_provision_array"}, sys.reserve_provision_array);
  f(std::string_view {"reserve_market_array"}, sys.reserve_market_array);
  f(std::string_view {"fuel_array"}, sys.fuel_array);
  f(std::string_view {"emission_array"}, sys.emission_array);
  f(std::string_view {"emission_zone_array"}, sys.emission_zone_array);
  f(std::string_view {"emission_source_array"}, sys.emission_source_array);
  f(std::string_view {"commitment_array"}, sys.commitment_array);
  f(std::string_view {"simple_commitment_array"}, sys.simple_commitment_array);
  f(std::string_view {"line_commitment_array"}, sys.line_commitment_array);
  f(std::string_view {"contingency_array"}, sys.contingency_array);
  f(std::string_view {"flowgate_array"}, sys.flowgate_array);
  f(std::string_view {"fuel_group_array"}, sys.fuel_group_array);
  f(std::string_view {"inertia_zone_array"}, sys.inertia_zone_array);
  f(std::string_view {"inertia_provision_array"}, sys.inertia_provision_array);
  f(std::string_view {"reliability_zone_array"}, sys.reliability_zone_array);
  f(std::string_view {"junction_array"}, sys.junction_array);
  f(std::string_view {"waterway_array"}, sys.waterway_array);
  f(std::string_view {"flow_array"}, sys.flow_array);
  f(std::string_view {"reservoir_array"}, sys.reservoir_array);
  f(std::string_view {"reservoir_seepage_array"}, sys.reservoir_seepage_array);
  f(std::string_view {"reservoir_discharge_limit_array"},
    sys.reservoir_discharge_limit_array);
  f(std::string_view {"turbine_array"}, sys.turbine_array);
  f(std::string_view {"pump_array"}, sys.pump_array);
  f(std::string_view {"reservoir_production_factor_array"},
    sys.reservoir_production_factor_array);
  f(std::string_view {"flow_right_array"}, sys.flow_right_array);
  f(std::string_view {"volume_right_array"}, sys.volume_right_array);
  f(std::string_view {"operation_table_array"}, sys.operation_table_array);
  f(std::string_view {"user_param_array"}, sys.user_param_array);
  f(std::string_view {"user_set_array"}, sys.user_set_array);
  f(std::string_view {"user_table_array"}, sys.user_table_array);
  f(std::string_view {"decision_variable_array"}, sys.decision_variable_array);
  f(std::string_view {"future_cost_array"}, sys.future_cost_array);
  f(std::string_view {"plant_array"}, sys.plant_array);
  f(std::string_view {"user_constraint_array"}, sys.user_constraint_array);
  f(std::string_view {"user_model_array"}, sys.user_model_array);
}

/// The number of element arrays `for_each_system_array` visits.
inline constexpr std::size_t system_array_count = 98;

/// (uid, name) of an element; `unknown_uid` / empty when the class has
/// no plain `uid` / `name` member.
template<typename T>
[[nodiscard]] constexpr auto element_identity(const T& e) noexcept
    -> std::pair<Uid, std::string_view>
{
  Uid uid {unknown_uid};
  std::string_view name {};
  if constexpr (requires {
                  { e.uid } -> std::convertible_to<Uid>;
                })
  {
    uid = static_cast<Uid>(e.uid);
  }
  if constexpr (requires {
                  { e.name } -> std::convertible_to<std::string_view>;
                })
  {
    name = std::string_view {e.name};
  }
  return {uid, name};
}

/// Record @p file (its basename) as an origin of every element of @p sys
/// (call it on a System parsed from that one file, before merging it).
void record_element_origins(System& sys, std::string_view file);

/// The origin table of @p sys as records, one per element (an element
/// without origin has an empty file list).
[[nodiscard]] Array<ElementOriginRecord> element_origin_records(
    const System& sys);

/// Replace the origins of the elements named in @p records: the inverse of
/// `element_origin_records` on a System read back from one file.
void restore_element_origins(System& sys,
                             const Array<ElementOriginRecord>& records);

}  // namespace gtopt
