/**
 * @file      diesel_supply_lp.hpp
 * @brief     LP wrapper for the ``DieselSupply`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Diesel instantiation of ``CarrierSupplyLP`` (the same LP as
 * ``GasSupplyLP``).
 */

#pragma once

#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/diesel_supply.hpp>

namespace gtopt
{
class DieselNodeLP;
using DieselSupplyLPId = ObjectId<class DieselSupplyLP>;
using DieselSupplyLPSId = ObjectSingleId<class DieselSupplyLP>;

class DieselSupplyLP
    : public CarrierSupplyLP<DieselSupply,
                             DieselNodeLP,
                             &DieselSupply::diesel_node>
{
public:
  using CarrierBase =
      CarrierSupplyLP<DieselSupply, DieselNodeLP, &DieselSupply::diesel_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& diesel_supply(this auto&& self) noexcept
  {
    return self.object();
  }
};

template<>
struct carrier_supply_lp_of<DieselSupply>
{
  using type = DieselSupplyLP;
};

static_assert(DieselSupplyLP::Element::class_name
                  == LPClassName {"DieselSupply"},
              "DieselSupply::class_name must remain \"DieselSupply\"");

}  // namespace gtopt
