/**
 * @file      json_system.hpp
 * @brief     JSON serialization/deserialization for the System class
 * @date      Wed Mar 19 22:42:24 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides JSON data contract definitions for the System class,
 * enabling serialization and deserialization of system objects with all their
 * components including buses, generators, lines, etc.
 */

#pragma once

#include <gtopt/json/json_allowance_pool.hpp>
#include <gtopt/json/json_ammonia_node.hpp>
#include <gtopt/json/json_ammonia_storage.hpp>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_bus.hpp>
#include <gtopt/json/json_capacitor.hpp>
#include <gtopt/json/json_capacity_profile.hpp>
#include <gtopt/json/json_carrier_converter.hpp>
#include <gtopt/json/json_carrier_process.hpp>
#include <gtopt/json/json_coal_network.hpp>
#include <gtopt/json/json_commitment.hpp>
#include <gtopt/json/json_commodity_demand.hpp>
#include <gtopt/json/json_commodity_node.hpp>
#include <gtopt/json/json_commodity_storage.hpp>
#include <gtopt/json/json_contingency.hpp>
#include <gtopt/json/json_converter.hpp>
#include <gtopt/json/json_datacenter.hpp>
#include <gtopt/json/json_decision_variable.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_demand_profile.hpp>
#include <gtopt/json/json_diesel_network.hpp>
#include <gtopt/json/json_emission.hpp>
#include <gtopt/json/json_emission_source.hpp>
#include <gtopt/json/json_emission_zone.hpp>
#include <gtopt/json/json_flow.hpp>
#include <gtopt/json/json_flow_right.hpp>
#include <gtopt/json/json_flowgate.hpp>
#include <gtopt/json/json_fuel.hpp>
#include <gtopt/json/json_fuel_group.hpp>
#include <gtopt/json/json_fuel_oil_network.hpp>
#include <gtopt/json/json_future_cost.hpp>
#include <gtopt/json/json_gas_network.hpp>
#include <gtopt/json/json_generator.hpp>
#include <gtopt/json/json_generator_profile.hpp>
#include <gtopt/json/json_hydrogen_demand.hpp>
#include <gtopt/json/json_hydrogen_node.hpp>
#include <gtopt/json/json_hydrogen_storage.hpp>
#include <gtopt/json/json_inertia_provision.hpp>
#include <gtopt/json/json_inertia_zone.hpp>
#include <gtopt/json/json_junction.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_line_commitment.hpp>
#include <gtopt/json/json_lng_terminal.hpp>
#include <gtopt/json/json_operating_map.hpp>
#include <gtopt/json/json_operation_table.hpp>
#include <gtopt/json/json_plant.hpp>
#include <gtopt/json/json_pump.hpp>
#include <gtopt/json/json_reliability_zone.hpp>
#include <gtopt/json/json_reserve_market.hpp>
#include <gtopt/json/json_reserve_provision.hpp>
#include <gtopt/json/json_reserve_zone.hpp>
#include <gtopt/json/json_reservoir.hpp>
#include <gtopt/json/json_reservoir_discharge_limit.hpp>
#include <gtopt/json/json_reservoir_production_factor.hpp>
#include <gtopt/json/json_reservoir_seepage.hpp>
#include <gtopt/json/json_simple_commitment.hpp>
#include <gtopt/json/json_thermal_fuels.hpp>
#include <gtopt/json/json_thermal_node.hpp>
#include <gtopt/json/json_thermal_storage.hpp>
#include <gtopt/json/json_turbine.hpp>
#include <gtopt/json/json_user_constraint.hpp>
#include <gtopt/json/json_user_model.hpp>
#include <gtopt/json/json_user_param.hpp>
#include <gtopt/json/json_volume_right.hpp>
#include <gtopt/json/json_waterway.hpp>
#include <gtopt/system.hpp>

