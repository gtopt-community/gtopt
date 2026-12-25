/**
 * @file      firewood_supply_lp.hpp
 * @brief     LP wrapper for ``FirewoodSupply``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Firewood instantiation of ``CarrierSupplyLP``.
 */

#pragma once

#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/firewood_supply.hpp>

namespace gtopt
{
class FirewoodNodeLP;
using FirewoodSupplyLPId = ObjectId<class FirewoodSupplyLP>;
using FirewoodSupplyLPSId = ObjectSingleId<class FirewoodSupplyLP>;

class FirewoodSupplyLP
    : public CarrierSupplyLP<FirewoodSupply,
                             FirewoodNodeLP,
                             &FirewoodSupply::firewood_node>
{
public:
  using CarrierBase = CarrierSupplyLP<FirewoodSupply,
                                      FirewoodNodeLP,
                                      &FirewoodSupply::firewood_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& firewood_supply(this auto&& self) noexcept
  {
    return self.object();
  }
};

template<>
struct carrier_supply_lp_of<FirewoodSupply>
{
  using type = FirewoodSupplyLP;
};

static_assert(FirewoodSupplyLP::Element::class_name
                  == LPClassName {"FirewoodSupply"},
              "FirewoodSupply::class_name must remain \"FirewoodSupply\"");

}  // namespace gtopt
