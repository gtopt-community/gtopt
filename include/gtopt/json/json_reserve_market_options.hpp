/**
 * @file      json_reserve_market_options.hpp
 * @brief     JSON serialization for ReserveMarketOptions
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/reserve_market_options.hpp>

namespace daw::json
{
using gtopt::ReserveMarketDelta;
using gtopt::ReserveMarketOptions;

template<>
struct json_data_contract<ReserveMarketDelta>
{
  using type = json_member_list<json_string_null<"market", OptName>,
                                json_string<"service", Name>,
                                json_string<"block", Name>,
                                json_number<"delta", Real>>;

  constexpr static auto to_json_data(ReserveMarketDelta const& d)
  {
    return std::forward_as_tuple(d.market, d.service, d.block, d.delta);
  }
};

template<>
struct json_data_contract<ReserveMarketOptions>
{
  using type =
      json_member_list<json_string_null<"clearing_rule", OptName>,
                       json_string_null<"priority_rhs", OptName>,
                       json_number_null<"epsilon", OptReal>,
                       json_string_null<"bid_cost", OptName>,
                       json_bool_null<"semicontinuous", OptBool>,
                       json_bool_null<"settlement", OptBool>,
                       json_number_null<"settlement_nonbidder_cost", OptReal>,
                       json_number_null<"cap_margin", OptReal>,
                       json_array_null<"delta_array",
                                       gtopt::Array<ReserveMarketDelta>,
                                       ReserveMarketDelta>,
                       json_bool_null<"offer_time_scope", OptBool>,
                       json_string_null<"offer_quantity_source", OptName>,
                       json_string_null<"delta_table", OptName>,
                       json_string_null<"raw_bands", OptName>,
                       json_string_null<"raw_zero_price", OptName>,
                       json_string_null<"raw_invalid_rows", OptName>,
                       json_number_null<"raw_hour_base", OptInt>,
                       json_bool_null<"publish_requirement_dual", OptBool>>;

  constexpr static auto to_json_data(ReserveMarketOptions const& opt)
  {
    return std::forward_as_tuple(opt.clearing_rule,
                                 opt.priority_rhs,
                                 opt.epsilon,
                                 opt.bid_cost,
                                 opt.semicontinuous,
                                 opt.settlement,
                                 opt.settlement_nonbidder_cost,
                                 opt.cap_margin,
                                 opt.delta_array,
                                 opt.offer_time_scope,
                                 opt.offer_quantity_source,
                                 opt.delta_table,
                                 opt.raw_bands,
                                 opt.raw_zero_price,
                                 opt.raw_invalid_rows,
                                 opt.raw_hour_base,
                                 opt.publish_requirement_dual);
  }
};

}  // namespace daw::json