namespace daw::json
{

using gtopt::Contingency;
using gtopt::LineCommitment;
using gtopt::System;

template<>
struct json_data_contract<System>
{
  using type = json_member_list<
      json_string_null<"name", Name>,
      json_string_null<"version", Name>,
      json_array_null<"bus_array", Array<Bus>, Bus>,
      json_array_null<"demand_array", Array<Demand>, Demand>,
      json_array_null<"generator_array", Array<Generator>, Generator>,
      json_array_null<"line_array", Array<Line>, Line>,
      json_array_null<"generator_profile_array",
                      Array<GeneratorProfile>,
                      GeneratorProfile>,
      json_array_null<"demand_profile_array",
                      Array<DemandProfile>,
                      DemandProfile>,
      json_array_null<"capacity_profile_array",
                      Array<CapacityProfile>,
                      CapacityProfile>,
      json_array_null<"datacenter_array", Array<DataCenter>, DataCenter>,
      json_array_null<"battery_array", Array<Battery>, Battery>,
      json_array_null<"capacitor_array", Array<Capacitor>, Capacitor>,
      json_array_null<"converter_array", Array<Converter>, Converter>,
      json_array_null<"thermal_node_array", Array<ThermalNode>, ThermalNode>,
      json_array_null<"thermal_storage_array",
                      Array<ThermalStorage>,
                      ThermalStorage>,
      json_array_null<"hydrogen_node_array", Array<HydrogenNode>, HydrogenNode>,
      json_array_null<"hydrogen_storage_array",
                      Array<HydrogenStorage>,
                      HydrogenStorage>,
      json_array_null<"hydrogen_demand_array",
                      Array<HydrogenDemand>,
                      HydrogenDemand>,
      json_array_null<"ammonia_node_array", Array<AmmoniaNode>, AmmoniaNode>,
      json_array_null<"ammonia_storage_array",
                      Array<AmmoniaStorage>,
                      AmmoniaStorage>,
      json_array_null<"diesel_node_array", Array<DieselNode>, DieselNode>,
      json_array_null<"diesel_tank_array", Array<DieselTank>, DieselTank>,
      json_array_null<"diesel_route_array", Array<DieselRoute>, DieselRoute>,
      json_array_null<"diesel_supply_array", Array<DieselSupply>, DieselSupply>,
      json_array_null<"diesel_demand_array", Array<DieselDemand>, DieselDemand>,
      json_array_null<"diesel_generator_link_array",
                      Array<DieselGeneratorLink>,
                      DieselGeneratorLink>,
      json_array_null<"fuel_oil_node_array", Array<FuelOilNode>, FuelOilNode>,
      json_array_null<"fuel_oil_tank_array", Array<FuelOilTank>, FuelOilTank>,
      json_array_null<"fuel_oil_route_array",
                      Array<FuelOilRoute>,
                      FuelOilRoute>,
      json_array_null<"fuel_oil_supply_array",
                      Array<FuelOilSupply>,
                      FuelOilSupply>,
      json_array_null<"fuel_oil_demand_array",
                      Array<FuelOilDemand>,
                      FuelOilDemand>,
      json_array_null<"fuel_oil_generator_link_array",
                      Array<FuelOilGeneratorLink>,
                      FuelOilGeneratorLink>,
      json_array_null<"coal_grade_array", Array<CoalGrade>, CoalGrade>,
      json_array_null<"coal_node_array", Array<CoalNode>, CoalNode>,
      json_array_null<"coal_stockpile_array",
                      Array<CoalStockpile>,
                      CoalStockpile>,
      json_array_null<"coal_route_array", Array<CoalRoute>, CoalRoute>,
      json_array_null<"coal_supply_array", Array<CoalSupply>, CoalSupply>,
      json_array_null<"coal_demand_array", Array<CoalDemand>, CoalDemand>,
      json_array_null<"coal_generator_link_array",
                      Array<CoalGeneratorLink>,
                      CoalGeneratorLink>,
      json_array_null<"firewood_node_array", Array<FirewoodNode>, FirewoodNode>,
      json_array_null<"firewood_supply_array",
                      Array<FirewoodSupply>,
                      FirewoodSupply>,
      json_array_null<"firewood_demand_array",
                      Array<FirewoodDemand>,
                      FirewoodDemand>,
      json_array_null<"firewood_generator_link_array",
                      Array<FirewoodGeneratorLink>,
                      FirewoodGeneratorLink>,
      json_array_null<"lpg_node_array", Array<LpgNode>, LpgNode>,
      json_array_null<"lpg_supply_array", Array<LpgSupply>, LpgSupply>,
      json_array_null<"lpg_demand_array", Array<LpgDemand>, LpgDemand>,
      json_array_null<"kerosene_node_array", Array<KeroseneNode>, KeroseneNode>,
      json_array_null<"kerosene_supply_array",
                      Array<KeroseneSupply>,
                      KeroseneSupply>,
      json_array_null<"kerosene_demand_array",
                      Array<KeroseneDemand>,
                      KeroseneDemand>,
      json_array_null<"thermal_demand_array",
                      Array<ThermalDemand>,
                      ThermalDemand>,
      json_array_null<"carrier_converter_array",
                      Array<CarrierConverter>,
                      CarrierConverter>,
      json_array_null<"commodity_node_array",
                      Array<CommodityNode>,
                      CommodityNode>,
      json_array_null<"commodity_storage_array",
                      Array<CommodityStorage>,
                      CommodityStorage>,
      json_array_null<"commodity_demand_array",
                      Array<CommodityDemand>,
                      CommodityDemand>,
      json_array_null<"carrier_process_array",
                      Array<CarrierProcess>,
                      CarrierProcess>,
      json_array_null<"operating_map_array", Array<OperatingMap>, OperatingMap>,
      json_array_null<"allowance_pool_array",
                      Array<AllowancePool>,
                      AllowancePool>,
      json_array_null<"lng_terminal_array", Array<LngTerminal>, LngTerminal>,
      json_array_null<"gas_node_array", Array<GasNode>, GasNode>,
      json_array_null<"gas_supply_array", Array<GasSupply>, GasSupply>,
      json_array_null<"gas_demand_array", Array<GasDemand>, GasDemand>,
      json_array_null<"gas_pipe_array", Array<GasPipe>, GasPipe>,
      json_array_null<"gas_compressor_array",
                      Array<GasCompressor>,
                      GasCompressor>,
      json_array_null<"gas_turbine_array", Array<GasTurbine>, GasTurbine>,
      json_array_null<"reserve_zone_array", Array<ReserveZone>, ReserveZone>,
      json_array_null<"reserve_provision_array",
                      Array<ReserveProvision>,
                      ReserveProvision>,
      json_array_null<"reserve_market_array",
                      Array<ReserveMarket>,
                      ReserveMarket>,
      json_array_null<"fuel_array", Array<Fuel>, Fuel>,
      json_array_null<"emission_array", Array<Emission>, Emission>,
      json_array_null<"emission_zone_array", Array<EmissionZone>, EmissionZone>,
      json_array_null<"emission_source_array",
                      Array<EmissionSource>,
                      EmissionSource>,
      json_array_null<"commitment_array", Array<Commitment>, Commitment>,
      json_array_null<"simple_commitment_array",
                      Array<SimpleCommitment>,
                      SimpleCommitment>,
      json_array_null<"line_commitment_array",
                      Array<LineCommitment>,
                      LineCommitment>,
      json_array_null<"contingency_array", Array<Contingency>, Contingency>,
      json_array_null<"flowgate_array", Array<Flowgate>, Flowgate>,
      json_array_null<"fuel_group_array", Array<FuelGroup>, FuelGroup>,
      json_array_null<"inertia_zone_array", Array<InertiaZone>, InertiaZone>,
      json_array_null<"inertia_provision_array",
                      Array<InertiaProvision>,
                      InertiaProvision>,
      json_array_null<"reliability_zone_array",
                      Array<ReliabilityZone>,
                      ReliabilityZone>,
      json_array_null<"junction_array", Array<Junction>, Junction>,
      json_array_null<"waterway_array", Array<Waterway>, Waterway>,
      json_array_null<"flow_array", Array<Flow>, Flow>,
      json_array_null<"reservoir_array", Array<Reservoir>, Reservoir>,
      json_array_null<"reservoir_seepage_array",
                      Array<ReservoirSeepage>,
                      ReservoirSeepage>,
      json_array_null<"reservoir_discharge_limit_array",
                      Array<ReservoirDischargeLimit>,
                      ReservoirDischargeLimit>,
      json_array_null<"turbine_array", Array<Turbine>, Turbine>,
      json_array_null<"pump_array", Array<Pump>, Pump>,
      json_array_null<"reservoir_production_factor_array",
                      Array<ReservoirProductionFactor>,
                      ReservoirProductionFactor>,
      json_array_null<"flow_right_array", Array<FlowRight>, FlowRight>,
      json_array_null<"volume_right_array", Array<VolumeRight>, VolumeRight>,
      json_array_null<"operation_table_array",
                      Array<OperationTable>,
                      OperationTable>,
      json_array_null<"user_param_array", Array<UserParam>, UserParam>,
      json_array_null<"user_set_array", Array<UserSet>, UserSet>,
      json_array_null<"user_table_array", Array<UserTable>, UserTable>,
      json_array_null<"decision_variable_array",
                      Array<DecisionVariable>,
                      DecisionVariable>,
      json_array_null<"future_cost_array", Array<FutureCost>, FutureCost>,
      json_array_null<"plant_array", Array<Plant>, Plant>,
      json_array_null<"user_constraint_array",
                      Array<UserConstraint>,
                      UserConstraint>,
      json_array_null<"user_model_array", Array<UserModel>, UserModel>,
      json_string_null<"user_constraint_file", OptName>,
      json_array_null<"user_constraint_files", std::vector<Name>, std::string>,
      json_array_null<"system_files", std::vector<Name>, std::string>>;

