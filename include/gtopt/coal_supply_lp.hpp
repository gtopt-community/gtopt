/**
 * @file      coal_supply_lp.hpp
 * @brief     LP wrapper for the ``CoalSupply`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coal instantiation of ``CarrierSupplyLP`` (the same LP as
 * ``GasSupplyLP``).
 */

#pragma once

#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/coal_supply.hpp>

namespace gtopt
{
class CoalNodeLP;
using CoalSupplyLPId = ObjectId<class CoalSupplyLP>;
using CoalSupplyLPSId = ObjectSingleId<class CoalSupplyLP>;

class CoalSupplyLP
    : public CarrierSupplyLP<CoalSupply, CoalNodeLP, &CoalSupply::coal_node>
{
public:
  using CarrierBase =
      CarrierSupplyLP<CoalSupply, CoalNodeLP, &CoalSupply::coal_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& coal_supply(this auto&& self) noexcept
  {
    return self.object();
  }
};

template<>
struct carrier_supply_lp_of<CoalSupply>
{
  using type = CoalSupplyLP;
};

static_assert(CoalSupplyLP::Element::class_name == LPClassName {"CoalSupply"},
              "CoalSupply::class_name must remain \"CoalSupply\"");

}  // namespace gtopt
