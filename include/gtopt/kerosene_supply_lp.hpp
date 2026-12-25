/**
 * @file      kerosene_supply_lp.hpp
 * @brief     LP wrapper for ``KeroseneSupply``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Kerosene instantiation of ``CarrierSupplyLP``.
 */

#pragma once

#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/kerosene_supply.hpp>

namespace gtopt
{
class KeroseneNodeLP;
using KeroseneSupplyLPId = ObjectId<class KeroseneSupplyLP>;
using KeroseneSupplyLPSId = ObjectSingleId<class KeroseneSupplyLP>;

class KeroseneSupplyLP
    : public CarrierSupplyLP<KeroseneSupply,
                             KeroseneNodeLP,
                             &KeroseneSupply::kerosene_node>
{
public:
  using CarrierBase = CarrierSupplyLP<KeroseneSupply,
                                      KeroseneNodeLP,
                                      &KeroseneSupply::kerosene_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& kerosene_supply(this auto&& self) noexcept
  {
    return self.object();
  }
};

template<>
struct carrier_supply_lp_of<KeroseneSupply>
{
  using type = KeroseneSupplyLP;
};

static_assert(KeroseneSupplyLP::Element::class_name
                  == LPClassName {"KeroseneSupply"},
              "KeroseneSupply::class_name must remain \"KeroseneSupply\"");

}  // namespace gtopt
