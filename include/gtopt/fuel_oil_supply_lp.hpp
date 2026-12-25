/**
 * @file      fuel_oil_supply_lp.hpp
 * @brief     LP wrapper for the ``FuelOilSupply`` element
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fuel-oil instantiation of ``CarrierSupplyLP`` (the same LP as
 * ``GasSupplyLP`` / ``DieselSupplyLP``).
 */

#pragma once

#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/fuel_oil_supply.hpp>

namespace gtopt
{
class FuelOilNodeLP;
using FuelOilSupplyLPId = ObjectId<class FuelOilSupplyLP>;
using FuelOilSupplyLPSId = ObjectSingleId<class FuelOilSupplyLP>;

class FuelOilSupplyLP
    : public CarrierSupplyLP<FuelOilSupply,
                             FuelOilNodeLP,
                             &FuelOilSupply::fuel_oil_node>
{
public:
  using CarrierBase = CarrierSupplyLP<FuelOilSupply,
                                      FuelOilNodeLP,
                                      &FuelOilSupply::fuel_oil_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& fuel_oil_supply(this auto&& self) noexcept
  {
    return self.object();
  }
};

template<>
struct carrier_supply_lp_of<FuelOilSupply>
{
  using type = FuelOilSupplyLP;
};

static_assert(FuelOilSupplyLP::Element::class_name
                  == LPClassName {"FuelOilSupply"},
              "FuelOilSupply::class_name must remain \"FuelOilSupply\"");

}  // namespace gtopt
