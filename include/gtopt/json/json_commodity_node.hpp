/**
 * @file      json_commodity_node.hpp
 * @brief     JSON serialisation for ``CommodityNode`` objects
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/commodity_node.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>

namespace daw::json
{
using gtopt::CommodityNode;

/// Builds the node from its JSON members (the carrier tag is fixed).
struct CommodityNodeConstructor
{
  [[nodiscard]] CommodityNode operator()(Uid uid,
                                         Name name,
                                         OptActive active,
                                         OptName type) const
  {
    CommodityNode n;
    n.uid = uid;
    n.name = std::move(name);
    n.active = std::move(active);
    n.type = std::move(type);
    return n;
  }
};

template<>
struct json_data_contract<CommodityNode>
{
  using constructor_t = CommodityNodeConstructor;

  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"type", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(
      CommodityNode const& n) noexcept
  {
    return std::forward_as_tuple(n.uid, n.name, n.active, n.type);
  }
};
}  // namespace daw::json
