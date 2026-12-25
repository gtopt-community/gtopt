/**
 * @file      lpg_supply_lp.hpp
 * @brief     LP wrapper for ``LpgSupply``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Lpg instantiation of ``CarrierSupplyLP``.
 */

#pragma once

#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/lpg_supply.hpp>

namespace gtopt
{
class LpgNodeLP;
using LpgSupplyLPId = ObjectId<class LpgSupplyLP>;
using LpgSupplyLPSId = ObjectSingleId<class LpgSupplyLP>;

class LpgSupplyLP
    : public CarrierSupplyLP<LpgSupply, LpgNodeLP, &LpgSupply::lpg_node>
{
public:
  using CarrierBase =
      CarrierSupplyLP<LpgSupply, LpgNodeLP, &LpgSupply::lpg_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& lpg_supply(this auto&& self) noexcept
  {
    return self.object();
  }
};

template<>
struct carrier_supply_lp_of<LpgSupply>
{
  using type = LpgSupplyLP;
};

static_assert(LpgSupplyLP::Element::class_name == LPClassName {"LpgSupply"},
              "LpgSupply::class_name must remain \"LpgSupply\"");

}  // namespace gtopt
