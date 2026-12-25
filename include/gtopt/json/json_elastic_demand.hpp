/**
 * @file      json_elastic_demand.hpp
 * @brief     JSON contract of ``ElasticDemand`` (stepwise demand curve)
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/json/json_basic_types.hpp>

namespace daw::json
{

template<>
struct json_data_contract<gtopt::ElasticDemand>
{
  using type =
      json_member_list<json_number_null<"reference_price", gtopt::OptReal>,
                       json_number_null<"elasticity", gtopt::OptReal>,
                       json_number_null<"elasticity_up", gtopt::OptReal>,
                       json_number_null<"steps", gtopt::OptInt>,
                       json_number_null<"steps_up", gtopt::OptInt>,
                       json_number_null<"max_down", gtopt::OptReal>,
                       json_number_null<"max_up", gtopt::OptReal>,
                       json_array_null<"down_shares",
                                       gtopt::Array<gtopt::Real>,
                                       json_number_no_name<gtopt::Real>>,
                       json_array_null<"down_prices",
                                       gtopt::Array<gtopt::Real>,
                                       json_number_no_name<gtopt::Real>>,
                       json_array_null<"up_shares",
                                       gtopt::Array<gtopt::Real>,
                                       json_number_no_name<gtopt::Real>>,
                       json_array_null<"up_prices",
                                       gtopt::Array<gtopt::Real>,
                                       json_number_no_name<gtopt::Real>>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::ElasticDemand const& o) noexcept
  {
    return std::forward_as_tuple(o.reference_price,
                                 o.elasticity,
                                 o.elasticity_up,
                                 o.steps,
                                 o.steps_up,
                                 o.max_down,
                                 o.max_up,
                                 o.down_shares,
                                 o.down_prices,
                                 o.up_shares,
                                 o.up_prices);
  }
};

}  // namespace daw::json