  [[nodiscard]] constexpr static auto to_json_data(System const& system)
  {
    return std::forward_as_tuple(system.name,
                                 system.version,
                                 system.bus_array,
                                 system.demand_array,
                                 system.generator_array,
                                 system.line_array,
                                 system.generator_profile_array,
                                 system.demand_profile_array,
                                 system.capacity_profile_array,
                                 system.datacenter_array,
                                 system.battery_array,
                                 system.capacitor_array,
                                 system.converter_array,
                                 system.thermal_node_array,
                                 system.thermal_storage_array,
                                 system.hydrogen_node_array,
                                 system.hydrogen_storage_array,
                                 system.hydrogen_demand_array,
                                 system.ammonia_node_array,
                                 system.ammonia_storage_array,
                                 system.diesel_node_array,
                                 system.diesel_tank_array,
                                 system.diesel_route_array,
                                 system.diesel_supply_array,
                                 system.diesel_demand_array,
                                 system.diesel_generator_link_array,
                                 system.fuel_oil_node_array,
                                 system.fuel_oil_tank_array,
                                 system.fuel_oil_route_array,
                                 system.fuel_oil_supply_array,
                                 system.fuel_oil_demand_array,
                                 system.fuel_oil_generator_link_array,
                                 system.coal_grade_array,
                                 system.coal_node_array,
                                 system.coal_stockpile_array,
                                 system.coal_route_array,
                                 system.coal_supply_array,
                                 system.coal_demand_array,
                                 system.coal_generator_link_array,
                                 system.firewood_node_array,
                                 system.firewood_supply_array,
                                 system.firewood_demand_array,
                                 system.firewood_generator_link_array,
                                 system.lpg_node_array,
                                 system.lpg_supply_array,
                                 system.lpg_demand_array,
                                 system.kerosene_node_array,
                                 system.kerosene_supply_array,
                                 system.kerosene_demand_array,
                                 system.thermal_demand_array,
                                 system.carrier_converter_array,
                                 system.commodity_node_array,
                                 system.commodity_storage_array,
                                 system.commodity_demand_array,
                                 system.carrier_process_array,
                                 system.operating_map_array,
                                 system.allowance_pool_array,
                                 system.lng_terminal_array,
                                 system.gas_node_array,
                                 system.gas_supply_array,
                                 system.gas_demand_array,
                                 system.gas_pipe_array,
                                 system.gas_compressor_array,
                                 system.gas_turbine_array,
                                 system.reserve_zone_array,
                                 system.reserve_provision_array,
                                 system.reserve_market_array,
                                 system.fuel_array,
                                 system.emission_array,
                                 system.emission_zone_array,
                                 system.emission_source_array,
                                 system.commitment_array,
                                 system.simple_commitment_array,
                                 system.line_commitment_array,
                                 system.contingency_array,
                                 system.flowgate_array,
                                 system.fuel_group_array,
                                 system.inertia_zone_array,
                                 system.inertia_provision_array,
                                 system.reliability_zone_array,
                                 system.junction_array,
                                 system.waterway_array,
                                 system.flow_array,
                                 system.reservoir_array,
                                 system.reservoir_seepage_array,
                                 system.reservoir_discharge_limit_array,
                                 system.turbine_array,
                                 system.pump_array,
                                 system.reservoir_production_factor_array,
                                 system.flow_right_array,
                                 system.volume_right_array,
                                 system.operation_table_array,
                                 system.user_param_array,
                                 system.user_set_array,
                                 system.user_table_array,
                                 system.decision_variable_array,
                                 system.future_cost_array,
                                 system.plant_array,
                                 system.user_constraint_array,
                                 system.user_model_array,
                                 system.user_constraint_file,
                                 system.user_constraint_files,
                                 system.system_files);
  }
};
}  // namespace daw::json
