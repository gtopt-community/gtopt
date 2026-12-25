/**
 * @file      json_fuel_oil_network.hpp
 * @brief     JSON serialisation for the fuel-oil-carrier elements
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``FuelOilNode``, ``FuelOilTank``, ``FuelOilRoute``, ``FuelOilSupply``,
 * ``FuelOilDemand`` and ``FuelOilGeneratorLink`` (``fuel_oil_*_array``
 * in ``system``).
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/fuel_oil_demand.hpp>
#include <gtopt/fuel_oil_generator_link.hpp>
#include <gtopt/fuel_oil_node.hpp>
#include <gtopt/fuel_oil_route.hpp>
#include <gtopt/fuel_oil_supply.hpp>
#include <gtopt/fuel_oil_tank.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_cargo_arrival.hpp>
#include <gtopt/json/json_elastic_demand.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::FuelOilDemand;
using gtopt::FuelOilGeneratorLink;
using gtopt::FuelOilNode;
using gtopt::FuelOilRoute;
using gtopt::FuelOilSupply;
using gtopt::FuelOilTank;

template<>
struct json_data_contract<FuelOilNode>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>>;

  [[nodiscard]] constexpr static auto to_json_data(
      FuelOilNode const& o) noexcept
  {
    return std::forward_as_tuple(o.uid, o.name, o.active);
  }
};

template<>
struct json_data_contract<FuelOilTank>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant_null<"fuel_oil_node", OptSingleId, jvtl_SingleId>,
      json_variant_null<"input_efficiency",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"output_efficiency",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"annual_standing_loss",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"emin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"emax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"ecost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"eini", OptReal>,
      json_number_null<"efin", OptReal>,
      json_number_null<"efin_cost", OptReal>,
      json_string_null<"efin_mode", OptName>,
      json_variant_null<"soft_emin",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"soft_emin_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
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
      json_bool_null<"use_state_variable", OptBool>,
      json_bool_null<"daily_cycle", OptBool>,
      json_number_null<"energy_equivalent_factor", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(
      FuelOilTank const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.fuel_oil_node,
                                 o.input_efficiency,
                                 o.output_efficiency,
                                 o.annual_standing_loss,
                                 o.emin,
                                 o.emax,
                                 o.ecost,
                                 o.eini,
                                 o.efin,
                                 o.efin_cost,
                                 o.efin_mode,
                                 o.soft_emin,
                                 o.soft_emin_cost,
                                 o.capacity,
                                 o.expcap,
                                 o.expmod,
                                 o.capmax,
                                 o.annual_capcost,
                                 o.annual_derating,
                                 o.integer_expmod,
                                 o.use_state_variable,
                                 o.daily_cycle,
                                 o.energy_equivalent_factor);
  }
};

template<>
struct json_data_contract<FuelOilRoute>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"fuel_oil_node_a", SingleId>,
      json_variant<"fuel_oil_node_b", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"efficiency",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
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
      json_bool_null<"integer_expmod", OptBool>>;

  [[nodiscard]] constexpr static auto to_json_data(
      FuelOilRoute const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.fuel_oil_node_a,
                                 o.fuel_oil_node_b,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.efficiency,
                                 o.capacity,
                                 o.expcap,
                                 o.expmod,
                                 o.capmax,
                                 o.annual_capcost,
                                 o.annual_derating,
                                 o.integer_expmod);
  }
};

template<>
struct json_data_contract<FuelOilSupply>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"fuel_oil_node", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"volume", OptReal>,
      json_array_null<"arrivals", Array<CargoArrival>, CargoArrival>>;

  [[nodiscard]] constexpr static auto to_json_data(
      FuelOilSupply const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.fuel_oil_node,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.volume,
                                 o.arrivals);
  }
};

template<>
struct json_data_contract<FuelOilDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"fuel_oil_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_class_null<"elastic", gtopt::OptElasticDemand>>;

  [[nodiscard]] constexpr static auto to_json_data(
      FuelOilDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.fuel_oil_node,
                                 o.load,
                                 o.fail_cost,
                                 o.elastic);
  }
};

template<>
struct json_data_contract<FuelOilGeneratorLink>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>,
                       json_variant<"generator", SingleId>,
                       json_variant<"fuel_oil_node", SingleId>,
                       json_number_null<"heat_rate", OptReal>,
                       json_variant_null<"fuel", OptSingleId, jvtl_SingleId>>;

  [[nodiscard]] constexpr static auto to_json_data(
      FuelOilGeneratorLink const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.generator,
                                 o.fuel_oil_node,
                                 o.heat_rate,
                                 o.fuel);
  }
};

}  // namespace daw::json
