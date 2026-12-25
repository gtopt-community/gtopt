/**
 * @file      kerosene_demand_lp.hpp
 * @brief     LP wrapper for ``KeroseneDemand``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Kerosene instantiation of ``CarrierFailDemandLP``.
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/kerosene_demand.hpp>

namespace gtopt
{
class KeroseneNodeLP;
using KeroseneDemandLPId = ObjectId<class KeroseneDemandLP>;
using KeroseneDemandLPSId = ObjectSingleId<class KeroseneDemandLP>;

class KeroseneDemandLP
    : public CarrierFailDemandLP<KeroseneDemand,
                                 KeroseneNodeLP,
                                 &KeroseneDemand::kerosene_node>
{
public:
  using CarrierBase = CarrierFailDemandLP<KeroseneDemand,
                                          KeroseneNodeLP,
                                          &KeroseneDemand::kerosene_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& kerosene_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(KeroseneDemandLP::Element::class_name
                  == LPClassName {"KeroseneDemand"},
              "KeroseneDemand::class_name must remain \"KeroseneDemand\"");

}  // namespace gtopt
