/**
 * @file      json_coal_network.hpp
 * @brief     JSON serialisation for the coal-carrier elements
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``CoalGrade``, ``CoalNode``, ``CoalStockpile``, ``CoalRoute``,
 * ``CoalSupply``, ``CoalDemand`` and ``CoalGeneratorLink``
 * (``coal_*_array`` in ``system``).
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/coal_demand.hpp>
#include <gtopt/coal_generator_link.hpp>
#include <gtopt/coal_grade.hpp>
#include <gtopt/coal_node.hpp>
#include <gtopt/coal_route.hpp>
#include <gtopt/coal_stockpile.hpp>
#include <gtopt/coal_supply.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_cargo_arrival.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_fuel.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::CoalBlendShare;
using gtopt::CoalDemand;
using gtopt::CoalGeneratorLink;
using gtopt::CoalGrade;
using gtopt::CoalNode;
using gtopt::CoalRoute;
using gtopt::CoalStockpile;
using gtopt::CoalSupply;

template<>
struct json_data_contract<CoalGrade>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>,
                       json_number_null<"heating_value", OptReal>,
                       json_number_null<"sulfur", OptReal>,
                       json_array_null<"emission_factors",
                                       gtopt::Array<gtopt::FuelEmissionFactor>,
                                       gtopt::FuelEmissionFactor>>;

  [[nodiscard]] constexpr static auto to_json_data(CoalGrade const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.heating_value,
                                 o.sulfur,
                                 o.emission_factors);
  }
};

template<>
struct json_data_contract<CoalNode>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_variant_null<"grade", OptSingleId, jvtl_SingleId>>;

  [[nodiscard]] constexpr static auto to_json_data(CoalNode const& o) noexcept
  {
    return std::forward_as_tuple(o.uid, o.name, o.active, o.grade);
  }
};

template<>
struct json_data_contract<CoalStockpile>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant_null<"coal_node", OptSingleId, jvtl_SingleId>,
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
      CoalStockpile const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.coal_node,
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
struct json_data_contract<CoalRoute>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"coal_node_a", SingleId>,
      json_variant<"coal_node_b", SingleId>,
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

  [[nodiscard]] constexpr static auto to_json_data(CoalRoute const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.coal_node_a,
                                 o.coal_node_b,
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
struct json_data_contract<CoalSupply>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"coal_node", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"volume", OptReal>,
      json_array_null<"arrivals", Array<CargoArrival>, CargoArrival>>;

  [[nodiscard]] constexpr static auto to_json_data(CoalSupply const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.coal_node,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.volume,
                                 o.arrivals);
  }
};

template<>
struct json_data_contract<CoalDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"coal_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>>;

  [[nodiscard]] constexpr static auto to_json_data(CoalDemand const& o) noexcept
  {
    return std::forward_as_tuple(
        o.uid, o.name, o.active, o.type, o.coal_node, o.load, o.fail_cost);
  }
};

template<>
struct json_data_contract<CoalBlendShare>
{
  using type = json_member_list<json_variant<"coal_node", SingleId>,
                                json_number_null<"min_share", OptReal>,
                                json_number_null<"max_share", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(
      CoalBlendShare const& o) noexcept
  {
    return std::forward_as_tuple(o.coal_node, o.min_share, o.max_share);
  }
};

template<>
struct json_data_contract<CoalGeneratorLink>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"generator", SingleId>,
      json_variant_null<"coal_node", OptSingleId, jvtl_SingleId>,
      json_array_null<"blend", Array<CoalBlendShare>, CoalBlendShare>,
      json_number_null<"heat_rate", OptReal>,
      json_number_null<"max_sulfur", OptReal>,
      json_number_null<"min_heating_value", OptReal>,
      json_variant_null<"fuel", OptSingleId, jvtl_SingleId>>;

  [[nodiscard]] constexpr static auto to_json_data(
      CoalGeneratorLink const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.generator,
                                 o.coal_node,
                                 o.blend,
                                 o.heat_rate,
                                 o.max_sulfur,
                                 o.min_heating_value,
                                 o.fuel);
  }
};

}  // namespace daw::json
