/**
 * @file      coal_demand_lp.hpp
 * @brief     LP wrapper for the ``CoalDemand`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coal instantiation of ``CarrierFailDemandLP`` (the same LP as
 * ``GasDemandLP``).
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/coal_demand.hpp>

namespace gtopt
{
class CoalNodeLP;
using CoalDemandLPId = ObjectId<class CoalDemandLP>;
using CoalDemandLPSId = ObjectSingleId<class CoalDemandLP>;

class CoalDemandLP
    : public CarrierFailDemandLP<CoalDemand, CoalNodeLP, &CoalDemand::coal_node>
{
public:
  using CarrierBase =
      CarrierFailDemandLP<CoalDemand, CoalNodeLP, &CoalDemand::coal_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& coal_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(CoalDemandLP::Element::class_name == LPClassName {"CoalDemand"},
              "CoalDemand::class_name must remain \"CoalDemand\"");

}  // namespace gtopt
