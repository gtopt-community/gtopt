/**
 * @file      json_reserve_market.hpp
 * @brief     JSON serialization for the ReserveMarket offer book
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The contract deliberately has NO engine members (`priority_rhs`,
 * `clearing_rule`, `delta_*`): the strict parser rejects an offer book
 * that carries them (they are `options.reserve_market_options`).
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/reserve_market.hpp>

namespace daw::json
{
using gtopt::ReserveMarket;
using gtopt::ReserveMarketBlock;
using gtopt::ReserveMarketCapacity;
using gtopt::ReserveMarketConfiguration;
using gtopt::ReserveMarketOffer;
using gtopt::ReserveMarketParticipant;
using gtopt::ReserveMarketPivotal;
using gtopt::ReserveMarketService;
using gtopt::ReserveMarketTheta;

template<>
struct json_data_contract<ReserveMarketBlock>
{
  using type = json_member_list<json_string<"name", Name>,
                                json_number<"start_hour", Real>,
                                json_number<"end_hour", Real>>;

  constexpr static auto to_json_data(ReserveMarketBlock const& b)
  {
    return std::forward_as_tuple(b.name, b.start_hour, b.end_hour);
  }
};

template<>
struct json_data_contract<ReserveMarketService>
{
  using type = json_member_list<json_string<"name", Name>,
                                json_variant<"reserve_zone", SingleId>,
                                json_string<"direction", Name>,
                                json_number_null<"gamma", OptReal>,
                                json_number_null<"min_mw", OptReal>,
                                json_string_null<"market_id", OptName>>;

  constexpr static auto to_json_data(ReserveMarketService const& s)
  {
    return std::forward_as_tuple(
        s.name, s.reserve_zone, s.direction, s.gamma, s.min_mw, s.market_id);
  }
};

template<>
struct json_data_contract<ReserveMarketParticipant>
{
  using type =
      json_member_list<json_string<"name", Name>, json_string<"group", Name>>;

  constexpr static auto to_json_data(ReserveMarketParticipant const& p)
  {
    return std::forward_as_tuple(p.name, p.group);
  }
};

template<>
struct json_data_contract<ReserveMarketConfiguration>
{
  using type = json_member_list<
      json_string<"name", Name>,
      json_string<"participant", Name>,
      json_variant<"generator", SingleId>,
      json_variant_null<"reserve_provision", OptSingleId, jvtl_SingleId>,
      json_string<"technology", Name>,
      json_string_null<"status", OptName>,
      json_number_null<"nominal_capacity", OptReal>,
      json_string_null<"market_id", OptName>>;

  constexpr static auto to_json_data(ReserveMarketConfiguration const& c)
  {
    return std::forward_as_tuple(c.name,
                                 c.participant,
                                 c.generator,
                                 c.reserve_provision,
                                 c.technology,
                                 c.status,
                                 c.nominal_capacity,
                                 c.market_id);
  }
};

template<>
struct json_data_contract<ReserveMarketCapacity>
{
  using type = json_member_list<json_string<"configuration", Name>,
                                json_string<"service", Name>,
                                json_bool_null<"enabled", OptBool>,
                                json_number<"max_mw", Real>,
                                json_number_null<"limitation", OptReal>,
                                json_number_null<"available", OptReal>,
                                json_number_null<"day", OptInt>>;

  constexpr static auto to_json_data(ReserveMarketCapacity const& c)
  {
    return std::forward_as_tuple(c.configuration,
                                 c.service,
                                 c.enabled,
                                 c.max_mw,
                                 c.limitation,
                                 c.available,
                                 c.day);
  }
};

template<>
struct json_data_contract<ReserveMarketTheta>
{
  using type = json_member_list<json_string<"technology", Name>,
                                json_string<"service", Name>,
                                json_number<"theta", Real>>;

  constexpr static auto to_json_data(ReserveMarketTheta const& t)
  {
    return std::forward_as_tuple(t.technology, t.service, t.theta);
  }
};

template<>
struct json_data_contract<ReserveMarketOffer>
{
  using type = json_member_list<json_string<"configuration", Name>,
                                json_string<"service", Name>,
                                json_string<"block", Name>,
                                json_number<"price", Real>,
                                json_number_null<"day", OptInt>,
                                json_number_null<"mw", OptReal>>;

  constexpr static auto to_json_data(ReserveMarketOffer const& o)
  {
    return std::forward_as_tuple(
        o.configuration, o.service, o.block, o.price, o.day, o.mw);
  }
};

template<>
struct json_data_contract<ReserveMarketPivotal>
{
  using type = json_member_list<json_string<"service", Name>,
                                json_string<"block", Name>,
                                json_string<"group", Name>,
                                json_number_null<"day", OptInt>>;

  constexpr static auto to_json_data(ReserveMarketPivotal const& p)
  {
    return std::forward_as_tuple(p.service, p.block, p.group, p.day);
  }
};

template<>
struct json_data_contract<ReserveMarket>
{
  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>,
                       json_string_null<"description", OptName>,
                       json_string_null<"rules", OptName>,
                       json_string_null<"auction_day", OptName>,
                       json_string_null<"bases_version", OptName>,
                       json_array_null<"resolution_ids",
                                       gtopt::Array<Name>,
                                       json_string_no_name<Name>>,
                       json_number_null<"start_hour", OptReal>,
                       json_array_null<"block_array",
                                       gtopt::Array<ReserveMarketBlock>,
                                       ReserveMarketBlock>,
                       json_array_null<"service_array",
                                       gtopt::Array<ReserveMarketService>,
                                       ReserveMarketService>,
                       json_array_null<"participant_array",
                                       gtopt::Array<ReserveMarketParticipant>,
                                       ReserveMarketParticipant>,
                       json_array_null<"configuration_array",
                                       gtopt::Array<ReserveMarketConfiguration>,
                                       ReserveMarketConfiguration>,
                       json_array_null<"capacity_array",
                                       gtopt::Array<ReserveMarketCapacity>,
                                       ReserveMarketCapacity>,
                       json_array_null<"theta_array",
                                       gtopt::Array<ReserveMarketTheta>,
                                       ReserveMarketTheta>,
                       json_array_null<"offer_array",
                                       gtopt::Array<ReserveMarketOffer>,
                                       ReserveMarketOffer>,
                       json_array_null<"pivotal_array",
                                       gtopt::Array<ReserveMarketPivotal>,
                                       ReserveMarketPivotal>,
                       json_string_null<"participant_table", OptName>,
                       json_string_null<"configuration_table", OptName>,
                       json_string_null<"capacity_table", OptName>,
                       json_string_null<"theta_table", OptName>,
                       json_string_null<"offer_table", OptName>,
                       json_string_null<"pivotal_table", OptName>,
                       json_string_null<"raw_offer_table", OptName>>;

  constexpr static auto to_json_data(ReserveMarket const& m)
  {
    return std::forward_as_tuple(m.uid,
                                 m.name,
                                 m.active,
                                 m.type,
                                 m.description,
                                 m.rules,
                                 m.auction_day,
                                 m.bases_version,
                                 m.resolution_ids,
                                 m.start_hour,
                                 m.block_array,
                                 m.service_array,
                                 m.participant_array,
                                 m.configuration_array,
                                 m.capacity_array,
                                 m.theta_array,
                                 m.offer_array,
                                 m.pivotal_array,
                                 m.participant_table,
                                 m.configuration_table,
                                 m.capacity_table,
                                 m.theta_table,
                                 m.offer_table,
                                 m.pivotal_table,
                                 m.raw_offer_table);
  }
};

}  // namespace daw::json
