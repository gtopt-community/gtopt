/**
 * @file      json_diesel_network.hpp
 * @brief     JSON serialisation for the diesel-carrier elements
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``DieselNode``, ``DieselTank``, ``DieselRoute``, ``DieselSupply``,
 * ``DieselDemand`` and ``DieselGeneratorLink`` (``diesel_*_array`` in
 * ``system``).
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/diesel_demand.hpp>
#include <gtopt/diesel_generator_link.hpp>
#include <gtopt/diesel_node.hpp>
#include <gtopt/diesel_route.hpp>
#include <gtopt/diesel_supply.hpp>
#include <gtopt/diesel_tank.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_cargo_arrival.hpp>
#include <gtopt/json/json_elastic_demand.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::DieselDemand;
using gtopt::DieselGeneratorLink;
using gtopt::DieselNode;
using gtopt::DieselRoute;
using gtopt::DieselSupply;
using gtopt::DieselTank;

template<>
struct json_data_contract<DieselNode>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>>;

  [[nodiscard]] constexpr static auto to_json_data(DieselNode const& o) noexcept
  {
    return std::forward_as_tuple(o.uid, o.name, o.active);
  }
};

template<>
struct json_data_contract<DieselTank>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant_null<"diesel_node", OptSingleId, jvtl_SingleId>,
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

  [[nodiscard]] constexpr static auto to_json_data(DieselTank const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.diesel_node,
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
struct json_data_contract<DieselRoute>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"diesel_node_a", SingleId>,
      json_variant<"diesel_node_b", SingleId>,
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
      DieselRoute const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.diesel_node_a,
                                 o.diesel_node_b,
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
struct json_data_contract<DieselSupply>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"diesel_node", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"volume", OptReal>,
      json_array_null<"arrivals", Array<CargoArrival>, CargoArrival>>;

  [[nodiscard]] constexpr static auto to_json_data(
      DieselSupply const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.diesel_node,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.volume,
                                 o.arrivals);
  }
};

template<>
struct json_data_contract<DieselDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"diesel_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_class_null<"elastic", gtopt::OptElasticDemand>>;

  [[nodiscard]] constexpr static auto to_json_data(
      DieselDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.diesel_node,
                                 o.load,
                                 o.fail_cost,
                                 o.elastic);
  }
};

template<>
struct json_data_contract<DieselGeneratorLink>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>,
                       json_variant<"generator", SingleId>,
                       json_variant<"diesel_node", SingleId>,
                       json_number_null<"heat_rate", OptReal>,
                       json_variant_null<"fuel", OptSingleId, jvtl_SingleId>>;

  [[nodiscard]] constexpr static auto to_json_data(
      DieselGeneratorLink const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.generator,
                                 o.diesel_node,
                                 o.heat_rate,
                                 o.fuel);
  }
};

}  // namespace daw::json
