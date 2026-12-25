/**
 * @file      json_thermal_fuels.hpp
 * @brief     JSON contracts of the thermal-use fuel carriers (firewood,
 *            LPG, kerosene), the useful-heat demand and the elastic
 *            demand curve
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/firewood_demand.hpp>
#include <gtopt/firewood_generator_link.hpp>
#include <gtopt/firewood_node.hpp>
#include <gtopt/firewood_supply.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_elastic_demand.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/kerosene_demand.hpp>
#include <gtopt/kerosene_node.hpp>
#include <gtopt/kerosene_supply.hpp>
#include <gtopt/lpg_demand.hpp>
#include <gtopt/lpg_node.hpp>
#include <gtopt/lpg_supply.hpp>
#include <gtopt/thermal_demand.hpp>

namespace daw::json
{

using gtopt::FirewoodDemand;
using gtopt::FirewoodGeneratorLink;
using gtopt::FirewoodNode;
using gtopt::FirewoodSupply;
using gtopt::KeroseneDemand;
using gtopt::KeroseneNode;
using gtopt::KeroseneSupply;
using gtopt::LpgDemand;
using gtopt::LpgNode;
using gtopt::LpgSupply;
using gtopt::ThermalDemand;

template<>
struct json_data_contract<gtopt::FirewoodNode>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::FirewoodNode const& o) noexcept
  {
    return std::forward_as_tuple(o.uid, o.name, o.active);
  }
};

template<>
struct json_data_contract<gtopt::FirewoodSupply>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"firewood_node", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"volume", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::FirewoodSupply const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.firewood_node,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.volume);
  }
};

template<>
struct json_data_contract<gtopt::LpgNode>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::LpgNode const& o) noexcept
  {
    return std::forward_as_tuple(o.uid, o.name, o.active);
  }
};

template<>
struct json_data_contract<gtopt::LpgSupply>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"lpg_node", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"volume", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::LpgSupply const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.lpg_node,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.volume);
  }
};

template<>
struct json_data_contract<gtopt::KeroseneNode>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::KeroseneNode const& o) noexcept
  {
    return std::forward_as_tuple(o.uid, o.name, o.active);
  }
};

template<>
struct json_data_contract<gtopt::KeroseneSupply>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"kerosene_node", SingleId>,
      json_variant_null<"fmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_number_null<"volume", OptReal>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::KeroseneSupply const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.kerosene_node,
                                 o.fmin,
                                 o.fmax,
                                 o.cost,
                                 o.volume);
  }
};

template<>
struct json_data_contract<gtopt::FirewoodDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"firewood_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_class_null<"elastic", gtopt::OptElasticDemand>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::FirewoodDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.firewood_node,
                                 o.load,
                                 o.fail_cost,
                                 o.elastic);
  }
};

template<>
struct json_data_contract<gtopt::LpgDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"lpg_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_class_null<"elastic", gtopt::OptElasticDemand>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::LpgDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.lpg_node,
                                 o.load,
                                 o.fail_cost,
                                 o.elastic);
  }
};

template<>
struct json_data_contract<gtopt::KeroseneDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"kerosene_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_class_null<"elastic", gtopt::OptElasticDemand>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::KeroseneDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.kerosene_node,
                                 o.load,
                                 o.fail_cost,
                                 o.elastic);
  }
};

template<>
struct json_data_contract<gtopt::ThermalDemand>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_variant<"thermal_node", SingleId>,
      json_variant_null<"load", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"fail_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_class_null<"elastic", gtopt::OptElasticDemand>,
      json_string_null<"sector", OptName>,
      json_string_null<"end_use", OptName>,
      json_string_null<"region", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::ThermalDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.thermal_node,
                                 o.load,
                                 o.fail_cost,
                                 o.elastic,
                                 o.sector,
                                 o.end_use,
                                 o.region);
  }
};

template<>
struct json_data_contract<gtopt::FirewoodGeneratorLink>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>,
                       json_variant<"generator", SingleId>,
                       json_variant<"firewood_node", SingleId>,
                       json_number_null<"heat_rate", OptReal>,
                       json_variant_null<"fuel", OptSingleId, jvtl_SingleId>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::FirewoodGeneratorLink const& o) noexcept
  {
    return std::forward_as_tuple(o.uid,
                                 o.name,
                                 o.active,
                                 o.type,
                                 o.generator,
                                 o.firewood_node,
                                 o.heat_rate,
                                 o.fuel);
  }
};

}  // namespace daw::json
