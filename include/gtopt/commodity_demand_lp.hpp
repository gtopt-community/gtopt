/**
 * @file      commodity_demand_lp.hpp
 * @brief     LP wrapper for ``CommodityDemand``
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The shared ``CarrierDemandLP`` template (see ``carrier_demand_lp.hpp``)
 * on a ``CommodityNode``.
 */

#pragma once

#include <gtopt/carrier_demand_lp.hpp>
#include <gtopt/commodity_demand.hpp>

namespace gtopt
{

class CommodityNodeLP;

class CommodityDemandLP
    : public CarrierDemandLP<CommodityDemand,
                             CommodityNodeLP,
                             &CommodityDemand::commodity_node>
{
public:
  using CarrierBase = CarrierDemandLP<CommodityDemand,
                                      CommodityNodeLP,
                                      &CommodityDemand::commodity_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& commodity_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

using CommodityDemandLPId = ObjectId<class CommodityDemandLP>;
using CommodityDemandLPSId = ObjectSingleId<class CommodityDemandLP>;

static_assert(CommodityDemandLP::Element::class_name
                  == LPClassName {"CommodityDemand"},
              "CommodityDemand::class_name must remain \"CommodityDemand\"");

}  // namespace gtopt
