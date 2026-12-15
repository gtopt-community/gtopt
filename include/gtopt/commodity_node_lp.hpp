/**
 * @file      commodity_node_lp.hpp
 * @brief     LP wrapper of CommodityNode (generic commodity balance)
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One balance row per (scenario, stage, block) — the shared
 * ``CarrierNodeLP`` template of the thermal / hydrogen / ammonia nodes.
 * Sign convention: +1 × injection, −1 × withdrawal.
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/commodity_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class CommodityNodeLP : public CarrierNodeLP<CommodityNode>
{
public:
  using CarrierNodeLP<CommodityNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& commodity_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using CommodityNodeLPId = ObjectId<class CommodityNodeLP>;
using CommodityNodeLPSId = ObjectSingleId<class CommodityNodeLP>;

}  // namespace gtopt
