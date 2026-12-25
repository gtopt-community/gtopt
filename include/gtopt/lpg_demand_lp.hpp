/**
 * @file      lpg_demand_lp.hpp
 * @brief     LP wrapper for ``LpgDemand``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Lpg instantiation of ``CarrierFailDemandLP``.
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/lpg_demand.hpp>

namespace gtopt
{
class LpgNodeLP;
using LpgDemandLPId = ObjectId<class LpgDemandLP>;
using LpgDemandLPSId = ObjectSingleId<class LpgDemandLP>;

class LpgDemandLP
    : public CarrierFailDemandLP<LpgDemand, LpgNodeLP, &LpgDemand::lpg_node>
{
public:
  using CarrierBase =
      CarrierFailDemandLP<LpgDemand, LpgNodeLP, &LpgDemand::lpg_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& lpg_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(LpgDemandLP::Element::class_name == LPClassName {"LpgDemand"},
              "LpgDemand::class_name must remain \"LpgDemand\"");

}  // namespace gtopt
