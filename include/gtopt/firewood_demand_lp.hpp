/**
 * @file      firewood_demand_lp.hpp
 * @brief     LP wrapper for ``FirewoodDemand``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Firewood instantiation of ``CarrierFailDemandLP``.
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/firewood_demand.hpp>

namespace gtopt
{
class FirewoodNodeLP;
using FirewoodDemandLPId = ObjectId<class FirewoodDemandLP>;
using FirewoodDemandLPSId = ObjectSingleId<class FirewoodDemandLP>;

class FirewoodDemandLP
    : public CarrierFailDemandLP<FirewoodDemand,
                                 FirewoodNodeLP,
                                 &FirewoodDemand::firewood_node>
{
public:
  using CarrierBase = CarrierFailDemandLP<FirewoodDemand,
                                          FirewoodNodeLP,
                                          &FirewoodDemand::firewood_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& firewood_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(FirewoodDemandLP::Element::class_name
                  == LPClassName {"FirewoodDemand"},
              "FirewoodDemand::class_name must remain \"FirewoodDemand\"");

}  // namespace gtopt
