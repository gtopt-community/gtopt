/**
 * @file      diesel_demand_lp.hpp
 * @brief     LP wrapper for the ``DieselDemand`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Diesel instantiation of ``CarrierFailDemandLP`` (the same LP as
 * ``GasDemandLP``).
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/diesel_demand.hpp>

namespace gtopt
{
class DieselNodeLP;
using DieselDemandLPId = ObjectId<class DieselDemandLP>;
using DieselDemandLPSId = ObjectSingleId<class DieselDemandLP>;

class DieselDemandLP
    : public CarrierFailDemandLP<DieselDemand,
                                 DieselNodeLP,
                                 &DieselDemand::diesel_node>
{
public:
  using CarrierBase = CarrierFailDemandLP<DieselDemand,
                                          DieselNodeLP,
                                          &DieselDemand::diesel_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& diesel_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(DieselDemandLP::Element::class_name
                  == LPClassName {"DieselDemand"},
              "DieselDemand::class_name must remain \"DieselDemand\"");

}  // namespace gtopt
