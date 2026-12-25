/**
 * @file      thermal_demand_lp.hpp
 * @brief     LP wrapper for ``ThermalDemand``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Thermal instantiation of ``CarrierFailDemandLP``.
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/thermal_demand.hpp>

namespace gtopt
{
class ThermalNodeLP;
using ThermalDemandLPId = ObjectId<class ThermalDemandLP>;
using ThermalDemandLPSId = ObjectSingleId<class ThermalDemandLP>;

class ThermalDemandLP
    : public CarrierFailDemandLP<ThermalDemand,
                                 ThermalNodeLP,
                                 &ThermalDemand::thermal_node>
{
public:
  using CarrierBase = CarrierFailDemandLP<ThermalDemand,
                                          ThermalNodeLP,
                                          &ThermalDemand::thermal_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& thermal_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(ThermalDemandLP::Element::class_name
                  == LPClassName {"ThermalDemand"},
              "ThermalDemand::class_name must remain \"ThermalDemand\"");

}  // namespace gtopt
